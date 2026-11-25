// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <lcapture/screen.hpp>

#import <CoreGraphics/CoreGraphics.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <charconv>
#include <cstring>
#include <mutex>

namespace {
constexpr auto permission_error =
    "Screen recording permission is required. Enable MunkiCast in System Settings > "
    "Privacy & Security > Screen & System Audio Recording, then restart MunkiCast.";

std::string describe(NSError* error) {
    return error ? std::string{error.localizedDescription.UTF8String} : std::string{};
}
bool wait_for(dispatch_semaphore_t signal) {
    return dispatch_semaphore_wait(signal,
        dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC)) == 0;
}
}

@interface MCStreamReceiver : NSObject <SCStreamOutput, SCStreamDelegate> {
@public
    std::function<void(std::vector<std::uint8_t>&&)> callback;
    std::mutex mutex;
    std::string failure;
    std::uint32_t width, height;
}
@end
@implementation MCStreamReceiver
- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    std::lock_guard lock(mutex);
    failure = describe(error);
}
- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample
       ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) return;
    CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(sample);
    if (!pixels || CVPixelBufferGetWidth(pixels) != width ||
        CVPixelBufferGetHeight(pixels) != height ||
        CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        return;
    try {
        const auto* base = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddress(pixels));
        const auto stride = CVPixelBufferGetBytesPerRow(pixels);
        if (base && stride >= static_cast<std::size_t>(width) * 4) {
            std::vector<std::uint8_t> frame(static_cast<std::size_t>(width) * height * 4);
            for (std::size_t y = 0; y < height; ++y)
                std::memcpy(frame.data() + y * width * 4, base + y * stride,
                            static_cast<std::size_t>(width) * 4);
            if (callback) callback(std::move(frame));
        }
    } catch (...) {
        std::lock_guard lock(mutex);
        failure = "Screen capture could not deliver a frame.";
    }
    CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
}
@end

namespace munkicast::capture {
struct ScreenCapture::Impl {
    SCStream* stream = nil;
    MCStreamReceiver* receiver = nil;
    dispatch_queue_t queue = dispatch_queue_create("org.munkicast.capture", DISPATCH_QUEUE_SERIAL);
    bool started = false;
};
ScreenCapture::ScreenCapture() : impl_(std::make_unique<Impl>()) {}
ScreenCapture::~ScreenCapture() { stop(); }

std::vector<WlOutputInfo> list_screens(std::string& error) {
    error.clear();
    std::uint32_t count = 0;
    if (CGGetOnlineDisplayList(0, nullptr, &count) != kCGErrorSuccess) {
        error = "Cannot enumerate macOS displays.";
        return {};
    }
    std::vector<CGDirectDisplayID> ids(count);
    if (CGGetOnlineDisplayList(count, ids.data(), &count) != kCGErrorSuccess) {
        error = "Cannot enumerate macOS displays.";
        return {};
    }
    std::vector<WlOutputInfo> result;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto id = ids[i];
        result.push_back({std::to_string(id), "Display " + std::to_string(id),
            static_cast<std::int32_t>(CGDisplayPixelsWide(id)),
            static_cast<std::int32_t>(CGDisplayPixelsHigh(id)), 0});
    }
    return result;
}

std::unique_ptr<ScreenCapture> ScreenCapture::open(const std::string& connector,
                                                  bool cursor, std::string& error) {
    error.clear();
    @autoreleasepool {
        CGDirectDisplayID selected = CGMainDisplayID();
        if (!connector.empty()) {
            const auto parsed = std::from_chars(connector.data(), connector.data() + connector.size(), selected);
            if (parsed.ec != std::errc{} || parsed.ptr != connector.data() + connector.size()) {
                error = "Invalid display identifier.";
                return {};
            }
        }
        if (!CGPreflightScreenCaptureAccess()) {
            CGRequestScreenCaptureAccess();
            error = permission_error;
            return {};
        }
        __block SCShareableContent* content = nil;
        __block NSError* failure = nil;
        auto signal = dispatch_semaphore_create(0);
        [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:YES
            completionHandler:^(SCShareableContent* value, NSError* why) {
                content = value;
                failure = why;
                dispatch_semaphore_signal(signal);
            }];
        if (!wait_for(signal)) { error = "Timed out enumerating screens."; return {}; }
        if (!content) { error = describe(failure); return {}; }
        SCDisplay* display = nil;
        for (SCDisplay* candidate in content.displays)
            if (candidate.displayID == selected) { display = candidate; break; }
        if (!display) { error = "The selected display is no longer connected."; return {}; }
        if (display.width < 1 || display.height < 1 || display.width > 8192 || display.height > 8192 ||
            static_cast<std::uint64_t>(display.width) * static_cast<std::uint64_t>(display.height) * 4 >
                128 * 1024 * 1024) {
            error = "Display dimensions exceed the capture image budget.";
            return {};
        }
        auto capture = std::unique_ptr<ScreenCapture>(new ScreenCapture);
        auto& impl = *capture->impl_;
        impl.receiver = [MCStreamReceiver new];
        impl.receiver->width = static_cast<std::uint32_t>(display.width);
        impl.receiver->height = static_cast<std::uint32_t>(display.height);
        auto config = [SCStreamConfiguration new];
        config.width = static_cast<std::size_t>(display.width);
        config.height = static_cast<std::size_t>(display.height);
        config.pixelFormat = kCVPixelFormatType_32BGRA;
        config.minimumFrameInterval = CMTimeMake(1, 30);
        config.queueDepth = 3;
        config.showsCursor = cursor;
        auto filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
        impl.stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:impl.receiver];
        NSError* output_error = nil;
        if (![impl.stream addStreamOutput:impl.receiver type:SCStreamOutputTypeScreen
                      sampleHandlerQueue:impl.queue error:&output_error]) {
            error = describe(output_error);
            return {};
        }
        return capture;
    }
}
std::uint32_t ScreenCapture::width() const { return impl_->receiver->width; }
std::uint32_t ScreenCapture::height() const { return impl_->receiver->height; }
std::string ScreenCapture::last_error() const {
    std::lock_guard lock(impl_->receiver->mutex);
    return impl_->receiver->failure;
}
void ScreenCapture::start(std::function<void(std::vector<std::uint8_t>&&)> callback) {
    if (impl_->started) return;
    impl_->receiver->callback = std::move(callback);
    impl_->started = true;
    MCStreamReceiver* receiver = impl_->receiver;
    [impl_->stream startCaptureWithCompletionHandler:^(NSError* error) {
        if (error) {
            std::lock_guard lock(receiver->mutex);
            receiver->failure = describe(error);
        }
    }];
}
void ScreenCapture::stop() {
    if (!impl_->started) return;
    impl_->started = false;
    auto signal = dispatch_semaphore_create(0);
    [impl_->stream stopCaptureWithCompletionHandler:^(NSError*) { dispatch_semaphore_signal(signal); }];
    (void)wait_for(signal);
    // Drain callbacks before destroying the renderer's session captured by callback.
    dispatch_sync(impl_->queue, ^{ impl_->receiver->callback = {}; });
}
} // namespace munkicast::capture
