// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <lcapture/screen.hpp>

#import <CoreGraphics/CoreGraphics.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <atomic>
#include <charconv>
#include <cmath>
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
SCShareableContent* shareable(bool on_screen_only, std::string& error) {
    // SkyLight asserts unless the CoreGraphics server connection exists; the renderer has no
    // AppKit, so make it here.
    (void)CGMainDisplayID();
    __block SCShareableContent* content = nil;
    __block NSError* failure = nil;
    auto signal = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:on_screen_only
        completionHandler:^(SCShareableContent* value, NSError* why) {
            content = value;
            failure = why;
            dispatch_semaphore_signal(signal);
        }];
    if (!wait_for(signal)) { error = "Timed out enumerating shareable content."; return nil; }
    if (!content) error = failure ? describe(failure) : "No shareable content.";
    return content;
}
/// Application windows worth offering. Games and players often sit on floating levels, so the
/// normal through floating levels count (0-8 exclusive of the notification layer's chrome);
/// the menu bar (24), Dock (20), notifications and the cursor sit higher or have no titled app.
bool listable(SCWindow* window) {
    NSString* app = window.owningApplication.applicationName;
    return app.length && window.windowLayer >= 0 && window.windowLayer <= 3 &&
           window.frame.size.width >= 32 && window.frame.size.height >= 32;
}
SCWindow* find_window(SCShareableContent* content, const std::string& id) {
    std::uint32_t wanted = 0;
    const auto parsed = std::from_chars(id.data(), id.data() + id.size(), wanted);
    if (parsed.ec != std::errc{} || parsed.ptr != id.data() + id.size()) return nil;
    for (SCWindow* window in content.windows)
        if (window.windowID == wanted) return window;
    return nil;
}
/// Backing pixels per point on the display a window mostly sits on.
double window_scale(SCShareableContent* content, SCWindow* window) {
    double best = 0, scale = 1;
    for (SCDisplay* display in content.displays) {
        const auto overlap = CGRectIntersection(display.frame, window.frame);
        const double area = CGRectIsNull(overlap) ? 0 : overlap.size.width * overlap.size.height;
        if (area <= best) continue;
        best = area;
        if (auto mode = CGDisplayCopyDisplayMode(display.displayID)) {
            if (CGDisplayModeGetWidth(mode) > 0)
                scale = static_cast<double>(CGDisplayModeGetPixelWidth(mode)) /
                        static_cast<double>(CGDisplayModeGetWidth(mode));
            CGDisplayModeRelease(mode);
        }
    }
    return scale;
}
}

@interface MCStreamReceiver : NSObject <SCStreamOutput, SCStreamDelegate> {
@public
    std::function<void(std::vector<std::uint8_t>&&)> callback;
    std::mutex mutex;
    std::string failure;
    std::uint32_t width, height;
    /// Window streams: the window was resized, closed or lost; reopen at its current size.
    std::atomic<bool> stale;
}
@end
@implementation MCStreamReceiver
- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    stale = true;  // A closed window stops its stream; a window stream reopens or reports.
    std::lock_guard lock(mutex);
    failure = describe(error);
}
- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample
       ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) return;
    CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(sample);
    if (!pixels) return;
    // A resized window keeps its stream size and letterboxes into it; ask for a reopen instead.
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        NSDictionary* info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(attachments, 0);
        CGRect content{};
        if (info[SCStreamFrameInfoContentRect] &&
            CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)info[SCStreamFrameInfoContentRect], &content)) {
            const double scale = info[SCStreamFrameInfoScaleFactor] ? [info[SCStreamFrameInfoScaleFactor] doubleValue] : 1;
            const auto w = std::lround(content.size.width * scale), h = std::lround(content.size.height * scale);
            if (std::abs(w - static_cast<long>(width)) > 2 || std::abs(h - static_cast<long>(height)) > 2) stale = true;
        }
    }
    if (CVPixelBufferGetWidth(pixels) != width || CVPixelBufferGetHeight(pixels) != height ||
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

std::vector<WlWindowInfo> list_windows(std::string& error) {
    error.clear();
    @autoreleasepool {
        if (!CGPreflightScreenCaptureAccess()) { error = permission_error; return {}; }
        SCShareableContent* content = shareable(true, error);
        if (!content) return {};
        std::vector<WlWindowInfo> result;
        for (SCWindow* window in content.windows) {
            if (!listable(window)) continue;
            NSString* app = window.owningApplication.applicationName;
            NSString* title = window.title.length ? window.title : app;
            result.push_back({std::to_string(window.windowID), title ? title.UTF8String : "",
                              app ? app.UTF8String : ""});
        }
        return result;
    }
}

bool window_size(const std::string& id, int& width, int& height, std::string& error) {
    error.clear();
    @autoreleasepool {
        if (!CGPreflightScreenCaptureAccess()) { error = permission_error; return false; }
        SCShareableContent* content = shareable(false, error);
        SCWindow* window = content ? find_window(content, id) : nil;
        if (!window) { if (error.empty()) error = "The selected window is no longer open."; return false; }
        const double scale = window_scale(content, window);
        width = static_cast<int>(std::lround(window.frame.size.width * scale));
        height = static_cast<int>(std::lround(window.frame.size.height * scale));
        return width > 0 && height > 0;
    }
}

std::unique_ptr<ScreenCapture> ScreenCapture::open(const std::string& connector, bool cursor,
                                                  std::string& error, bool window_target) {
    error.clear();
    @autoreleasepool {
        if (!CGPreflightScreenCaptureAccess()) {
            CGRequestScreenCaptureAccess();
            error = permission_error;
            return {};
        }
        // Off-screen windows (minimized, another Space) stay capturable once chosen.
        SCShareableContent* content = shareable(!window_target, error);
        if (!content) return {};
        SCContentFilter* filter = nil;
        std::size_t width = 0, height = 0;
        if (window_target) {
            SCWindow* window = find_window(content, connector);
            if (!window) { error = "The selected window is no longer open."; return {}; }
            const double scale = window_scale(content, window);
            width = static_cast<std::size_t>(std::lround(window.frame.size.width * scale));
            height = static_cast<std::size_t>(std::lround(window.frame.size.height * scale));
            filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:window];
        } else {
            CGDirectDisplayID selected = CGMainDisplayID();
            if (!connector.empty()) {
                const auto parsed = std::from_chars(connector.data(), connector.data() + connector.size(), selected);
                if (parsed.ec != std::errc{} || parsed.ptr != connector.data() + connector.size()) {
                    error = "Invalid display identifier.";
                    return {};
                }
            }
            SCDisplay* display = nil;
            for (SCDisplay* candidate in content.displays)
                if (candidate.displayID == selected) { display = candidate; break; }
            if (!display) { error = "The selected display is no longer connected."; return {}; }
            width = static_cast<std::size_t>(display.width);
            height = static_cast<std::size_t>(display.height);
            filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
        }
        if (width < 1 || height < 1 || width > 8192 || height > 8192 ||
            static_cast<std::uint64_t>(width) * height * 4 > 128 * 1024 * 1024) {
            error = window_target ? "Window dimensions exceed the capture image budget."
                                  : "Display dimensions exceed the capture image budget.";
            return {};
        }
        auto capture = std::unique_ptr<ScreenCapture>(new ScreenCapture);
        auto& impl = *capture->impl_;
        impl.receiver = [MCStreamReceiver new];
        impl.receiver->width = static_cast<std::uint32_t>(width);
        impl.receiver->height = static_cast<std::uint32_t>(height);
        impl.receiver->stale = false;
        auto config = [SCStreamConfiguration new];
        config.width = width;
        config.height = height;
        config.pixelFormat = kCVPixelFormatType_32BGRA;
        // Games and video want their full rate; a still desktop costs nothing (damage-driven).
        config.minimumFrameInterval = window_target ? CMTimeMake(1, 120) : CMTimeMake(1, 30);
        config.queueDepth = 3;
        config.showsCursor = cursor;
        if (window_target) config.ignoreShadowsSingleWindow = YES;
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
bool ScreenCapture::stale() const { return impl_->receiver->stale; }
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
