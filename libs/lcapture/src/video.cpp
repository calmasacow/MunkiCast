// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcapture/video.hpp"
#include "lcapture/video_buffer.hpp"
#include "video_signal.hpp"
#include <lcore/log.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <optional>
#include <vector>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

namespace munkicast::capture {
namespace {
int call(int fd, unsigned long request, void* arg) {
    int result;
    do { result = ioctl(fd, request, arg); } while (result < 0 && errno == EINTR);
    return result;
}
bool integer(std::string_view text, int& value) {
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    return ec == std::errc{} && end == text.data() + text.size() && value > 0;
}
bool capture_node(int fd, v4l2_capability& caps) {
    if (call(fd, VIDIOC_QUERYCAP, &caps) < 0) return false;
    auto flags = (caps.capabilities & V4L2_CAP_DEVICE_CAPS) ? caps.device_caps : caps.capabilities;
    return (flags & V4L2_CAP_VIDEO_CAPTURE) && (flags & V4L2_CAP_STREAMING);
}
std::expected<detail::SignalMode, std::string> read_signal(int fd, v4l2_dv_timings* detected = nullptr) {
    v4l2_dv_timings timings{};
    if (call(fd, VIDIOC_QUERY_DV_TIMINGS, &timings) < 0)
        return std::unexpected("Incoming signal timing unavailable; select an explicit capture "
                               "resolution and frame rate, or Use current device mode.");
    if (detected) *detected = timings;
    return detail::signal_mode(timings);
}
std::optional<v4l2_fract> matching_interval(int fd, std::uint32_t format, unsigned width,
                                          unsigned height, const detail::SignalMode& signal) {
    std::optional<v4l2_fract> best;
    double closest = 1e9;
    v4l2_frmivalenum candidate{};
    candidate.pixel_format = format;
    candidate.width = width;
    candidate.height = height;
    for (; candidate.index < 1024; ++candidate.index) {
        if (call(fd, VIDIOC_ENUM_FRAMEINTERVALS, &candidate) < 0) {
            if (candidate.index == 0) return v4l2_fract{signal.denominator, signal.numerator};
            break;
        }
        if (candidate.type != V4L2_FRMIVAL_TYPE_DISCRETE)
            return v4l2_fract{signal.denominator, signal.numerator};
        const auto interval = candidate.discrete;
        if (!detail::matches_signal_rate(signal, interval.denominator, interval.numerator)) continue;
        const double distance = std::abs(static_cast<double>(interval.denominator) /
                                         interval.numerator - signal.fps());
        if (distance < closest) { closest = distance; best = interval; }
    }
    return best;
}
AVPixelFormat pixel_format(std::uint32_t fmt) {
    switch (fmt) {
    case V4L2_PIX_FMT_NV12: return AV_PIX_FMT_NV12;
    case V4L2_PIX_FMT_YUYV: return AV_PIX_FMT_YUYV422;
    case V4L2_PIX_FMT_YUV420: return AV_PIX_FMT_YUV420P;
    case V4L2_PIX_FMT_YVU420: return AV_PIX_FMT_YUV420P;
    case V4L2_PIX_FMT_P010: return AV_PIX_FMT_P010LE;
    case V4L2_PIX_FMT_BGR24: return AV_PIX_FMT_BGR24;
    case V4L2_PIX_FMT_RGB24: return AV_PIX_FMT_RGB24;
    default: return AV_PIX_FMT_NONE;
    }
}
std::string fourcc(std::uint32_t code) {
    std::string text(4, ' ');
    for (unsigned i = 0; i < 4; ++i) text[i] = static_cast<char>((code >> (8 * i)) & 0xff);
    return text;
}
bool supported(std::uint32_t code) {
    return pixel_format(code) != AV_PIX_FMT_NONE ||
           (code == V4L2_PIX_FMT_MJPEG && avcodec_find_decoder(AV_CODEC_ID_MJPEG));
}
}

std::vector<VideoFormat> list_video_formats(const std::string& path) {
    std::vector<VideoFormat> formats;
    if (!path.starts_with("/dev/video") && !path.starts_with("/dev/v4l/")) return formats;
    const int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return formats;
    v4l2_fmtdesc description{};
    description.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    while (call(fd, VIDIOC_ENUM_FMT, &description) == 0) {
        if (supported(description.pixelformat)) {
            std::string name(reinterpret_cast<const char*>(description.description),
                             strnlen(reinterpret_cast<const char*>(description.description),
                                     sizeof(description.description)));
            if (description.flags & V4L2_FMT_FLAG_EMULATED) name += " (Emulated)";
            formats.push_back({fourcc(description.pixelformat), std::move(name)});
        }
        ++description.index;
    }
    ::close(fd);
    return formats;
}

std::vector<VideoDevice> list_video_devices() {
    std::vector<VideoDevice> result;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/video4linux", ec)) {
        const auto node = "/dev/" + entry.path().filename().string();
        const int fd = ::open(node.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        v4l2_capability caps{};
        v4l2_format fmt{};
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (capture_node(fd, caps) && call(fd, VIDIOC_G_FMT, &fmt) == 0) {
            std::string path = node;
            for (const auto& link : std::filesystem::directory_iterator("/dev/v4l/by-id", ec)) {
                if (std::filesystem::canonical(link.path(), ec) == node) {
                    path = link.path().string();
                    break;
                }
            }
            result.push_back({path, reinterpret_cast<const char*>(caps.card),
                static_cast<int>(fmt.fmt.pix.width), static_cast<int>(fmt.fmt.pix.height)});
        }
        ::close(fd);
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.path < b.path; });
    return result;
}

struct VideoCapture::State {
    int fd = -1;
    struct Buffer { void* data = MAP_FAILED; std::size_t size = 0; };
    std::vector<Buffer> buffers;
    v4l2_format format{};
    SwsContext* converter = nullptr;
    AVCodecContext* decoder = nullptr;
    AVFrame* decoded = nullptr;
    AVPacket* packet = nullptr;
    VideoOptions options;
    double negotiated_fps = 0;
    std::optional<detail::SignalMode> signal;
    bool match_resolution = false, match_rate = false;
    std::chrono::steady_clock::time_point signal_checked{};
    std::string colour_range;
    VideoLayout raw = VideoLayout::Bgra;
    bool bt709 = false, full_range = false;
    /// Set once the first P010 frame has been looked at: whether its pixels really carry ten
    /// bits, and so whether the PQ roll off below applies. Undecided until then, because the
    /// signal's depth cannot be asked for -- see `plane_is_truly_ten_bit`.
    std::optional<bool> ten_bit;
    /// PQ code value (ten bits) to an SDR component. Built once; the alternative is a `pow` per
    /// component, and a 4K frame has 25 million of them.
    std::vector<std::uint8_t> pq_lut;
    /// 16-bit RGBA scratch for the tone-mapped path, and the converter that fills it.
    std::vector<std::uint16_t> deep;
    SwsContext* deep_converter = nullptr;
    /// The device path, for the one line said when the PQ decision is made.
    std::string path_for_log;
    std::chrono::nanoseconds timeout{};
    std::atomic<bool> stopping{false};
    std::thread thread;
    bool streaming = false;
    ~State() {
        stopping = true;
        if (thread.joinable()) thread.join();
        if (streaming) {
            auto type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            (void)call(fd, VIDIOC_STREAMOFF, &type);
        }
        for (auto& buffer : buffers)
            if (buffer.data != MAP_FAILED) ::munmap(buffer.data, buffer.size);
        sws_freeContext(converter);
        sws_freeContext(deep_converter);
        av_packet_free(&packet);
        av_frame_free(&decoded);
        avcodec_free_context(&decoder);
        if (fd >= 0) ::close(fd);
    }
    bool reset() {
        auto type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (call(fd, VIDIOC_STREAMOFF, &type) < 0) return false;
        streaming = false;
        for (std::size_t i = 0; i < buffers.size(); ++i) {
            v4l2_buffer buffer{};
            buffer.type = type;
            buffer.memory = V4L2_MEMORY_MMAP;
            buffer.index = static_cast<unsigned>(i);
            if (call(fd, VIDIOC_QBUF, &buffer) < 0) return false;
        }
        if (call(fd, VIDIOC_STREAMON, &type) < 0) return false;
        streaming = true;
        return true;
    }
    void run(const Callback& callback) {
        const auto& f = format.fmt.pix;
        // The pool must outsize the jitter queue: the queue only evicts on push, so a smaller pool
        // runs dry and stays dry whenever nothing samples the source. The extra four leases are
        // the sampled frame, one held by a render, one in the GPU cache, and one being written.
        const std::size_t auto_pool = 4 + (options.buffering
            ? VideoBuffer::recommended_max_queue(VideoBuffer::recommended_delay_frames(negotiated_fps))
            : 0);
        const std::size_t pool_count = options.pool_size ? options.pool_size : auto_pool;
        std::vector<std::shared_ptr<VideoFrame>> pool(pool_count);
        for (auto& frame : pool) {
            frame = std::make_shared<VideoFrame>();
            frame->width = static_cast<int>(f.width);
            frame->height = static_cast<int>(f.height);
            const auto pixels = static_cast<std::size_t>(f.width) * f.height;
            frame->pixels.resize(raw == VideoLayout::Bgra ? pixels * 4 :
                                 raw == VideoLayout::Yuyv ? pixels * 2 : pixels * 3 / 2);
            frame->layout = raw;
            frame->bt709 = bt709;
            frame->full_range = full_range;
        }
        auto deadline = std::chrono::steady_clock::now() + timeout;
        bool reported_timeout = false;
        auto pool_warned = std::chrono::steady_clock::time_point{};
        std::uint64_t pool_drops = 0;
        while (!stopping) {
            pollfd event{fd, POLLIN, 0};
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            const int ready = ::poll(&event, 1, static_cast<int>(std::clamp<std::int64_t>(remaining, 0, 100)));
            if (ready < 0 && errno == EINTR) continue;
            if (ready == 0) {
                if (std::chrono::steady_clock::now() < deadline) continue;
                if (!reported_timeout) lc::warn("video capture timed out after {} frame periods", options.timeout_frames);
                reported_timeout = true;
                if (options.auto_reset && !reset()) {
                    lc::warn("cannot reset video capture: {}", std::strerror(errno));
                    break;
                }
                deadline = std::chrono::steady_clock::now() + timeout;
                continue;
            }
            if (ready < 0 || (event.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
            v4l2_buffer buffer{};
            buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            buffer.memory = V4L2_MEMORY_MMAP;
            if (call(fd, VIDIOC_DQBUF, &buffer) < 0) {
                if (errno == EAGAIN) continue;
                break;
            }
            if (buffer.index >= buffers.size()) break;
            // Keep one buffer dequeued. Bound draining so a fast producer cannot starve conversion.
            if (!options.buffering) {
                bool failed = false;
                for (std::size_t i = 1; i < buffers.size(); ++i) {
                    auto next = buffer;
                    if (call(fd, VIDIOC_DQBUF, &next) < 0) {
                        failed = errno != EAGAIN;
                        break;
                    }
                    if (next.index >= buffers.size() || call(fd, VIDIOC_QBUF, &buffer) < 0) {
                        failed = true;
                        break;
                    }
                    buffer = next;
                }
                if (failed) break;
            }
            deadline = std::chrono::steady_clock::now() + timeout;
            reported_timeout = false;
            auto free = std::find_if(pool.begin(), pool.end(), [](const auto& p) { return p.use_count() == 1; });
            if (free == pool.end()) {
                ++pool_drops;
                const auto now = std::chrono::steady_clock::now();
                if (pool_warned == std::chrono::steady_clock::time_point{} ||
                    now - pool_warned >= std::chrono::seconds(5)) {
                    lc::warn("video capture pool exhausted ({} dropped); consumer fell behind",
                             pool_drops);
                    pool_warned = now;
                }
            }
            const std::size_t plane = static_cast<std::size_t>(f.bytesperline) * f.height;
            std::size_t need = plane;
            if (f.pixelformat == V4L2_PIX_FMT_NV12 || f.pixelformat == V4L2_PIX_FMT_YUV420 ||
                f.pixelformat == V4L2_PIX_FMT_YVU420 || f.pixelformat == V4L2_PIX_FMT_P010)
                need += plane / 2;
            if (decoder) need = 1;
            if (free != pool.end() && !(buffer.flags & V4L2_BUF_FLAG_ERROR) &&
                buffer.bytesused >= need && buffer.bytesused <= buffers[buffer.index].size) {
                (*free)->sequence = buffer.sequence;
                (*free)->captured_at = {};
                if ((buffer.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC &&
                    buffer.timestamp.tv_sec >= 0 && buffer.timestamp.tv_usec >= 0 &&
                    buffer.timestamp.tv_usec < 1000000)
                    (*free)->captured_at = std::chrono::steady_clock::time_point{
                        std::chrono::seconds(buffer.timestamp.tv_sec) +
                        std::chrono::microseconds(buffer.timestamp.tv_usec)};
                const auto* data = static_cast<const std::uint8_t*>(buffers[buffer.index].data);
                const std::uint8_t* src[4] = {data, nullptr, nullptr, nullptr};
                int stride[4] = {static_cast<int>(f.bytesperline), 0, 0, 0};
                bool valid = true;
                if (decoder) {
                    av_packet_unref(packet);
                    av_frame_unref(decoded);
                    valid = av_new_packet(packet, static_cast<int>(buffer.bytesused)) >= 0;
                    if (valid) {
                        std::memcpy(packet->data, data, buffer.bytesused);
                        valid = avcodec_send_packet(decoder, packet) >= 0 &&
                                avcodec_receive_frame(decoder, decoded) >= 0 &&
                                decoded->width == static_cast<int>(f.width) &&
                                decoded->height == static_cast<int>(f.height);
                    }
                    if (valid) {
                        converter = sws_getCachedContext(converter, decoded->width, decoded->height,
                            static_cast<AVPixelFormat>(decoded->format), decoded->width, decoded->height,
                            AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
                        valid = converter != nullptr;
                        if (valid) {
                            const auto* matrix = sws_getCoefficients(decoded->colorspace == AVCOL_SPC_BT709
                                ? SWS_CS_ITU709 : SWS_CS_ITU601);
                            const int full = colour_range == "Full" ||
                                (colour_range != "Partial" && decoded->color_range == AVCOL_RANGE_JPEG);
                            valid = sws_setColorspaceDetails(converter, matrix, full, matrix, 1,
                                                            0, 1 << 16, 1 << 16) >= 0;
                        }
                        for (int i = 0; i < 4; ++i) {
                            src[i] = decoded->data[i];
                            stride[i] = decoded->linesize[i];
                        }
                    }
                } else if (f.pixelformat == V4L2_PIX_FMT_NV12 || f.pixelformat == V4L2_PIX_FMT_P010) {
                    src[1] = data + plane;
                    stride[1] = stride[0];
                } else if (f.pixelformat == V4L2_PIX_FMT_YUV420 || f.pixelformat == V4L2_PIX_FMT_YVU420) {
                    src[1] = data + plane;
                    src[2] = src[1] + plane / 4;
                    stride[1] = stride[2] = stride[0] / 2;
                    if (f.pixelformat == V4L2_PIX_FMT_YVU420) std::swap(src[1], src[2]);
                }
                if (raw != VideoLayout::Bgra) {
                    // Repack to tight rows; the GPU converts. YVU420 swaps planes to I420 order.
                    auto* out = (*free)->pixels.data();
                    const auto w = static_cast<std::size_t>(f.width), h = static_cast<std::size_t>(f.height);
                    const auto rows = [&](const std::uint8_t* from, int from_stride,
                                          std::size_t bytes, std::size_t count) {
                        const auto step = static_cast<std::size_t>(from_stride);
                        if (step == bytes) {
                            std::memcpy(out, from, bytes * count);
                            out += bytes * count;
                            return;
                        }
                        for (std::size_t y = 0; y < count; ++y, out += bytes)
                            std::memcpy(out, from + y * step, bytes);
                    };
                    if (raw == VideoLayout::Yuyv) {
                        rows(src[0], stride[0], w * 2, h);
                    } else if (static_cast<std::size_t>(stride[0]) == w &&
                               (f.pixelformat == V4L2_PIX_FMT_NV12 ||
                                f.pixelformat == V4L2_PIX_FMT_YUV420)) {
                        // Tight contiguous Y + chroma planes: one memcpy instead of 2,160 calls.
                        std::memcpy(out, src[0], w * h * 3 / 2);
                    } else {
                        rows(src[0], stride[0], w, h);
                        if (raw == VideoLayout::Nv12)
                            rows(src[1], stride[1], w, h / 2);
                        else {
                            rows(src[1], stride[1], w / 2, h / 2);
                            rows(src[2], stride[2], w / 2, h / 2);
                        }
                    }
                    callback(*free);
                    if (call(fd, VIDIOC_QBUF, &buffer) < 0) break;
                    continue;
                }
                // A PQ signal is decided once, from the first frame's own low bits, because the
                // card will not say: the 4K X reports Rec.709 on a PQ feed and answers
                // VIDIOC_QUERY_DV_TIMINGS with ENOTTY (issue #20). Only P010 is asked, since an
                // 8-bit format cannot be carrying ten bits to begin with.
                // Asked of every frame until one has a picture in it: this card sends two blank
                // frames first, and a blank frame's low bits are zero whatever the depth.
                if (f.pixelformat == V4L2_PIX_FMT_P010 && options.ten_bit && !ten_bit) {
                    ten_bit = detail::plane_is_truly_ten_bit(
                        reinterpret_cast<const std::uint16_t*>(src[0]),
                        static_cast<std::size_t>(f.width) * f.height);
                    if (ten_bit && *ten_bit) {
                        pq_lut.resize(1024);
                        for (int code = 0; code < 1024; ++code)
                            pq_lut[static_cast<std::size_t>(code)] = static_cast<std::uint8_t>(
                                detail::pq_to_sdr(code / 1023.0) * 255.0 + 0.5);
                        lc::info("video capture: 10-bit PQ content on {}; tone-mapping to SDR",
                                 path_for_log);
                    } else if (ten_bit) {
                        lc::info("video capture: P010 on {} carries 8-bit values; no tone-mapping",
                                 path_for_log);
                    }
                }
                const bool tone_map = ten_bit.value_or(false) && !pq_lut.empty();
                if (tone_map) {
                    // Through 16-bit RGBA first. swscale does the matrix and the range, never a
                    // transfer curve, so what lands here is still PQ-coded -- which is exactly
                    // what the LUT wants. Measured 11.3 ms for a 4K frame.
                    deep.resize(static_cast<std::size_t>(f.width) * f.height * 4u);
                    std::uint8_t* deep_dst[4] = {reinterpret_cast<std::uint8_t*>(deep.data()),
                                                 nullptr, nullptr, nullptr};
                    int deep_stride[4] = {static_cast<int>(f.width) * 8, 0, 0, 0};
                    if (valid && sws_scale(deep_converter, src, stride, 0,
                                           static_cast<int>(f.height), deep_dst, deep_stride) ==
                                     static_cast<int>(f.height)) {
                        auto* out = (*free)->pixels.data();
                        const auto* in = deep.data();
                        const auto count = static_cast<std::size_t>(f.width) * f.height;
                        for (std::size_t i = 0; i < count; ++i) {
                            // BGRA out, RGBA in; the ten significant bits sit at the top.
                            out[i * 4 + 0] = pq_lut[in[i * 4 + 2] >> 6];
                            out[i * 4 + 1] = pq_lut[in[i * 4 + 1] >> 6];
                            out[i * 4 + 2] = pq_lut[in[i * 4 + 0] >> 6];
                            out[i * 4 + 3] = 255;
                        }
                        callback(*free);
                    }
                } else {
                    std::uint8_t* dst[4] = {(*free)->pixels.data(), nullptr, nullptr, nullptr};
                    int dst_stride[4] = {static_cast<int>(f.width) * 4, 0, 0, 0};
                    if (valid && sws_scale(converter, src, stride, 0, static_cast<int>(f.height), dst, dst_stride)
                        == static_cast<int>(f.height)) callback(*free);
                }
            }
            if (call(fd, VIDIOC_QBUF, &buffer) < 0) break;
        }
        if (!stopping) lc::warn("video capture stopped: device disconnected or streaming failed");
        callback({});
    }
};

VideoCapture::VideoCapture(std::unique_ptr<State> state) : state_(std::move(state)) {}
VideoCapture::~VideoCapture() = default;
double VideoCapture::negotiated_fps() const { return state_->negotiated_fps; }
bool VideoCapture::signal_changed() {
    if (!state_->signal) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now - state_->signal_checked < std::chrono::seconds(1)) return false;
    state_->signal_checked = now;
    const auto signal = read_signal(state_->fd);
    if (!signal) return false;
    return (state_->match_resolution && (signal->width != state_->signal->width ||
                                         signal->height != state_->signal->height)) ||
        (state_->match_rate && std::abs(signal->fps() - state_->signal->fps()) >
                                  state_->signal->fps() * 0.0001);
}
void VideoCapture::stop() {
    state_->stopping = true;
    if (state_->thread.joinable()) state_->thread.join();
}
void VideoCapture::start(Callback callback) {
    if (!state_->thread.joinable())
        state_->thread = std::thread([this, callback = std::move(callback)] { state_->run(callback); });
}

std::unique_ptr<VideoCapture> VideoCapture::open(const std::string& path,
    const std::string& resolution, const std::string& rate, const std::string& range,
    std::string& error, const VideoOptions& options) {
    auto state = std::make_unique<State>();
    auto fail = [&](const std::string& why) -> std::unique_ptr<VideoCapture> { error = why; return {}; };
    if (options.timeout_frames < 2 || options.timeout_frames > 120)
        return fail("frames until timeout must be an integer from 2 to 120");
    state->options = options;
    state->colour_range = range;
    if (!path.starts_with("/dev/video") && !path.starts_with("/dev/v4l/"))
        return fail("select a V4L2 video device");
    state->fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (state->fd < 0) return fail(std::strerror(errno));
    v4l2_capability caps{};
    if (!capture_node(state->fd, caps)) return fail("device is not a streaming video capture node");
    state->match_resolution = resolution == "Match incoming signal";
    state->match_rate = rate == "Match incoming signal";
    if (state->match_resolution || state->match_rate) {
        v4l2_dv_timings timings{};
        auto signal = read_signal(state->fd, &timings);
        if (!signal) return fail(signal.error());
        if (call(state->fd, VIDIOC_S_DV_TIMINGS, &timings) < 0 && errno != ENOTTY)
            return fail("Device could not apply the detected incoming signal timing.");
        state->signal = *signal;
        state->signal_checked = std::chrono::steady_clock::now();
        lc::info("incoming video signal: {}x{} at {:.3f} fps on {}",
                 signal->width, signal->height, signal->fps(), path);
    }
    auto& fmt = state->format;
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (call(state->fd, VIDIOC_G_FMT, &fmt) < 0) return fail(std::strerror(errno));
    v4l2_streamparm param{};
    param.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (call(state->fd, VIDIOC_G_PARM, &param) < 0) return fail(std::strerror(errno));
    int width = static_cast<int>(fmt.fmt.pix.width), height = static_cast<int>(fmt.fmt.pix.height);
    if (state->match_resolution) {
        width = state->signal->width;
        height = state->signal->height;
    } else if (!resolution.empty() && resolution != "Leave unchanged" &&
               resolution != "Use current device mode") {
        const auto x = resolution.find('x');
        if (x == std::string::npos || !integer(std::string_view(resolution).substr(0, x), width) ||
            !integer(std::string_view(resolution).substr(x + 1), height)) return fail("invalid capture resolution");
    }
    if (width <= 0 || height <= 0 || width > 8192 || height > 8192 || width % 2 || height % 2)
        return fail("unsupported capture dimensions");
    bool found = false;
    std::uint32_t selected = 0;
    if (!options.format.empty() && options.format != "Auto") {
        if (options.format.size() != 4) return fail("invalid video format");
        for (unsigned i = 0; i < 4; ++i)
            selected |= static_cast<std::uint32_t>(static_cast<unsigned char>(options.format[i])) << (8 * i);
        if (!supported(selected)) return fail("unsupported video format");
    }
    // Planar 4:2:0 keeps NV12's USB bandwidth but uses swscale's fast unscaled RGB converter:
    // measured at 1440p, YUV420 1.19 ms against NV12's 7.80 ms, and NV12 is retained for devices
    // without YU12. So 8-bit comes first. `ten_bit` puts P010 at the front instead, for a source the operator has said is HDR -- the card cannot be asked
    // what depth is arriving (issue #20), so this is the answer rather than a probe. A card with
    // no P010 falls through to the same 8-bit order it would have used anyway.
    const std::uint32_t preference[] = {
        options.ten_bit ? V4L2_PIX_FMT_P010 : V4L2_PIX_FMT_YUV420,
        options.ten_bit ? V4L2_PIX_FMT_YUV420 : V4L2_PIX_FMT_NV12,
        options.ten_bit ? V4L2_PIX_FMT_NV12 : V4L2_PIX_FMT_BGR24,
        V4L2_PIX_FMT_YUYV, V4L2_PIX_FMT_RGB24, V4L2_PIX_FMT_MJPEG, V4L2_PIX_FMT_YVU420,
        options.ten_bit ? V4L2_PIX_FMT_BGR24 : V4L2_PIX_FMT_P010};
    // Check whether a format advertises the explicitly requested frame interval (when
    // VIDIOC_ENUM_FRAMEINTERVALS is supported), so Auto mode never picks a 60 fps format when
    // 120 fps was asked for (e.g. P010 vs YU12 on Elgato 4K X).
    std::optional<v4l2_fract> explicit_interval;
    if (!state->match_rate && !rate.empty() && rate != "Leave unchanged" &&
        rate != "Use current device mode") {
        int num = 0, den = 1;
        if (rate == "59.94") { num = 60000; den = 1001; }
        else if (rate == "29.97") { num = 30000; den = 1001; }
        else if (!integer(rate, num) || num > 240) return fail("invalid capture frame rate");
        explicit_interval = v4l2_fract{static_cast<unsigned>(den), static_cast<unsigned>(num)};
    }
    const auto format_supports_rate = [&](std::uint32_t code, unsigned w, unsigned h,
                                          const v4l2_fract& want) {
        v4l2_frmivalenum candidate{};
        candidate.pixel_format = code;
        candidate.width = w;
        candidate.height = h;
        bool saw_discrete = false;
        for (; candidate.index < 1024; ++candidate.index) {
            if (call(state->fd, VIDIOC_ENUM_FRAMEINTERVALS, &candidate) < 0)
                return candidate.index == 0; // Enumeration unsupported: let VIDIOC_S_PARM decide.
            if (candidate.type != V4L2_FRMIVAL_TYPE_DISCRETE)
                return true;
            saw_discrete = true;
            if (static_cast<std::uint64_t>(candidate.discrete.numerator) * want.denominator ==
                static_cast<std::uint64_t>(candidate.discrete.denominator) * want.numerator)
                return true;
        }
        return !saw_discrete;
    };
    for (auto code : preference) {
        if (selected && code != selected) continue;
        fmt.fmt.pix.width = static_cast<std::uint32_t>(width);
        fmt.fmt.pix.height = static_cast<std::uint32_t>(height);
        fmt.fmt.pix.pixelformat = code;
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
        if (call(state->fd, VIDIOC_TRY_FMT, &fmt) == 0 && fmt.fmt.pix.pixelformat == code &&
            fmt.fmt.pix.width == static_cast<unsigned>(width) && fmt.fmt.pix.height == static_cast<unsigned>(height)) {
            if (state->match_rate && !matching_interval(state->fd, code, fmt.fmt.pix.width,
                                                        fmt.fmt.pix.height, *state->signal)) continue;
            if (!selected && explicit_interval &&
                !format_supports_rate(code, fmt.fmt.pix.width, fmt.fmt.pix.height,
                                      *explicit_interval))
                continue;
            found = true;
            break;
        }
    }
    if (!found) return fail(state->match_rate
        ? "No supported capture format matches the incoming signal rate at this resolution."
        : "video format is not supported at this resolution");
    if (call(state->fd, VIDIOC_S_FMT, &fmt) < 0) return fail(std::strerror(errno));
    if (fmt.fmt.pix.width != static_cast<unsigned>(width) || fmt.fmt.pix.height != static_cast<unsigned>(height) ||
        !supported(fmt.fmt.pix.pixelformat) || (selected && fmt.fmt.pix.pixelformat != selected))
        return fail("device changed requested capture mode");
    const auto& f = fmt.fmt.pix;
    const bool compressed = f.pixelformat == V4L2_PIX_FMT_MJPEG;
    if (f.field != V4L2_FIELD_NONE) return fail("interlaced capture is not supported yet");
    const unsigned bpp = (f.pixelformat == V4L2_PIX_FMT_BGR24 || f.pixelformat == V4L2_PIX_FMT_RGB24) ? 3u :
                         (f.pixelformat == V4L2_PIX_FMT_YUYV || f.pixelformat == V4L2_PIX_FMT_P010 ? 2u : 1u);
    if ((!compressed && (f.bytesperline < f.width * bpp || f.bytesperline > 65536)) ||
        !f.sizeimage || f.sizeimage > 512u * 1024u * 1024u) return fail("invalid capture buffer layout");
    const bool planar = f.pixelformat == V4L2_PIX_FMT_NV12 || f.pixelformat == V4L2_PIX_FMT_YUV420 ||
                        f.pixelformat == V4L2_PIX_FMT_YVU420 || f.pixelformat == V4L2_PIX_FMT_P010;
    const std::size_t plane = static_cast<std::size_t>(f.bytesperline) * f.height;
    if (!compressed && ((planar && f.bytesperline % 2) || f.sizeimage < plane + (planar ? plane / 2 : 0)))
        return fail("invalid capture plane layout");
    if (state->match_rate) {
        const auto interval = matching_interval(state->fd, f.pixelformat, f.width, f.height,
                                                *state->signal);
        if (!interval) return fail("Device has no capture rate matching the incoming signal.");
        param.parm.capture.timeperframe = *interval;
    } else if (!rate.empty() && rate != "Leave unchanged" && rate != "Use current device mode") {
        int num = 0, den = 1;
        if (rate == "59.94") { num = 60000; den = 1001; }
        else if (rate == "29.97") { num = 30000; den = 1001; }
        else if (!integer(rate, num) || num > 240) return fail("invalid capture frame rate");
        param.parm.capture.timeperframe = {static_cast<unsigned>(den), static_cast<unsigned>(num)};
    }
    const auto requested = param.parm.capture.timeperframe;
    if (!requested.numerator || !requested.denominator) return fail("invalid capture frame rate");
    if (call(state->fd, VIDIOC_S_PARM, &param) < 0) return fail(std::strerror(errno));
    if (call(state->fd, VIDIOC_G_PARM, &param) < 0) return fail(std::strerror(errno));
    const auto interval = param.parm.capture.timeperframe;
    if (!interval.numerator || !interval.denominator ||
        (state->match_rate ? !detail::matches_signal_rate(*state->signal, interval.denominator,
                                                        interval.numerator) :
         static_cast<std::uint64_t>(interval.numerator) * requested.denominator !=
         static_cast<std::uint64_t>(interval.denominator) * requested.numerator))
        return fail("device does not support requested frame rate");
    state->negotiated_fps = static_cast<double>(interval.denominator) / interval.numerator;
    const double timeout_seconds = static_cast<double>(options.timeout_frames) * interval.numerator / interval.denominator;
    if (timeout_seconds <= 0 || timeout_seconds > 3600) return fail("invalid capture timeout interval");
    state->timeout = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(timeout_seconds));
    // An HDR signal is captured rather than refused (ADR-0071). A 4K X fed by a console or a
    // modern PC sees HDR on the wire as a matter of course, and refusing it left the operator
    // turning HDR off at the source. Delivery is still SDR.
    //
    // The transfer curve *is* now handled, for P010 (issue #20). Measured on a 4K X fed a PQ
    // loop: the card reports Colorspace sRGB and Transfer Function Rec.709 regardless, so none
    // of the colorimetry below fires, and decoding PQ code values as Rec.709 gamma returned a
    // frame spanning 27-154 of 255 where the card's own 8-bit conversion of the same signal gave
    // 0-230 -- flat and dark. The roll off is applied per frame at the converter, keyed on the
    // frame's own low bits rather than on anything the card claims.
    //
    // Rec.2100 HLG carries no V4L2 transfer code of its own -- it is BT.2020 primaries with the
    // HLG curve -- so the two HDR curves are told apart by `xfer_func`, and BT.2020 primaries
    // with any other curve is wide-gamut SDR, which is what it is.
    const auto colour = detail::signal_colour(f.colorspace, f.xfer_func);
    const bool pq = colour.pq, hlg = colour.hlg, wide = colour.wide;
    if (colour.hdr())
        lc::info("video capture: {} input on {}", pq ? "Rec.2100 PQ" : "Rec.2100 HLG", path);
    else if (wide)
        lc::info("video capture: BT.2020 primaries on {}; decoding with the 2020 matrix", path);
    if (compressed) {
        const auto* codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
        state->decoder = avcodec_alloc_context3(codec);
        state->decoded = av_frame_alloc();
        state->packet = av_packet_alloc();
        if (state->decoder) state->decoder->max_pixels = static_cast<std::int64_t>(width) * height;
        if (!codec || !state->decoder || !state->decoded || !state->packet ||
            avcodec_open2(state->decoder, codec, nullptr) < 0)
            return fail("cannot open Motion-JPEG decoder");
    } else {
        state->converter = sws_getContext(width, height, pixel_format(f.pixelformat), width, height,
                                         AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!state->converter) return fail("cannot create capture pixel converter");
        int matrix = f.ycbcr_enc == V4L2_YCBCR_ENC_709 || f.colorspace == V4L2_COLORSPACE_REC709
                         ? SWS_CS_ITU709 : SWS_CS_ITU601;
        // BT.2020 has its own matrix. Decoding 2020 YCbCr with the 709 or 601 coefficients is
        // what makes an HDR capture come back with the wrong hue rather than merely flat.
        if (wide || f.ycbcr_enc == V4L2_YCBCR_ENC_BT2020) matrix = SWS_CS_BT2020;
        int full = f.quantization == V4L2_QUANTIZATION_FULL_RANGE || f.colorspace == V4L2_COLORSPACE_JPEG;
        if (range == "Full") full = 1;
        else if (range == "Partial") full = 0;
        state->bt709 = matrix == SWS_CS_ITU709;
        state->full_range = full;
        state->path_for_log = path;
        // A second converter to 16-bit RGBA, used only if the first P010 frame proves to carry
        // ten bits. Built here rather than on that frame so the decision costs no allocation on
        // the capture thread; a P010 feed that turns out to be 8-bit simply never uses it.
        if (f.pixelformat == V4L2_PIX_FMT_P010) {
            state->deep_converter =
                sws_getContext(width, height, pixel_format(f.pixelformat), width, height,
                               AV_PIX_FMT_RGBA64LE, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!state->deep_converter) return fail("cannot create 10-bit capture converter");
            const int* deep_coefficients = sws_getCoefficients(matrix);
            if (sws_setColorspaceDetails(state->deep_converter, deep_coefficients, full,
                                         deep_coefficients, 1, 0, 1 << 16, 1 << 16) < 0)
                return fail("invalid colour range");
        }
        // Even sizes keep chroma planes whole; P010 and RGB stay on the CPU path.
        if (options.raw_yuv && width % 2 == 0 && height % 2 == 0)
            state->raw = f.pixelformat == V4L2_PIX_FMT_YUYV ? VideoLayout::Yuyv
                       : f.pixelformat == V4L2_PIX_FMT_NV12 ? VideoLayout::Nv12
                       : f.pixelformat == V4L2_PIX_FMT_YUV420 || f.pixelformat == V4L2_PIX_FMT_YVU420
                           ? VideoLayout::I420 : VideoLayout::Bgra;
        const int* coefficients = sws_getCoefficients(matrix);
        if (sws_setColorspaceDetails(state->converter, coefficients, full, coefficients, 1, 0, 1 << 16, 1 << 16) < 0)
            return fail("unsupported capture colour conversion");
        // Not tone-mapped here, and that is deliberate rather than unfinished. swscale's
        // colour conversion covers the matrix and the range; it does not convert a transfer
        // curve, so there is no honest way to roll off PQ or HLG highlights at this layer.
        // What this branch achieves is that the capture *works* and has the right hue and
        // range instead of being refused outright.
        //
        // The picture is therefore flat, with highlights above SDR white clipped. The roll off
        // belongs in the compositor, where `filter.hdr-tonemap` already lives and already
        // works in linear light -- said once at open, so an operator does not conclude the card
        // is broken.
        if (pq || hlg)
            lc::warn("video capture on {}: HDR highlights are clipped, not rolled off; add the "
                     "HDR tone-map filter to this source for a graded picture", path);
    }
    if (!range.empty() && range != "Default" && range != "Full" && range != "Partial")
        return fail("invalid colour range");
    v4l2_requestbuffers request{};
    // High-rate capture (120/144 Hz) gets an 8-buffer kernel ring (~67 ms at 120 Hz) so
    // brief scheduling jitter never causes UVC driver drops before VIDIOC_DQBUF.
    request.count = state->negotiated_fps > 75.0 ? 8 : 4;
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    request.memory = V4L2_MEMORY_MMAP;
    if (call(state->fd, VIDIOC_REQBUFS, &request) < 0 || request.count < 2 || request.count > 32)
        return fail("cannot allocate capture buffers (device may be busy)");
    for (unsigned i = 0; i < request.count; ++i) {
        v4l2_buffer buffer{};
        buffer.type = request.type;
        buffer.memory = request.memory;
        buffer.index = i;
        if (call(state->fd, VIDIOC_QUERYBUF, &buffer) < 0 || buffer.length < f.sizeimage ||
            buffer.length > 512u * 1024u * 1024u) return fail("invalid mapped capture buffer");
        void* data = ::mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE, MAP_SHARED, state->fd, buffer.m.offset);
        if (data == MAP_FAILED) return fail(std::strerror(errno));
        state->buffers.push_back({data, buffer.length});
        if (call(state->fd, VIDIOC_QBUF, &buffer) < 0) return fail(std::strerror(errno));
    }
    auto type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (call(state->fd, VIDIOC_STREAMON, &type) < 0) return fail(std::strerror(errno));
    state->streaming = true;
    lc::info("video capture: {}x{} {} at {}/{} fps on {}", width, height, fourcc(f.pixelformat),
        param.parm.capture.timeperframe.denominator, param.parm.capture.timeperframe.numerator, path);
    return std::unique_ptr<VideoCapture>(new VideoCapture(std::move(state)));
}
} // namespace munkicast::capture
