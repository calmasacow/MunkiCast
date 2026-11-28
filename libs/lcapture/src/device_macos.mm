// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <lcapture/audio.hpp>
#include <lcapture/video.hpp>
#include <lcore/log.hpp>
#import <AVFoundation/AVFoundation.h>
#import <CoreMediaIO/CMIOHardware.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <atomic>
#include <mutex>

namespace {
using namespace munkicast::capture;
std::string text(NSString* value) { return value ? value.UTF8String : ""; }
NSArray<AVCaptureDevice*>* devices(AVMediaType type) {
    return [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:
        @[AVCaptureDeviceTypeExternal, AVCaptureDeviceTypeBuiltInWideAngleCamera,
          AVCaptureDeviceTypeMicrophone] mediaType:type
        position:AVCaptureDevicePositionUnspecified].devices;
}
AVCaptureDevice* find_device(const std::string& id, AVMediaType type) {
    for (AVCaptureDevice* device in devices(type))
        if (text(device.uniqueID) == id) return device;
    return nil;
}
bool permission(AVMediaType type, std::string& error) {
    const auto status = [AVCaptureDevice authorizationStatusForMediaType:type];
    if (status == AVAuthorizationStatusAuthorized) return true;
    if (status == AVAuthorizationStatusNotDetermined)
        [AVCaptureDevice requestAccessForMediaType:type completionHandler:^(BOOL) {}];
    error = std::string([type isEqual:AVMediaTypeVideo] ? "Camera" : "Microphone") +
        " permission is required. Allow MunkiCast in System Settings > Privacy & Security, "
        "then retry the source.";
    return false;
}
std::string fourcc(OSType code) {
    return {static_cast<char>(code >> 24), static_cast<char>(code >> 16),
            static_cast<char>(code >> 8), static_cast<char>(code)};
}
bool current_mode(const std::string& value) {
    return value.empty() || value == "Leave unchanged" || value == "Use current device mode";
}
template<class T> bool number(std::string_view value, T& result) {
    auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    return error == std::errc{} && end == value.data() + value.size() && result > 0;
}
bool valid_size(std::size_t width, std::size_t height) {
    return width > 0 && height > 0 && width <= 8192 && height <= 8192 &&
        width * height * 4 <= 128 * 1024 * 1024;
}
}

@interface MCDeviceReceiver : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate,
                                        AVCaptureAudioDataOutputSampleBufferDelegate> {
@public
    VideoCapture::Callback video;
    AudioCapture::Callback audio;
    std::array<std::shared_ptr<VideoFrame>, 6> pool;
    std::uint32_t sequence;
    std::mutex mutex;
    std::string failure;
    std::chrono::steady_clock::time_point arrival;
}
- (void)receive:(CMSampleBufferRef)sample;
@end
@implementation MCDeviceReceiver
- (void)captureOutput:(AVCaptureOutput*)output didOutputSampleBuffer:(CMSampleBufferRef)sample
       fromConnection:(AVCaptureConnection*)connection {
    (void)output; (void)connection;
    [self receive:sample];
}
// Shared by AVFoundation and direct CoreMediaIO capture.
- (void)receive:(CMSampleBufferRef)sample {
    if (!CMSampleBufferDataIsReady(sample)) return;
    try {
        if (video) {
            auto pixels = CMSampleBufferGetImageBuffer(sample);
            if (!pixels) return;
            const auto type = CVPixelBufferGetPixelFormatType(pixels);
            const bool nv12 = type == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                              type == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
            if (!nv12 && type != kCVPixelFormatType_32BGRA) return;
            const auto width = CVPixelBufferGetWidth(pixels), height = CVPixelBufferGetHeight(pixels);
            if (!valid_size(width, height) || (nv12 && (width % 2 || height % 2))) return;
            ++sequence;
            auto slot = std::ranges::find_if(pool, [](const auto& frame) {
                return !frame || frame.use_count() == 1;
            });
            if (slot == pool.end()) return;
            if (!*slot) *slot = std::make_shared<VideoFrame>();
            auto& frame = **slot;
            frame.width = static_cast<int>(width); frame.height = static_cast<int>(height);
            frame.sequence = sequence;
            frame.layout = nv12 ? VideoLayout::Nv12 : VideoLayout::Bgra;
            frame.full_range = type == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
            // HD and above is BT.709 unless the device tags another matrix.
            const auto matrix = CVBufferCopyAttachment(pixels, kCVImageBufferYCbCrMatrixKey, nullptr);
            frame.bt709 = matrix ? CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2) : height >= 720;
            if (matrix) CFRelease(matrix);
            frame.surface.reset();
            bool copied = true;
            if (nv12 && CVPixelBufferGetIOSurface(pixels)) {
                // Zero copy: keep AVFoundation's IOSurface; Metal reads it in place. Holding it
                // delays its recycling, so the six-slot pool also bounds retained capture buffers.
                frame.pixels.clear();
                CVPixelBufferRetain(pixels);
                frame.surface = std::shared_ptr<__CVBuffer>(pixels, [](__CVBuffer* buffer) {
                    CVPixelBufferRelease(buffer);
                });
            } else {
            frame.pixels.resize(nv12 ? width * height * 3 / 2 : width * height * 4);
            if (CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
                return;
            // Packed planes: Y rows, then interleaved UV rows at half height.
            const auto copy_plane = [&](const std::uint8_t* base, std::size_t stride, std::size_t row,
                                        std::size_t rows, std::uint8_t* to) {
                if (!base || stride < row) { copied = false; return; }
                if (stride == row) std::memcpy(to, base, row * rows);
                else for (std::size_t y = 0; y < rows; ++y) std::memcpy(to + y * row, base + y * stride, row);
            };
            if (nv12) {
                copy_plane(static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixels, 0)),
                           CVPixelBufferGetBytesPerRowOfPlane(pixels, 0), width, height, frame.pixels.data());
                copy_plane(static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixels, 1)),
                           CVPixelBufferGetBytesPerRowOfPlane(pixels, 1), width, height / 2,
                           frame.pixels.data() + width * height);
            } else
                copy_plane(static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddress(pixels)),
                           CVPixelBufferGetBytesPerRow(pixels), width * 4, height, frame.pixels.data());
            CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
            }
            if (!copied) return;
            // AVFoundation timestamps use the host clock. Map its age onto steady_clock.
            const double age = CMTimeGetSeconds(CMTimeSubtract(
                CMClockGetTime(CMClockGetHostTimeClock()), CMSampleBufferGetPresentationTimeStamp(sample)));
            const auto now = std::chrono::steady_clock::now();
            frame.captured_at = std::isfinite(age) && age >= 0 && age < 2 ?
                now - std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(age)) : now;
            { std::lock_guard lock(mutex); arrival = now; }
            video(*slot);
        } else if (audio) {
            const auto* format = CMAudioFormatDescriptionGetStreamBasicDescription(
                CMSampleBufferGetFormatDescription(sample));
            if (!format || format->mFormatID != kAudioFormatLinearPCM ||
                !(format->mFormatFlags & kAudioFormatFlagIsFloat) ||
                (format->mFormatFlags & (kAudioFormatFlagIsNonInterleaved | kAudioFormatFlagIsBigEndian)) ||
                format->mBitsPerChannel != 32 || format->mChannelsPerFrame != 2 ||
                format->mSampleRate != 48000 || format->mBytesPerFrame != 8)
                throw std::runtime_error("Capture did not deliver stereo float audio at 48 kHz.");
            const auto count = CMSampleBufferGetNumSamples(sample);
            if (count <= 0 || count > 48000) return;
            std::vector<float> samples(static_cast<std::size_t>(count) * 2);
            auto data = CMSampleBufferGetDataBuffer(sample);
            if (!data || CMBlockBufferGetDataLength(data) != samples.size() * sizeof(float) ||
                CMBlockBufferCopyDataBytes(data, 0, samples.size() * sizeof(float), samples.data()) != kCMBlockBufferNoErr)
                throw std::runtime_error("Cannot read captured audio samples.");
            audio(samples);
        }
    } catch (const std::exception& error) {
        std::lock_guard lock(mutex);
        if (failure.empty()) lc::warn("macOS capture: {}", error.what());
        failure = error.what();
    }
}
@end

namespace {
struct CaptureSession {
    AVCaptureSession* session = [AVCaptureSession new];
    MCDeviceReceiver* receiver = [MCDeviceReceiver new];
    AVCaptureVideoDataOutput* video = nil;
    AVCaptureAudioDataOutput* audio = nil;
    dispatch_queue_t queue = dispatch_queue_create("com.munkicast.device", DISPATCH_QUEUE_SERIAL);
    id observer = nil;
    bool started = false;
    bool input(AVCaptureDevice* device, std::string& error) {
        NSError* why = nil;
        auto input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&why];
        if (!input || ![session canAddInput:input]) {
            error = why ? text(why.localizedDescription) : "Capture device input is unavailable.";
            return false;
        }
        [session addInput:input];
        MCDeviceReceiver* target = receiver;
        observer = [[NSNotificationCenter defaultCenter] addObserverForName:AVCaptureSessionRuntimeErrorNotification
            object:session queue:nil usingBlock:^(NSNotification* notification) {
                NSError* failure = notification.userInfo[AVCaptureSessionErrorKey];
                std::lock_guard lock(target->mutex);
                target->failure = text(failure.localizedDescription);
            }];
        return true;
    }
    void start() {
        if (started) return;
        { std::lock_guard lock(receiver->mutex); receiver->arrival = std::chrono::steady_clock::now(); }
        @autoreleasepool { @try {
            [session startRunning];
            started = session.running;
            if (!started) {
                std::lock_guard lock(receiver->mutex);
                if (receiver->failure.empty()) receiver->failure = "The capture session could not start.";
            }
        } @catch (NSException* exception) {
            std::lock_guard lock(receiver->mutex);
            receiver->failure = text(exception.reason);
        } }
    }
    void stop() {
        if (!started) return;
        @autoreleasepool { [session stopRunning]; }
        dispatch_sync(queue, ^{});
        started = false;
    }
    ~CaptureSession() {
        stop();
        [video setSampleBufferDelegate:nil queue:nullptr];
        [audio setSampleBufferDelegate:nil queue:nullptr];
        if (observer) [[NSNotificationCenter defaultCenter] removeObserver:observer];
    }
};
}

namespace {
// ---- Direct CoreMediaIO capture -------------------------------------------------------------
// AVCaptureSession runs a system graph that applies video effects (Vision face/hand detection,
// Reactions) to every frame, in our process, whatever the Info.plist says. Reading the device
// stream's buffer queue directly skips that graph: about 4% of a core for 1080p60 instead of 11%.
template <class T>
std::vector<T> cmio_list(CMIOObjectID object, CMIOObjectPropertySelector selector,
                         CMIOObjectPropertyScope scope = kCMIOObjectPropertyScopeGlobal) {
    CMIOObjectPropertyAddress address{selector, scope, kCMIOObjectPropertyElementMain};
    UInt32 size = 0, used = 0;
    if (CMIOObjectGetPropertyDataSize(object, &address, 0, nullptr, &size) || size < sizeof(T)) return {};
    std::vector<T> out(size / sizeof(T));
    if (CMIOObjectGetPropertyData(object, &address, 0, nullptr, size, &used, out.data())) return {};
    out.resize(used / sizeof(T));
    return out;
}
std::string cmio_string(CMIOObjectID object, CMIOObjectPropertySelector selector) {
    CMIOObjectPropertyAddress address{selector, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain};
    CFStringRef value = nullptr;
    UInt32 used = 0;
    if (CMIOObjectGetPropertyData(object, &address, 0, nullptr, sizeof(value), &used, &value) || !value) return {};
    std::string out = text((__bridge NSString*)value);
    CFRelease(value);
    return out;
}
// Do not set kCMIOHardwarePropertyAllowScreenCaptureDevices: it loads the iOS screen-capture
// plug-in, which can block the calling thread indefinitely. UVC devices are listed without it.
CMIODeviceID cmio_device(const std::string& uid) {
    for (const auto device : cmio_list<CMIODeviceID>(kCMIOObjectSystemObject, kCMIOHardwarePropertyDevices))
        if (cmio_string(device, kCMIODevicePropertyDeviceUID) == uid) return device;
    return kCMIOObjectUnknown;
}

struct CmioStream {
    CMIODeviceID device = kCMIOObjectUnknown;
    CMIOStreamID stream = kCMIOObjectUnknown;
    CMSimpleQueueRef queue = nullptr;
    MCDeviceReceiver* receiver = nil;
    dispatch_queue_t drain = dispatch_queue_create("com.munkicast.cmio", DISPATCH_QUEUE_SERIAL);
    std::atomic<bool> running{false};
    bool started = false;

    static void ready(CMIOStreamID, void*, void* context) {
        auto* self = static_cast<CmioStream*>(context);
        // The callback runs on a CMIO thread; hand work to one serial queue like AVFoundation.
        dispatch_async_f(self->drain, self, [](void* raw) {
            auto* stream = static_cast<CmioStream*>(raw);
            while (stream->running) {
                auto sample = static_cast<CMSampleBufferRef>(const_cast<void*>(CMSimpleQueueDequeue(stream->queue)));
                if (!sample) break;
                @autoreleasepool { [stream->receiver receive:sample]; }
                CFRelease(sample);
            }
        });
    }
    void start() {
        if (started) return;
        { std::lock_guard lock(receiver->mutex); receiver->arrival = std::chrono::steady_clock::now(); }
        running = true;
        if (const OSStatus status = CMIOStreamCopyBufferQueue(stream, ready, this, &queue); status) {
            running = false;
            std::lock_guard lock(receiver->mutex);
            receiver->failure = "The capture device stream is unavailable (" + std::to_string(status) + ").";
            return;
        }
        if (const OSStatus status = CMIODeviceStartStream(device, stream); status) {
            running = false;
            std::lock_guard lock(receiver->mutex);
            receiver->failure = "The capture device stream could not start (" + std::to_string(status) + ").";
            return;
        }
        started = true;
    }
    void stop() {
        if (queue) {
            running = false;
            if (started) CMIODeviceStopStream(device, stream);
            // Detach the callback, then let queued drains finish before releasing samples.
            CMIOStreamCopyBufferQueue(stream, nullptr, nullptr, nullptr);
            dispatch_sync(drain, ^{});
            while (auto sample = CMSimpleQueueDequeue(queue)) CFRelease(sample);
            CFRelease(queue);
            queue = nullptr;
        }
        started = false;
    }
    ~CmioStream() { stop(); }
};
} // namespace

namespace munkicast::capture {
std::vector<VideoDevice> list_video_devices() {
    @autoreleasepool {
        std::vector<VideoDevice> result;
        for (AVCaptureDevice* device in devices(AVMediaTypeVideo)) {
            const auto size = CMVideoFormatDescriptionGetDimensions(device.activeFormat.formatDescription);
            result.push_back({text(device.uniqueID), text(device.localizedName), size.width, size.height});
        }
        return result;
    }
}
std::vector<VideoFormat> list_video_formats(const std::string& id) {
    @autoreleasepool {
        std::vector<VideoFormat> result;
        for (AVCaptureDeviceFormat* format in find_device(id, AVMediaTypeVideo).formats) {
            const auto code = fourcc(CMFormatDescriptionGetMediaSubType(format.formatDescription));
            if (std::ranges::none_of(result, [&](const auto& value) { return value.code == code; }))
                result.push_back({code, code});
        }
        return result;
    }
}
bool cmio_by_default(const std::string& path) {
    @autoreleasepool {
        // Apple's built-in and Continuity cameras keep AVFoundation: their supported features
        // (Center Stage, Desk View, Portrait) need its graph. Everything else is external.
        // Continuity Camera (an iPhone) reports itself as External with no manufacturer.
        auto device = find_device(path, AVMediaTypeVideo);
        return device && device.deviceType == AVCaptureDeviceTypeExternal && !device.continuityCamera &&
               ![device.manufacturer isEqualToString:@"Apple Inc."];
    }
}
struct VideoCapture::State : CaptureSession {
    AVCaptureDevice* device = nil;
    std::unique_ptr<CmioStream> cmio;
    bool configuration_locked = false;
    VideoOptions options;
    double fps = 0;
    void unlock() {
        if (configuration_locked) [device unlockForConfiguration];
        configuration_locked = false;
    }
    // The CMIO stream calls into the receiver, which CaptureSession owns; stop it first.
    ~State() { cmio.reset(); unlock(); }
};
VideoCapture::VideoCapture(std::unique_ptr<State> state) : state_(std::move(state)) {}
VideoCapture::~VideoCapture() = default;
std::unique_ptr<VideoCapture> VideoCapture::open(const std::string& id, const std::string& resolution,
    const std::string& rate, const std::string& range, std::string& error, const VideoOptions& options) {
    error.clear();
    @autoreleasepool { @try {
        auto device = find_device(id, AVMediaTypeVideo);
        if (!device) { error = "The selected video capture device is disconnected."; return {}; }
        if (resolution == "Match incoming signal" || rate == "Match incoming signal") {
            error = "macOS does not report HDMI input timing. Select an explicit mode or Use current device mode.";
            return {};
        }
        if (!range.empty() && range != "Default") {
            error = "macOS capture uses the device's colour range; select Default colour range.";
            return {};
        }
        if (options.timeout_frames < 2 || options.timeout_frames > 120) {
            error = "Capture timeout must be between 2 and 120 frames."; return {};
        }
        int width = 0, height = 0;
        double fps = 0;
        if (!current_mode(resolution)) {
            const auto x = resolution.find('x');
            if (x == std::string::npos || !number(std::string_view(resolution).substr(0, x), width) ||
                !number(std::string_view(resolution).substr(x + 1), height) ||
                !valid_size(static_cast<std::size_t>(width), static_cast<std::size_t>(height))) {
                error = "Invalid capture resolution."; return {};
            }
        }
        if (!current_mode(rate) && (!number(rate, fps) || !std::isfinite(fps) || fps > 1000)) {
            error = "Invalid capture frame rate."; return {};
        }
        if (rate == "59.94") fps = 60000.0 / 1001;
        if (rate == "29.97") fps = 30000.0 / 1001;
        const bool explicit_format = !options.format.empty() && options.format != "Auto";
        AVCaptureDeviceFormat* selected = nil;
        auto matches = [&](AVCaptureDeviceFormat* format) {
            const auto size = CMVideoFormatDescriptionGetDimensions(format.formatDescription);
            if (size.width < 1 || size.height < 1 || !valid_size(static_cast<std::size_t>(size.width),
                    static_cast<std::size_t>(size.height)) || (width && (size.width != width || size.height != height)))
                return false;
            if (explicit_format && fourcc(CMFormatDescriptionGetMediaSubType(format.formatDescription)) != options.format)
                return false;
            if (fps > 0) {
                const auto tolerance = fps * .0001;
                for (AVFrameRateRange* supported in format.videoSupportedFrameRateRanges)
                    if (fps >= supported.minFrameRate - tolerance &&
                        fps <= supported.maxFrameRate + tolerance) return true;
                return false;
            }
            return true;
        };
        using Backend = VideoOptions::Backend;
        // CoreMediaIO delivers the device's own pixels, so it needs a native NV12 mode and the GPU
        // compositor (raw YUV). AVFoundation converts to BGRA for the CPU path.
        const auto nv12_format = [](AVCaptureDeviceFormat* format) {
            const auto code = CMFormatDescriptionGetMediaSubType(format.formatDescription);
            return code == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                   code == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
        };
        const bool want_cmio = options.raw_yuv && (options.backend == Backend::Cmio ||
            (options.backend == Backend::Auto && cmio_by_default(id)));
        if (want_cmio && !explicit_format) {
            if (matches(device.activeFormat) && nv12_format(device.activeFormat)) selected = device.activeFormat;
            if (!selected) for (AVCaptureDeviceFormat* format in device.formats)
                if (matches(format) && nv12_format(format)) { selected = format; break; }
        }
        if (!selected && matches(device.activeFormat)) selected = device.activeFormat;
        if (!selected) for (AVCaptureDeviceFormat* format in device.formats)
            if (matches(format)) { selected = format; break; }
        if (!selected) { error = "The device does not support the selected capture mode."; return {}; }
        const bool use_cmio = want_cmio && nv12_format(selected);
        if (options.backend == Backend::Cmio && !use_cmio) {
            error = options.raw_yuv ? "CoreMediaIO capture needs an NV12 (420v/420f) device mode."
                                    : "CoreMediaIO capture needs the GPU compositor.";
            return {};
        }
        if (!permission(AVMediaTypeVideo, error)) return {};
        auto state = std::make_unique<State>();
        state->device = device;
        state->options = options;
        if (use_cmio) {
            state->cmio = std::make_unique<CmioStream>();
            state->cmio->receiver = state->receiver;
            state->cmio->device = cmio_device(id);
            const auto streams = state->cmio->device == kCMIOObjectUnknown ? std::vector<CMIOStreamID>{} :
                cmio_list<CMIOStreamID>(state->cmio->device, kCMIODevicePropertyStreams, kCMIODevicePropertyScopeInput);
            if (streams.empty()) {
                if (options.backend == Backend::Cmio) { error = "CoreMediaIO cannot open this device."; return {}; }
                lc::warn("CoreMediaIO cannot open {}; using AVFoundation", text(device.localizedName));
                state->cmio.reset();
            } else state->cmio->stream = streams.front();
        }
        if (!state->cmio && !state->input(device, error)) return {};
        NSError* why = nil;
        if (![device lockForConfiguration:&why]) { error = text(why.localizedDescription); return {}; }
        state->configuration_locked = true;
        @try {
            if (selected != device.activeFormat) device.activeFormat = selected;
            if (fps > 0) {
                for (AVFrameRateRange* supported in selected.videoSupportedFrameRateRanges) {
                    if (fps < supported.minFrameRate - fps * .0001 ||
                        fps > supported.maxFrameRate + fps * .0001) continue;
                    // UVC nominal rates can be 60.00024/120.00048. Discrete modes require
                    // their exact advertised rational, rather than a rounded 60/120.
                    const auto duration = fps <= supported.minFrameRate ? supported.maxFrameDuration :
                        fps >= supported.maxFrameRate ? supported.minFrameDuration :
                        CMTimeMakeWithSeconds(1 / fps, 1000000000);
                    device.activeVideoMinFrameDuration = duration;
                    device.activeVideoMaxFrameDuration = duration;
                    break;
                }
            }
        } @catch (NSException* exception) { state->unlock(); @throw exception; }
        const double seconds = CMTimeGetSeconds(device.activeVideoMinFrameDuration);
        if (!(seconds > 0) || !std::isfinite(seconds)) {
            error = "The device did not report a valid frame interval."; return {};
        }
        state->fps = 1 / seconds;
        if (state->cmio) {
            lc::info("capture {}: CoreMediaIO", text(device.localizedName));
            return std::unique_ptr<VideoCapture>(new VideoCapture(std::move(state)));
        }
        state->video = [AVCaptureVideoDataOutput new];
        // Raw YUV leaves conversion to the GPU compositor: 1.5 bytes a pixel instead of 4 and
        // no CPU colour conversion in AVFoundation.
        state->video.videoSettings = @{(__bridge NSString*)kCVPixelBufferPixelFormatTypeKey:
            @(options.raw_yuv ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange : kCVPixelFormatType_32BGRA)};
        state->video.alwaysDiscardsLateVideoFrames = YES;
        if (![state->session canAddOutput:state->video]) { error = "Cannot attach video capture output."; return {}; }
        [state->session addOutput:state->video];
        [state->video setSampleBufferDelegate:state->receiver queue:state->queue];
        return std::unique_ptr<VideoCapture>(new VideoCapture(std::move(state)));
    } @catch (NSException* exception) { error = text(exception.reason); return {}; } }
}
void VideoCapture::start(Callback callback) {
    if (state_->cmio ? state_->cmio->started : state_->started) return;
    state_->receiver->video = std::move(callback);
    // macOS can reset the format/rate during startup unless the device remains locked.
    if (state_->cmio) state_->cmio->start();
    else state_->start();
    state_->unlock();
}
void VideoCapture::stop() {
    if (state_->cmio) state_->cmio->stop();
    else state_->stop();
}
double VideoCapture::negotiated_fps() const { return state_->fps; }
std::string VideoCapture::last_error() const {
    std::lock_guard lock(state_->receiver->mutex);
    if (!state_->receiver->failure.empty()) return state_->receiver->failure;
    const bool running = state_->cmio ? state_->cmio->started : state_->started;
    if (running && std::chrono::steady_clock::now() - state_->receiver->arrival >
            std::chrono::duration<double>(std::max(1.0, state_->options.timeout_frames / state_->fps)))
        return "No capture frames arriving. Check the HDMI signal and device connection.";
    return {};
}
bool VideoCapture::signal_changed() {
    return state_->options.auto_reset && !last_error().empty();
}

std::vector<AudioDevice> list_audio_devices(std::string& error) {
    error.clear();
    @autoreleasepool {
        std::vector<AudioDevice> result;
        for (AVCaptureDevice* device in devices(AVMediaTypeAudio))
            result.push_back({text(device.uniqueID), text(device.localizedName), false, {}});
        return result;
    }
}
std::string video_audio_device(const std::string& id, std::string& error) {
    error.clear();
    @autoreleasepool {
        auto video = find_device(id, AVMediaTypeVideo);
        if (!video) { error = "The selected video capture device is disconnected."; return {}; }
        std::vector<std::string> matches;
        for (AVCaptureDevice* audio in devices(AVMediaTypeAudio)) {
            bool linked = false;
            for (AVCaptureDevice* device in video.linkedDevices)
                linked = linked || [device.uniqueID isEqual:audio.uniqueID];
            if (linked || [video.uniqueID isEqual:audio.uniqueID]) matches.push_back(text(audio.uniqueID));
        }
        // Some UVC drivers omit linkedDevices. An unambiguous identical device name is safe;
        // never substitute the default microphone when no matching card exists.
        if (matches.empty()) for (AVCaptureDevice* audio in devices(AVMediaTypeAudio))
            if ([video.localizedName isEqual:audio.localizedName]) matches.push_back(text(audio.uniqueID));
        if (matches.size() == 1) return matches.front();
        error = matches.empty() ? "No audio input matches the capture device; select one explicitly." :
                                 "Multiple audio inputs match the capture device; select one explicitly.";
        return {};
    }
}
namespace detail {
std::shared_ptr<void> open_audio_tap(const std::string&, AudioCapture::Callback, std::string&);
}
struct AudioCapture::State : CaptureSession { std::shared_ptr<void> tap; };
AudioCapture::AudioCapture(std::unique_ptr<State> state) : state_(std::move(state)) {}
AudioCapture::~AudioCapture() = default;
std::unique_ptr<AudioCapture> AudioCapture::open(const std::string& id, bool output, Callback callback,
                                               std::string& error, bool exact_device) {
    error.clear();
    @autoreleasepool { @try {
        if (id == "none") { error = "Audio capture is disabled."; return {}; }
        if (output || id.starts_with("process:")) {
            auto state = std::make_unique<State>();
            state->tap = detail::open_audio_tap(id, std::move(callback), error);
            if (!state->tap) return {};
            return std::unique_ptr<AudioCapture>(new AudioCapture(std::move(state)));
        }
        if (id == "none") { error = "Audio capture is disabled."; return {}; }
        AVCaptureDevice* device = nil;
        if (!exact_device && (id.empty() || id == "default")) device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeAudio];
        else device = find_device(id, AVMediaTypeAudio);
        if (!device) { error = "The selected audio input is disconnected."; return {}; }
        if (!permission(AVMediaTypeAudio, error)) return {};
        auto state = std::make_unique<State>();
        if (!state->input(device, error)) return {};
        state->receiver->audio = std::move(callback);
        state->audio = [AVCaptureAudioDataOutput new];
        state->audio.audioSettings = @{AVFormatIDKey: @(kAudioFormatLinearPCM), AVSampleRateKey: @48000,
            AVNumberOfChannelsKey: @2, AVLinearPCMBitDepthKey: @32, AVLinearPCMIsFloatKey: @YES,
            AVLinearPCMIsBigEndianKey: @NO, AVLinearPCMIsNonInterleaved: @NO};
        if (![state->session canAddOutput:state->audio]) { error = "Cannot attach audio capture output."; return {}; }
        [state->session addOutput:state->audio];
        [state->audio setSampleBufferDelegate:state->receiver queue:state->queue];
        state->start();
        if (!state->started) {
            std::lock_guard lock(state->receiver->mutex);
            error = state->receiver->failure;
            return {};
        }
        return std::unique_ptr<AudioCapture>(new AudioCapture(std::move(state)));
    } @catch (NSException* exception) { error = text(exception.reason); return {}; } }
}
} // namespace munkicast::capture
