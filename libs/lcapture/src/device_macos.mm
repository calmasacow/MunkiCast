// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <lcapture/audio.hpp>
#include <lcapture/video.hpp>
#include <lcore/log.hpp>
#import <AVFoundation/AVFoundation.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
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
@end
@implementation MCDeviceReceiver
- (void)captureOutput:(AVCaptureOutput*)output didOutputSampleBuffer:(CMSampleBufferRef)sample
       fromConnection:(AVCaptureConnection*)connection {
    (void)output; (void)connection;
    if (!CMSampleBufferDataIsReady(sample)) return;
    try {
        if (video) {
            auto pixels = CMSampleBufferGetImageBuffer(sample);
            if (!pixels || CVPixelBufferGetPixelFormatType(pixels) != kCVPixelFormatType_32BGRA)
                return;
            const auto width = CVPixelBufferGetWidth(pixels), height = CVPixelBufferGetHeight(pixels);
            if (!valid_size(width, height)) return;
            ++sequence;
            auto slot = std::ranges::find_if(pool, [](const auto& frame) {
                return !frame || frame.use_count() == 1;
            });
            if (slot == pool.end()) return;
            if (!*slot) *slot = std::make_shared<VideoFrame>();
            auto& frame = **slot;
            frame.width = static_cast<int>(width); frame.height = static_cast<int>(height);
            frame.sequence = sequence;
            frame.pixels.resize(width * height * 4);
            if (CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
                return;
            const auto* base = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddress(pixels));
            const auto stride = CVPixelBufferGetBytesPerRow(pixels);
            if (base && stride == width * 4)
                std::memcpy(frame.pixels.data(), base, width * height * 4);
            else if (base && stride > width * 4) {
                for (std::size_t y = 0; y < height; ++y)
                    std::memcpy(frame.pixels.data() + y * width * 4, base + y * stride, width * 4);
            }
            CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
            if (!base || stride < width * 4) return;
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
struct VideoCapture::State : CaptureSession {
    AVCaptureDevice* device = nil;
    bool configuration_locked = false;
    VideoOptions options;
    double fps = 0;
    void unlock() {
        if (configuration_locked) [device unlockForConfiguration];
        configuration_locked = false;
    }
    ~State() { unlock(); }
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
        if ((!range.empty() && range != "Default") || options.raw_yuv) {
            error = "macOS capture uses device colour conversion to BGRA; select Default colour range.";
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
        if (matches(device.activeFormat)) selected = device.activeFormat;
        if (!selected) for (AVCaptureDeviceFormat* format in device.formats)
            if (matches(format)) { selected = format; break; }
        if (!selected) { error = "The device does not support the selected capture mode."; return {}; }
        if (!permission(AVMediaTypeVideo, error)) return {};
        auto state = std::make_unique<State>();
        state->device = device;
        state->options = options;
        if (!state->input(device, error)) return {};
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
        state->video = [AVCaptureVideoDataOutput new];
        state->video.videoSettings = @{(__bridge NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)};
        state->video.alwaysDiscardsLateVideoFrames = YES;
        if (![state->session canAddOutput:state->video]) { error = "Cannot attach video capture output."; return {}; }
        [state->session addOutput:state->video];
        [state->video setSampleBufferDelegate:state->receiver queue:state->queue];
        return std::unique_ptr<VideoCapture>(new VideoCapture(std::move(state)));
    } @catch (NSException* exception) { error = text(exception.reason); return {}; } }
}
void VideoCapture::start(Callback callback) {
    if (state_->started) return;
    state_->receiver->video = std::move(callback);
    // macOS can reset the format/rate during startup unless the device remains locked.
    state_->start();
    state_->unlock();
}
void VideoCapture::stop() { state_->stop(); }
double VideoCapture::negotiated_fps() const { return state_->fps; }
std::string VideoCapture::last_error() const {
    std::lock_guard lock(state_->receiver->mutex);
    if (!state_->receiver->failure.empty()) return state_->receiver->failure;
    if (state_->started && std::chrono::steady_clock::now() - state_->receiver->arrival >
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
struct AudioCapture::State : CaptureSession {};
AudioCapture::AudioCapture(std::unique_ptr<State> state) : state_(std::move(state)) {}
AudioCapture::~AudioCapture() = default;
std::unique_ptr<AudioCapture> AudioCapture::open(const std::string& id, bool output, Callback callback,
                                               std::string& error, bool exact_device) {
    error.clear();
    @autoreleasepool { @try {
        if (output) { error = "System audio capture is unavailable in this macOS build."; return {}; }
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
