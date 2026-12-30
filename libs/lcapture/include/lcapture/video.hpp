// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#ifdef __APPLE__
struct __CVBuffer;
#endif
namespace munkicast::capture {
struct VideoDevice {
    std::string path, name;
    int width = 0, height = 0;
};
std::vector<VideoDevice> list_video_devices();
struct VideoFormat { std::string code, name; };
std::vector<VideoFormat> list_video_formats(const std::string& path);
struct VideoOptions {
    std::string format; // Empty or Auto selects a supported format.
    bool buffering = true;
    bool auto_reset = false;
    int timeout_frames = 5;
    /// Deliver YUYV/I420/NV12/P010 untouched for the GPU to convert, instead of BGRA from swscale.
    bool raw_yuv = false;
    /// What the source sends. TenBit prefers a 10-bit capture format, Hdr also tone-maps its PQ
    /// signal to SDR.
    ///
    /// The operator says, because nothing else can: the one HDR card tested answers
    /// VIDIOC_QUERY_DV_TIMINGS with ENOTTY and enumerates P010 whatever is plugged in (issue
    /// #20), and it fills all ten bits even from an 8-bit sRGB desktop, so the pixels do not
    /// tell either. A card with no 10-bit format ignores it.
    enum class Signal : std::uint8_t { Standard, TenBit, Hdr } signal = Signal::Standard;
    /// Minimum userspace frame leases (0 = automatic based on buffering and negotiated rate).
    std::size_t pool_size = 0;
    /// macOS only. Auto reads external devices straight from CoreMediaIO, bypassing the
    /// AVCaptureSession graph and the system video effects (Vision, Reactions) it runs on every
    /// frame; Apple's built-in cameras keep AVFoundation. Cmio/AVFoundation force one path.
    enum class Backend : std::uint8_t { Auto, Cmio, AVFoundation } backend = Backend::Auto;
    friend bool operator==(const VideoOptions&, const VideoOptions&) = default;
};
#ifdef __APPLE__
/// True when Auto would read this device through CoreMediaIO.
[[nodiscard]] bool cmio_by_default(const std::string& path);
#endif
/// Raw camera layouts the GPU compositor converts itself. Bgra is already converted.
enum class VideoLayout : std::uint8_t { Bgra, Yuyv, I420, Nv12, P010 };
struct VideoFrame {
    int width = 0, height = 0;
    /// Driver sequence, including frames discarded by the low-latency dequeue path.
    std::uint32_t sequence = 0;
    /// V4L2 monotonic capture time; empty when the driver supplies another clock.
    std::chrono::steady_clock::time_point captured_at{};
    /// Tightly packed BGRA8, or for a YUV layout the tightly packed planes (Y, then U/V or UV).
    std::vector<std::uint8_t> pixels;
    VideoLayout layout = VideoLayout::Bgra;
    bool bt709 = false, full_range = false, bt2020 = false;
    /// A PQ (HDR) signal the compositor still has to roll off to SDR. Raw layouts only.
    bool pq = false;
#ifdef __APPLE__
    /// Raw NV12 only: the retained capture CVPixelBuffer instead of copied `pixels`, which then
    /// stay empty. IOSurface-backed, so the Metal compositor samples it without a host copy.
    std::shared_ptr<__CVBuffer> surface{};
#endif
};
class VideoCapture {
  public:
    using Callback = std::function<void(std::shared_ptr<const VideoFrame>)>;
    static std::unique_ptr<VideoCapture> open(const std::string& path,
        const std::string& resolution, const std::string& rate, const std::string& range,
        std::string& error, const VideoOptions& options = {});
    ~VideoCapture();
    void start(Callback callback);
    void stop();
    [[nodiscard]] double negotiated_fps() const;
#ifdef __APPLE__
    [[nodiscard]] std::string last_error() const;
#endif
    /// Poll incoming timing at most once per second for automatic modes. Explicit modes stay fixed.
    [[nodiscard]] bool signal_changed();
  private:
    struct State;
    explicit VideoCapture(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};
} // namespace munkicast::capture
