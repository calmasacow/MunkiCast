// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lcut/media.hpp"

#include "lcut/gpu.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/display.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <lcomp/image.hpp>
#include <list>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <filesystem>
#include <windows.h>
#endif

namespace lcut {
namespace {

/// Files kept open. A timeline cuts between a handful of sources over and over; opening one
/// again at every cut is a visible hitch.
constexpr std::size_t kOpenFiles = 12;
/// Frames kept from going backwards or stepping to and fro, by how much they weigh.
constexpr std::size_t kFrameBytes = 192ULL * 1024 * 1024;
/// And what the card's decoders may hold between them. One for UHD is half a gigabyte.
constexpr std::size_t kDecoderBytes = 1536ULL * 1024 * 1024;
/// And the frames kept on it, of all the files together.
constexpr std::size_t kCardBytes = 192ULL * 1024 * 1024;
/// How long before a frame that is wanted every one is decoded, so that the one before it, and
/// how long that lasts, are what they are.
constexpr double kNear = 0.15;
/// How many frames may be read before a shot that was coming is taken not to be.
constexpr std::uint64_t kReserved = 2000;
constexpr int kSoundBlock = kSampleRate;
constexpr std::size_t kSoundBlocks = 90;

#ifdef _WIN32
int read_shared(void* file, std::uint8_t* to, int size) {
    DWORD got = 0;
    if (!ReadFile(file, to, DWORD(size), &got, nullptr))
        return AVERROR(EIO);
    return got > 0 ? int(got) : AVERROR_EOF;
}

std::int64_t seek_shared(void* file, std::int64_t to, int whence) {
    LARGE_INTEGER at{};
    if ((whence & AVSEEK_SIZE) != 0)
        return GetFileSizeEx(file, &at) ? at.QuadPart : AVERROR(EIO);
    // SEEK_SET, SEEK_CUR and SEEK_END are FILE_BEGIN, FILE_CURRENT and FILE_END.
    LARGE_INTEGER wanted{};
    wanted.QuadPart = to;
    return SetFilePointerEx(file, wanted, &at, DWORD(whence & ~AVSEEK_FORCE)) ? at.QuadPart
                                                                              : AVERROR(EIO);
}
#endif

void close_file(AVFormatContext* p) {
#ifdef _WIN32
    AVIOContext* io = p && (p->flags & AVFMT_FLAG_CUSTOM_IO) != 0 ? p->pb : nullptr;
    avformat_close_input(&p);
    if (io) {
        CloseHandle(io->opaque);
        av_freep(&io->buffer);
        avio_context_free(&io);
    }
#else
    avformat_close_input(&p);
#endif
}

/// Null if it is not a file FFmpeg can read.
AVFormatContext* open_file(const std::string& path) {
    AVFormatContext* raw = nullptr;
#ifdef _WIN32
    // FFmpeg's own way of opening a file keeps anybody from moving or renaming it for as long
    // as it is open, and here that is for as long as a timeline has it.
    const std::filesystem::path wide(std::u8string(path.begin(), path.end()));
    HANDLE file = CreateFileW(wide.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return nullptr;
    constexpr int kBuffer = 64 * 1024;
    auto* buffer = static_cast<unsigned char*>(av_malloc(kBuffer));
    AVIOContext* io = buffer ? avio_alloc_context(buffer, kBuffer, 0, file, read_shared, nullptr,
                                                  seek_shared)
                             : nullptr;
    raw = io ? avformat_alloc_context() : nullptr;
    if (raw) {
        raw->pb = io;
        raw->flags |= AVFMT_FLAG_CUSTOM_IO;
        if (avformat_open_input(&raw, path.c_str(), nullptr, nullptr) >= 0)
            return raw;
    }
    // Not opened: FFmpeg has let go of its own part, and the rest is ours.
    if (io)
        av_freep(&io->buffer);
    else
        av_free(buffer);
    avio_context_free(&io);
    CloseHandle(file);
    return nullptr;
#else
    return avformat_open_input(&raw, path.c_str(), nullptr, nullptr) >= 0 ? raw : nullptr;
#endif
}

struct FormatDeleter {
    void operator()(AVFormatContext* p) const { close_file(p); }
};

struct CodecDeleter {
    void operator()(AVCodecContext* p) const { avcodec_free_context(&p); }
};

struct FrameDeleter {
    void operator()(AVFrame* p) const { av_frame_free(&p); }
};

struct PacketDeleter {
    void operator()(AVPacket* p) const { av_packet_free(&p); }
};

struct SwsDeleter {
    void operator()(SwsContext* p) const { sws_freeContext(p); }
};

struct SwrDeleter {
    void operator()(SwrContext* p) const { swr_free(&p); }
};

/// What frames decoded on a card are called: by Vulkan, Direct3D or VideoToolbox.
AVPixelFormat format_on(const AVBufferRef* card) {
    if (!card)
        return AV_PIX_FMT_NONE;
    switch (reinterpret_cast<const AVHWDeviceContext*>(card->data)->type) {
    case AV_HWDEVICE_TYPE_VULKAN:
        return AV_PIX_FMT_VULKAN;
    case AV_HWDEVICE_TYPE_D3D11VA:
        return AV_PIX_FMT_D3D11;
    case AV_HWDEVICE_TYPE_VIDEOTOOLBOX:
        return AV_PIX_FMT_VIDEOTOOLBOX;
    default:
        return AV_PIX_FMT_NONE;
    }
}

/// One stream of one file, open and decoding.
struct Stream {
    std::unique_ptr<AVFormatContext, FormatDeleter> format;
    std::unique_ptr<AVCodecContext, CodecDeleter> codec;
    std::unique_ptr<AVFrame, FrameDeleter> frame{av_frame_alloc()};
    std::unique_ptr<AVPacket, PacketDeleter> packet{av_packet_alloc()};
    AVStream* stream = nullptr;
    /// The time the file's own clock starts at, which is not always zero.
    double origin = 0.0;
    bool draining = false;
    /// Nothing has been read since it was opened, so it is at its beginning.
    bool fresh = false;
    /// Pictures from before this that no other is made from need not be decoded: they are only
    /// on the way. It is most of what a jump into the middle of a file costs.
    std::atomic<double> skip_before = -1.0;

    /// The frame after `frame`, being decoded while that one is drawn. Two shots in a transition
    /// are then decoded side by side, and not one after the other. Last, so that it is the first
    /// to go: that waits for it.
    std::unique_ptr<AVFrame, FrameDeleter> coming{av_frame_alloc()};
    std::future<bool> ahead;

    void read_ahead() {
        if (!ahead.valid())
            ahead = std::async(std::launch::async, [this] { return decode(*coming); });
    }

    /// Whatever was read ahead is not wanted after all.
    void settle() {
        if (ahead.valid() && ahead.get())
            av_frame_unref(coming.get());
    }

    /// The card's decoder if there is one for it, which only the first frame can say for sure.
    static AVPixelFormat choose(AVCodecContext* c, const AVPixelFormat* offered) {
        const AVPixelFormat wanted = format_on(c->hw_device_ctx);
        for (const AVPixelFormat* f = offered; *f != AV_PIX_FMT_NONE; ++f)
            if (*f == wanted)
                return *f;
        return avcodec_default_get_format(c, offered);
    }

    /// `card` is the FFmpeg device to decode on, or null.
    bool open(const std::string& path, AVMediaType type, AVBufferRef* card = nullptr) {
        settle();
        AVFormatContext* raw = open_file(path);
        if (!raw)
            return false;
        format.reset(raw);
        if (avformat_find_stream_info(raw, nullptr) < 0)
            return false;
        const AVCodec* decoder = nullptr;
        const int index = av_find_best_stream(raw, type, -1, -1, &decoder, 0);
        if (index < 0 || !decoder)
            return false;
        stream = raw->streams[index];
        for (unsigned i = 0; i < raw->nb_streams; ++i)
            if (int(i) != index)
                raw->streams[i]->discard = AVDISCARD_ALL;
        codec.reset(avcodec_alloc_context3(decoder));
        if (!codec || avcodec_parameters_to_context(codec.get(), stream->codecpar) < 0)
            return false;
        codec->pkt_timebase = stream->time_base;
        // Half the machine at most: a show may be on air from the rest of it.
        codec->thread_count = int(std::clamp(std::thread::hardware_concurrency() / 2, 1U, 8U));
        for (int i = 0; card; ++i) {
            const AVCodecHWConfig* config = avcodec_get_hw_config(decoder, i);
            if (!config)
                break;
            if (config->pix_fmt != format_on(card) ||
                !(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
                continue;
            codec->hw_device_ctx = av_buffer_ref(card);
            codec->get_format = choose;
            codec->thread_count = 1;
            // Those in hand here, over and above what the decoder keeps for itself.
            codec->extra_hw_frames = 5;
            break;
        }
        if (avcodec_open2(codec.get(), decoder, nullptr) < 0)
            return false;
        origin = raw->start_time != AV_NOPTS_VALUE ? double(raw->start_time) / AV_TIME_BASE : 0.0;
        fresh = true;
        return true;
    }

    void seek(double seconds) {
        settle();
        // A JPEG on its own has nothing more to give, in some FFmpegs, once told to go anywhere.
        if (std::exchange(fresh, false) && seconds <= 0.0)
            return;
        const auto to = std::int64_t((std::max(0.0, seconds) + origin) * AV_TIME_BASE);
        // To the keyframe at or before it. Some containers cannot say; then from the start.
        if (avformat_seek_file(format.get(), -1, INT64_MIN, to, to, 0) < 0)
            av_seek_frame(format.get(), -1, 0, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(codec.get());
        draining = false;
    }

    /// The next frame, into `frame`. False at the end of the file.
    bool next() {
        if (!ahead.valid())
            return decode(*frame);
        if (!ahead.get())
            return false;
        av_frame_unref(frame.get());
        av_frame_move_ref(frame.get(), coming.get());
        return true;
    }

    bool decode(AVFrame& into) {
        fresh = false;
        for (;;) {
            const int got = avcodec_receive_frame(codec.get(), &into);
            if (got == 0)
                return true;
            if (got != AVERROR(EAGAIN) || draining)
                return false;
            for (;;) {
                const int read = av_read_frame(format.get(), packet.get());
                if (read < 0) {
                    draining = true;
                    avcodec_send_packet(codec.get(), nullptr);
                    break;
                }
                const bool ours = packet->stream_index == stream->index;
                if (ours) {
                    const std::int64_t pts = packet->pts;
                    codec->skip_frame =
                        pts != AV_NOPTS_VALUE &&
                                double(pts) * av_q2d(stream->time_base) - origin < skip_before
                            ? AVDISCARD_NONREF
                            : AVDISCARD_DEFAULT;
                    avcodec_send_packet(codec.get(), packet.get());
                }
                av_packet_unref(packet.get());
                if (ours)
                    break;
            }
        }
    }

    [[nodiscard]] double time_of(const AVFrame& f) const {
        const std::int64_t pts =
            f.best_effort_timestamp != AV_NOPTS_VALUE ? f.best_effort_timestamp : f.pts;
        return pts == AV_NOPTS_VALUE ? -1.0 : double(pts) * av_q2d(stream->time_base) - origin;
    }
};

} // namespace

// ---- pictures --------------------------------------------------------------------------------

struct MediaReader::Video {
    Stream in;
    bool good = false;
    bool still = false;
    std::uint64_t used = 0;
    /// The picture this was last read for.
    std::uint64_t read_for = 0;
    /// When it was opened for a shot still to come, by the reader's clock. 0 once that has.
    std::uint64_t expected = 0;
    double expected_at = 0.0;
    double length = 0.0;
    /// How long one frame lasts, for when the next one does not say.
    double each = 1.0 / 30.0;
    /// Quarter turns clockwise to put a phone's picture the right way up.
    int turns = 0;
    double pixel_shape = 1.0;
    std::size_t pixels = 0;

    /// The frame last decoded and the one after it, which is what says how long it lasts.
    std::unique_ptr<AVFrame, FrameDeleter> held{av_frame_alloc()};
    double held_at = -1.0;
    double next_at = -1.0;
    bool have = false;
    bool have_next = false;
    bool finished = false;

    std::unique_ptr<SwsContext, SwsDeleter> scaler;
    /// What `scaler` was made for.
    std::array<int, 5> scales{};

    /// Whether the frame in hand is the one at `at`.
    [[nodiscard]] bool shows(double at) const {
        return have && at >= held_at && at < (have_next ? next_at : held_at + each);
    }

    /// Whether that frame has been made this size already.
    [[nodiscard]] bool kept_at(double at, int w, int h) const {
        return std::ranges::any_of(
            kept, [&](const Kept& k) { return k.w == w && k.h == h && at >= k.from && at < k.to; });
    }

    /// Whether reading on to it beats seeking.
    [[nodiscard]] bool nearby(double at) const { return have && at >= held_at && at < held_at + 3.0; }

    struct Kept {
        double from = 0.0;
        double to = 0.0;
        int w = 0;
        int h = 0;
        ImagePtr picture;
    };

    std::list<Kept> kept;
    std::size_t weight = 0;
    double asked = 0.0;

    /// Move on a frame. The frame in hand becomes the one that was coming.
    bool step() {
        if (!have_next) {
            if (finished || !in.next()) {
                finished = true;
                return false;
            }
            next_at = in.time_of(*in.frame);
            if (next_at < 0.0 && have)
                next_at = held_at + each;
            have_next = true;
        }
        av_frame_unref(held.get());
        av_frame_move_ref(held.get(), in.frame.get());
        held_at = next_at;
        have = true;
        have_next = false;
        if (in.next()) {
            next_at = in.time_of(*in.frame);
            if (next_at < 0.0)
                next_at = held_at + each;
            have_next = true;
        } else {
            finished = true;
        }
        return true;
    }

    static std::unique_ptr<Video> open(const std::string& path, AVBufferRef* card) {
        auto v = std::make_unique<Video>();
        v->good = v->in.open(path, AVMEDIA_TYPE_VIDEO, card);
        if (!v->good) {
            // One that was there and would not open is not one to ask for frames.
            v->in.codec.reset();
            v->good = v->read_still(path);
            return v;
        }
        const AVStream& s = *v->in.stream;
        const AVRational rate = av_guess_frame_rate(v->in.format.get(), v->in.stream, nullptr);
        if (rate.num > 0 && rate.den > 0)
            v->each = av_q2d(av_inv_q(rate));
        const auto duration = v->in.format->duration;
        v->length = duration != AV_NOPTS_VALUE ? double(duration) / AV_TIME_BASE : 0.0;
        v->still = s.nb_frames == 1 || (duration == AV_NOPTS_VALUE && s.nb_frames <= 1) ||
                   (s.disposition & AV_DISPOSITION_ATTACHED_PIC);
        if (const std::string_view name = v->in.format->iformat->name;
            name.starts_with("image2") || name.ends_with("_pipe"))
            v->still = true;
        const AVRational sar =
            av_guess_sample_aspect_ratio(v->in.format.get(), v->in.stream, nullptr);
        if (sar.num > 0 && sar.den > 0)
            v->pixel_shape = av_q2d(sar);
        const AVCodecParameters& par = *s.codecpar;
        v->pixels = std::size_t(par.width) * std::size_t(par.height);
        if (const AVPacketSideData* side = av_packet_side_data_get(
                par.coded_side_data, par.nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX)) {
            const double angle =
                av_display_rotation_get(reinterpret_cast<const std::int32_t*>(side->data));
            if (std::isfinite(angle))
                v->turns = ((int(std::lround(-angle / 90.0)) % 4) + 4) % 4;
        }
        return v;
    }

    /// A picture FFmpeg here cannot read: the one that comes with Qt has no PNG in it. Then it is
    /// all in hand from the start, with no file open behind it.
    bool read_still(const std::string& path) {
        const auto image = lcomp::decode_image(path);
        if (!image)
            return false;
        held->format = AV_PIX_FMT_RGBA;
        held->width = image->width;
        held->height = image->height;
        if (av_frame_get_buffer(held.get(), 0) < 0)
            return false;
        const auto row = std::size_t(image->width) * 4;
        for (int y = 0; y < image->height; ++y)
            std::copy_n(image->pixels.data() + std::size_t(y) * row, row,
                        held->data[0] + std::ptrdiff_t(y) * held->linesize[0]);
        held_at = 0.0;
        still = have = finished = true;
        return true;
    }

    /// Going `backwards`, the ones passed on the way are kept, so none of them can be skipped.
    bool start(double at, bool backwards) {
        in.skip_before = backwards ? -1.0 : at - kNear;
        in.seek(at);
        have = have_next = finished = false;
        return step();
    }

    /// Go to the keyframe before `at`, from where it is read up to.
    bool go(const std::string& path, double at, bool backwards = false) {
        const bool any = start(at, backwards);
        if (in.codec->hw_device_ctx && (!any || !held->hw_frames_ctx)) {
            // Not one the card can decode after all. From here on it is this side's, with threads.
            if (!in.open(path, AVMEDIA_TYPE_VIDEO) || !start(at, backwards))
                return false;
        } else if (!any) {
            return false;
        }
        // It can land late, which some files do. Then it is from the beginning.
        return held_at <= at + each || start(0.0, backwards);
    }

    static std::size_t weigh(const Image& image) {
        return image.stride() * std::size_t(image.height);
    }

    /// What its decoder holds on the card.
    [[nodiscard]] std::size_t held_there() const {
        if (!good || !in.codec || !in.codec->hw_device_ctx)
            return 0;
        return pixels * 3 / 2 * 40;
    }

    void remember(double from, double to, ImagePtr picture, int w, int h) {
        weight += weigh(*picture);
        kept.push_front({from, to, w, h, std::move(picture)});
        while (weight > kFrameBytes && kept.size() > 2) {
            weight -= weigh(*kept.back().picture);
            kept.pop_back();
        }
    }

    ImagePtr convert(int box_w, int box_h, Gpu* gpu) {
        const AVFrame& f = *held;
        // Shaped as it should be seen: pixels that are not square, and a picture on its side.
        double pw = f.width * pixel_shape;
        double ph = f.height;
        if (turns % 2)
            std::swap(pw, ph);
        const double k = std::min({double(box_w) / pw, double(box_h) / ph});
        // Never made bigger here; whoever draws it can do that as well and with less to carry.
        const double shrink = std::min(1.0, k);
        int w = std::max(1, int(std::lround(pw * shrink)));
        int h = std::max(1, int(std::lround(ph * shrink)));
        if (gpu)
            if (ImagePtr made = gpu->decoded(f, w, h, turns))
                return made;
        if (f.hw_frames_ctx)
            return nullptr;
        const int sw = turns % 2 ? h : w;
        const int sh = turns % 2 ? w : h;

        const auto* desc = av_pix_fmt_desc_get(AVPixelFormat(f.format));
        const bool alpha = desc && (desc->flags & AV_PIX_FMT_FLAG_ALPHA);
        // The old names that carried the range in them; the scaler wants the plain one.
        const auto plain = [](int format) {
            switch (format) {
            case AV_PIX_FMT_YUVJ420P:
                return AV_PIX_FMT_YUV420P;
            case AV_PIX_FMT_YUVJ422P:
                return AV_PIX_FMT_YUV422P;
            case AV_PIX_FMT_YUVJ444P:
                return AV_PIX_FMT_YUV444P;
            default:
                return AVPixelFormat(format);
            }
        };
        if (const std::array<int, 5> wanted{f.width, f.height, plain(f.format), sw, sh};
            !scaler || scales != wanted) {
            scaler.reset(sws_alloc_context());
            SwsContext* s = scaler.get();
            if (!s)
                return nullptr;
            av_opt_set_int(s, "srcw", f.width, 0);
            av_opt_set_int(s, "srch", f.height, 0);
            av_opt_set_int(s, "src_format", plain(f.format), 0);
            av_opt_set_int(s, "dstw", sw, 0);
            av_opt_set_int(s, "dsth", sh, 0);
            av_opt_set_int(s, "dst_format", AV_PIX_FMT_RGBA, 0);
            av_opt_set_int(s, "sws_flags", SWS_BILINEAR | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, 0);
            // A quarter of the machine: this was most of what a frame cost.
            av_opt_set_int(s, "threads",
                           std::clamp(std::thread::hardware_concurrency() / 4, 1U, 4U), 0);
            if (sws_init_context(s, nullptr, nullptr) < 0) {
                scaler.reset();
                return nullptr;
            }
            scales = wanted;
        }
        // A file that does not say which matrix it was made with is taken to be what its size
        // says it is.
        const int matrix =
            f.colorspace == AVCOL_SPC_BT2020_NCL || f.colorspace == AVCOL_SPC_BT2020_CL
                ? SWS_CS_BT2020
            : f.colorspace == AVCOL_SPC_BT709 ? SWS_CS_ITU709
            : f.colorspace == AVCOL_SPC_UNSPECIFIED
                ? (f.height >= 720 ? SWS_CS_ITU709 : SWS_CS_ITU601)
                : SWS_CS_ITU601;
        const int* coefficients = sws_getCoefficients(matrix);
        const bool full = f.color_range == AVCOL_RANGE_JPEG || plain(f.format) != f.format;
        sws_setColorspaceDetails(scaler.get(), coefficients, full, coefficients, 1, 0, 1 << 16,
                                 1 << 16);

        auto out = std::make_shared<Image>(sw, sh);
        // As frames, which is the only way it will use more than one thread. The buffer is the
        // picture's own; the frame only borrows it.
        const std::unique_ptr<AVFrame, FrameDeleter> to{av_frame_alloc()};
        if (!to)
            return nullptr;
        to->width = sw;
        to->height = sh;
        to->format = AV_PIX_FMT_RGBA;
        to->data[0] = out->px.data();
        to->linesize[0] = int(out->stride());
        to->buf[0] = av_buffer_create(
            out->px.data(), out->px.size(), [](void*, std::uint8_t*) {}, nullptr, 0);
        if (!to->buf[0] || sws_scale_frame(scaler.get(), to.get(), &f) < 0)
            return nullptr;
        if (alpha) {
            parallel(sh, [&](int y0, int y1) {
                for (int y = y0; y < y1; ++y) {
                    std::uint8_t* row = out->row(y);
                    for (int x = 0; x < sw; ++x, row += 4)
                        for (int c = 0; c < 3; ++c)
                            row[c] = std::uint8_t((row[c] * row[3] + 127) / 255);
                }
            });
        } else {
            parallel(sh, [&](int y0, int y1) {
                for (int y = y0; y < y1; ++y) {
                    std::uint8_t* row = out->row(y);
                    for (int x = 0; x < sw; ++x)
                        row[std::size_t(x) * 4 + 3] = 255;
                }
            });
            out->opaque = true;
        }
        if (turns == 0)
            return out;
        auto turned = std::make_shared<Image>(w, h);
        turned->opaque = out->opaque;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const int sx = turns == 1 ? y : turns == 2 ? sw - 1 - x : sw - 1 - y;
                const int sy = turns == 1 ? sh - 1 - x : turns == 2 ? sh - 1 - y : x;
                std::copy_n(out->row(sy) + sx * 4, 4, turned->row(y) + x * 4);
            }
        return turned;
    }
};

struct MediaReader::Audio {
    Stream in;
    bool good = false;
    std::uint64_t used = 0;
    std::unique_ptr<SwrContext, SwrDeleter> resampler;
    /// A second of sound each, by which second it is.
    std::map<std::int64_t, std::vector<float>> blocks;
    std::list<std::int64_t> recent;
    /// Decoded and not yet put in a block, and the sample its first one is.
    std::vector<float> spare;
    std::int64_t spare_at = 0;
    std::int64_t reached = -1;
    bool ended = false;

    /// Decode a little further.
    bool more() {
        if (!in.next())
            return false;
        const AVFrame& f = *in.frame;
        if (!resampler) {
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            SwrContext* raw = nullptr;
            if (swr_alloc_set_opts2(&raw, &stereo, AV_SAMPLE_FMT_FLT, kSampleRate, &f.ch_layout,
                                    AVSampleFormat(f.format), f.sample_rate, 0, nullptr) < 0)
                return false;
            resampler.reset(raw);
            if (swr_init(raw) < 0)
                return false;
        }
        const double at = in.time_of(f);
        const std::int64_t first =
            at < -0.5 && reached >= 0 ? reached : std::llround(at * kSampleRate);
        if (reached < 0) {
            reached = first;
            spare_at = first;
            spare.clear();
        } else if (first > reached + kSampleRate / 100) {
            // A hole in the file is a silence as long, not a shift of everything after it.
            const auto gap = std::min<std::int64_t>(first - reached, kSampleRate * 30);
            spare.resize(spare.size() + std::size_t(gap) * 2, 0.0F);
            reached += gap;
        }
        const int room = swr_get_out_samples(resampler.get(), f.nb_samples);
        const std::size_t old = spare.size();
        spare.resize(old + std::size_t(std::max(0, room)) * 2);
        auto* to = reinterpret_cast<std::uint8_t*>(spare.data() + old);
        const int got =
            swr_convert(resampler.get(), &to, room,
                        const_cast<const std::uint8_t**>(f.extended_data), f.nb_samples);
        spare.resize(old + std::size_t(std::max(0, got)) * 2);
        reached += std::max(0, got);
        return true;
    }

    /// The second of sound that starts at `index`, or null past the end.
    const std::vector<float>* block(std::int64_t index) {
        if (index < 0)
            return nullptr;
        if (const auto it = blocks.find(index); it != blocks.end())
            return &it->second;
        const std::int64_t from = index * kSoundBlock;
        // Near enough ahead to read on to; otherwise go there, landing early enough for a
        // codec that needs a run-up to have had one.
        if (reached < 0 || from < spare_at || from > reached + 4LL * kSoundBlock) {
            in.seek(double(from) / kSampleRate - 0.25);
            resampler.reset();
            spare.clear();
            reached = -1;
            ended = false;
        }
        while (!ended && (reached < 0 || reached < from + kSoundBlock))
            ended = !more();
        if (reached < 0 || reached <= from)
            return nullptr;
        std::vector<float> made(std::size_t(kSoundBlock) * 2, 0.0F);
        for (std::int64_t i = std::max(from, spare_at); i < std::min(from + kSoundBlock, reached);
             ++i)
            for (std::int64_t c = 0; c < 2; ++c)
                made[std::size_t((i - from) * 2 + c)] = spare[std::size_t((i - spare_at) * 2 + c)];
        // What comes after this second is the start of the next; what came before is done with.
        if (const std::int64_t done = std::min(from + kSoundBlock, reached) - spare_at; done > 0) {
            spare.erase(spare.begin(), spare.begin() + std::ptrdiff_t(done * 2));
            spare_at += done;
        }
        recent.push_front(index);
        if (recent.size() > kSoundBlocks) {
            blocks.erase(recent.back());
            recent.pop_back();
        }
        return &(blocks[index] = std::move(made));
    }
};

struct MediaReader::Coming {
    std::string path;
    double seconds = 0.0;
    /// Set when it is wanted at once, and the shot on screen is no longer to be given way to.
    std::shared_ptr<std::atomic<bool>> hurry;
    std::future<std::unique_ptr<Video>> video;
};

MediaReader::MediaReader(std::shared_ptr<Gpu> gpu) : gpu_(std::move(gpu)) {}

MediaReader::~MediaReader() = default;

void MediaReader::close() {
    coming_.clear();
    videos_.clear();
    audios_.clear();
}

namespace {
/// The one not used for longest makes way.
template <typename Map>
void make_room(Map& files) {
    while (files.size() >= kOpenFiles)
        files.erase(
            std::ranges::min_element(files, {}, [](const auto& f) { return f.second->used; }));
}
} // namespace

void MediaReader::expect(const std::string& path, double seconds, bool soon) {
    seconds = std::max(0.0, seconds);
    for (const Coming& c : coming_)
        if (c.path == path && std::abs(c.seconds - seconds) < 0.5)
            return;
    for (auto [it, end] = videos_.equal_range(path); it != end; ++it)
        if (const Video& v = *it->second;
            !v.good || v.still || (v.expected && std::abs(v.expected_at - seconds) < 0.5))
            return;
    // Two at a time, or a run of short shots would be all of them being opened at once.
    if (coming_.size() >= 2)
        return;
    auto hurry = std::make_shared<std::atomic<bool>>(soon);
    auto video = std::async(std::launch::async, [path, seconds, hurry, gpu = gpu_] {
        using Clock = std::chrono::steady_clock;
        auto v = Video::open(path, gpu ? gpu->device() : nullptr);
        const double at = seconds + v->each * 0.02;
        if (v->good && !v->still && v->go(path, at))
            for (auto began = Clock::now();
                 v->have_next && at >= v->next_at && v->step(); began = Clock::now())
                if (!*hurry)
                    std::this_thread::sleep_for(Clock::now() - began);
        return v;
    });
    coming_.push_back({path, seconds, std::move(hurry), std::move(video)});
}

void MediaReader::arrive(const std::string& path, double seconds) {
    // What is playing may only be passing where another shot of the same file is to start.
    const auto [first, last] = videos_.equal_range(path);
    const bool playing = std::any_of(first, last, [&](const auto& f) {
        const Video& v = *f.second;
        return v.have && !v.expected && v.read_for + 1 == picture_ &&
               seconds >= v.held_at - v.each && seconds < v.held_at + kNear;
    });
    std::erase_if(coming_, [&](Coming& c) {
        // One that is wanted now is waited for. Starting again would take longer.
        const bool now = !playing && c.path == path && std::abs(c.seconds - seconds) < 0.5;
        if (now)
            *c.hurry = true;
        if (!now && c.video.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return false;
        auto v = c.video.get();
        v->used = v->expected = ++clock_;
        v->expected_at = c.seconds;
        make_room(videos_);
        videos_.emplace(c.path, std::move(v));
        return true;
    });
}

MediaReader::Video* MediaReader::video(const std::string& path, double seconds, int w, int h) {
    if (!coming_.empty())
        arrive(path, seconds);
    auto [it, end] = videos_.equal_range(path);
    if (it != end && seconds >= 0.0) {
        // One with that very frame in hand, or the one that has least far to read on to it, or
        // any. One opened ahead of time is for the shot it was opened for, and is left alone by
        // another shot of the same file going past the same place. But for a frame in hand, not
        // one that this picture has had a shot from already: that is the other shot's place in
        // the file. When there is none, another is opened below.
        auto best = end;
        double least = 1e18;
        for (auto f = it; f != end; ++f) {
            const Video& v = *f->second;
            const double at = seconds + v.each * 0.02;
            const bool kept_for = v.expected && clock_ < v.expected + kReserved;
            const double away = !v.good || v.still    ? -1.0
                                : kept_for            ? (v.shows(at) ? 0.0 : 1e18)
                                : v.shows(at)         ? -1.0
                                : v.kept_at(at, w, h) ? 0.3
                                : picture_ != 0 && v.read_for == picture_ ? 1e18
                                : v.nearby(at)                            ? at - v.held_at
                                                                          : 1e9;
            if (away < least) {
                least = away;
                best = f;
            }
        }
        it = best;
    }
    if (it == end) {
        make_room(videos_);
        for (;;) {
            std::size_t there = 0;
            for (const auto& [name, v] : videos_)
                there += v->held_there();
            if (there < kDecoderBytes)
                break;
            // Never one that this picture or the last had a shot from, whatever they weigh.
            auto oldest = videos_.end();
            for (auto f = videos_.begin(); f != videos_.end(); ++f)
                if (f->second->read_for + 1 < picture_ &&
                    (oldest == videos_.end() || f->second->used < oldest->second->used))
                    oldest = f;
            if (oldest == videos_.end())
                break;
            videos_.erase(oldest);
        }
        it = videos_.emplace(path, Video::open(path, gpu_ ? gpu_->device() : nullptr));
    }
    it->second->used = ++clock_;
    it->second->read_for = picture_;
    it->second->expected = 0;
    return it->second->good ? it->second.get() : nullptr;
}

MediaReader::Audio* MediaReader::audio(const std::string& path) {
    auto it = audios_.find(path);
    if (it == audios_.end()) {
        make_room(audios_);
        auto a = std::make_unique<Audio>();
        a->good = a->in.open(path, AVMEDIA_TYPE_AUDIO);
        it = audios_.emplace(path, std::move(a)).first;
    }
    it->second->used = ++clock_;
    return it->second->good ? it->second.get() : nullptr;
}

double MediaReader::seconds(const std::string& path) {
    if (const Video* v = video(path))
        return v->still ? 0.0 : v->length;
    if (const Audio* a = audio(path); a && a->in.format->duration != AV_NOPTS_VALUE)
        return double(a->in.format->duration) / AV_TIME_BASE;
    return 0.0;
}

ImagePtr MediaReader::frame(const std::string& path, double seconds, int w, int h) {
    Video* v = video(path, std::max(0.0, seconds), w, h);
    if (!v || w <= 0 || h <= 0)
        return nullptr;
    // A frame's time and a timeline's are the same instant written two ways; a hair's
    // difference between them must not be a frame's.
    const double at = v->still ? 0.0 : std::max(0.0, seconds) + v->each * 0.02;
    for (auto it = v->kept.begin(); it != v->kept.end(); ++it)
        if (it->w == w && it->h == h && at >= it->from && at < it->to) {
            v->kept.splice(v->kept.begin(), v->kept, it);
            v->asked = at;
            return v->kept.front().picture;
        }

    const bool backwards = at < v->asked;
    v->asked = at;
    const auto until = [&] {
        return v->have_next ? v->next_at : v->still ? 1e18 : v->held_at + v->each;
    };
    // Behind what is in hand, or far enough ahead that going there beats reading up to it.
    const bool reading_on = v->nearby(at) || (v->still && v->have);
    if (!reading_on && !v->go(path, at, backwards))
        return nullptr;
    v->in.skip_before = backwards ? -1.0 : at - kNear;
    while (v->have_next && at >= v->next_at) {
        if (backwards) {
            // The ones passed on the way are the ones about to be asked for.
            if (ImagePtr passed = v->convert(w, h, gpu_.get()))
                v->remember(v->held_at, until(), std::move(passed), w, h);
        }
        if (!v->step())
            break;
    }
    // Playing on, the next picture will want one more than is in hand.
    if (reading_on && !backwards && v->have_next)
        v->in.read_ahead();
    ImagePtr made = v->convert(w, h, gpu_.get());
    if (made) {
        const bool first = v->held_at > at;
        const bool last = !v->have_next;
        v->remember(first ? 0.0 : v->held_at, last ? 1e18 : until(), made, w, h);
        std::size_t there = 0;
        for (const auto& [name, f] : videos_)
            there += gpu_ ? f->weight : 0;
        while (there > kCardBytes) {
            // From whichever has gone longest without being looked at, and never the last one.
            Video* oldest = nullptr;
            for (const auto& [name, f] : videos_)
                if (f->kept.size() > 1 && (!oldest || f->used < oldest->used))
                    oldest = f.get();
            if (!oldest)
                break;
            const std::size_t less = Video::weigh(*oldest->kept.back().picture);
            oldest->kept.pop_back();
            oldest->weight -= less;
            there -= less;
        }
    }
    return made;
}

ImagePtr MediaReader::glance(const std::string& path, double seconds, int w, int h) {
    Video* v = video(path);
    if (!v || w <= 0 || h <= 0)
        return nullptr;
    if (v->still && v->have)
        return v->convert(w, h, gpu_.get());
    v->in.seek(v->still ? 0.0 : seconds);
    // Whoever plays on from here must find none left out.
    v->in.skip_before = -1.0;
    v->have = v->have_next = v->finished = false;
    return v->step() ? v->convert(w, h, gpu_.get()) : nullptr;
}

bool MediaReader::sound(const std::string& path, double from, double step, std::span<float> out) {
    std::ranges::fill(out, 0.0F);
    Audio* a = audio(path);
    if (!a)
        return false;
    const auto count = std::int64_t(out.size() / 2);
    const double pace = step * kSampleRate;
    double at = from * kSampleRate;
    // At its own speed a sample is a sample, and must come out exactly as it went in.
    const bool plain = std::abs(pace - 1.0) < 1e-9;
    if (plain)
        at = std::round(at);
    std::int64_t block_at = -1;
    const std::vector<float>* block = nullptr;
    const auto sample = [&](std::int64_t i, std::size_t channel) {
        if (i < 0)
            return 0.0F;
        if (const std::int64_t index = i / kSoundBlock; index != block_at) {
            block = a->block(index);
            block_at = index;
        }
        return block ? (*block)[std::size_t(i % kSoundBlock) * 2 + channel] : 0.0F;
    };
    for (std::int64_t n = 0; n < count; ++n) {
        const double x = at + double(n) * pace;
        const auto i = std::int64_t(std::floor(x));
        for (std::size_t c = 0; c < 2; ++c) {
            if (plain) {
                out[std::size_t(n) * 2 + c] = sample(i, c);
                continue;
            }
            // A curve through the four samples round it.
            const auto f = float(x - double(i));
            const float p0 = sample(i - 1, c);
            const float p1 = sample(i, c);
            const float p2 = sample(i + 1, c);
            const float p3 = sample(i + 2, c);
            out[std::size_t(n) * 2 + c] = p1 + 0.5F * f *
                                                   (p2 - p0 +
                                                    f * (2.0F * p0 - 5.0F * p1 + 4.0F * p2 - p3 +
                                                         f * (3.0F * (p1 - p2) + p3 - p0)));
        }
    }
    return true;
}

bool encodes(const std::string& encoder) {
    const AVCodec* codec = avcodec_find_encoder_by_name(encoder.c_str());
    AVCodecContext* c = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!c)
        return false;
    c->width = 640; // Above the smallest picture any of the cards take.
    c->height = 360;
    c->time_base = {1, 30};
    c->framerate = {30, 1};
    c->bit_rate = 2'000'000;
    c->pix_fmt = AV_PIX_FMT_NV12;
    const AVPixelFormat* takes = nullptr;
    int n = 0;
    if (avcodec_get_supported_config(c, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0,
                                     reinterpret_cast<const void**>(&takes), &n) >= 0 &&
        takes && std::find(takes, takes + n, AV_PIX_FMT_NV12) == takes + n)
        c->pix_fmt = AV_PIX_FMT_YUV420P;
    const bool opened = avcodec_open2(c, codec, nullptr) >= 0;
    avcodec_free_context(&c);
    return opened;
}

ProbeInfo probe(const std::string& path) {
    ProbeInfo info;
    if (path.empty())
        return info;
    AVFormatContext* raw = open_file(path);
    if (!raw)
        return info;
    std::unique_ptr<AVFormatContext, FormatDeleter> format(raw);
    if (avformat_find_stream_info(raw, nullptr) < 0)
        return info;

    // Case-insensitive tag lookup matching ffprobe's behaviour across container formats.
    const auto tag = [](const AVDictionary* dict, const char* key) -> std::string {
        if (!dict)
            return {};
        if (const AVDictionaryEntry* e = av_dict_get(dict, key, nullptr, 0); e && e->value)
            return e->value;
        return {};
    };

    if (raw->duration != AV_NOPTS_VALUE && raw->duration > 0)
        info.seconds = double(raw->duration) / AV_TIME_BASE;
    info.timecode = tag(raw->metadata, "timecode");
    info.shot = tag(raw->metadata, "creation_time");

    for (unsigned i = 0; i < raw->nb_streams; ++i) {
        const AVStream* s = raw->streams[i];
        if (!s || !s->codecpar)
            continue;
        if (info.timecode.empty())
            info.timecode = tag(s->metadata, "timecode");
        const AVCodecParameters& par = *s->codecpar;
        if (par.codec_type == AVMEDIA_TYPE_VIDEO && info.codec.empty() &&
            !(s->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            if (const char* name = avcodec_get_name(par.codec_id))
                info.codec = name;
            info.width = par.width;
            info.height = par.height;
            info.frames = s->nb_frames;
            if (s->r_frame_rate.num > 0 && s->r_frame_rate.den > 0)
                info.fps = av_q2d(s->r_frame_rate);
            if (info.seconds <= 0.0 && s->duration != AV_NOPTS_VALUE && s->duration > 0 &&
                s->time_base.den > 0)
                info.seconds = double(s->duration) * av_q2d(s->time_base);
            const std::string_view fmt_name =
                raw->iformat && raw->iformat->name ? raw->iformat->name : "";
            info.still = s->nb_frames == 1 ||
                         (raw->duration == AV_NOPTS_VALUE && s->nb_frames <= 1) ||
                         fmt_name.starts_with("image2") || fmt_name.ends_with("_pipe");
        } else if (par.codec_type == AVMEDIA_TYPE_AUDIO && info.audio_codec.empty()) {
            if (const char* name = avcodec_get_name(par.codec_id))
                info.audio_codec = name;
            info.channels = par.ch_layout.nb_channels;
            info.sample_rate = par.sample_rate;
            if (info.seconds <= 0.0 && s->duration != AV_NOPTS_VALUE && s->duration > 0 &&
                s->time_base.den > 0)
                info.seconds = double(s->duration) * av_q2d(s->time_base);
        }
    }
    return info;
}

std::vector<float> audio_envelope(const std::string& path, int rate, double* seconds_out,
                                  const std::atomic<bool>* stop) {
    std::vector<float> envelope;
    if (path.empty() || rate <= 0)
        return envelope;
    Stream in;
    if (!in.open(path, AVMEDIA_TYPE_AUDIO))
        return envelope;
    if (seconds_out) {
        if (in.format->duration != AV_NOPTS_VALUE && in.format->duration > 0)
            *seconds_out = double(in.format->duration) / AV_TIME_BASE;
        else if (in.stream->duration != AV_NOPTS_VALUE && in.stream->duration > 0 &&
                 in.stream->time_base.den > 0)
            *seconds_out = double(in.stream->duration) * av_q2d(in.stream->time_base);
    }

    // 8 kHz mono matches the bandwidth of the waveform and sync envelope while keeping decode
    // and resampling cheap. Streaming buckets keep memory proportional to duration in seconds.
    constexpr int kWorkRate = 8000;
    const int bucket_size = std::max(1, kWorkRate / rate);
    if (in.format->duration != AV_NOPTS_VALUE && in.format->duration > 0) {
        const auto est = std::size_t(double(in.format->duration) / AV_TIME_BASE * double(rate)) + 4;
        if (est < 10'000'000)
            envelope.reserve(est);
    }

    std::unique_ptr<SwrContext, SwrDeleter> resampler;
    std::vector<float> scratch;
    float bucket_peak = 0.0F;
    int bucket_count = 0;

    const auto ingest = [&](const float* samples, int count) {
        for (int i = 0; i < count; ++i) {
            const float mag = std::min(1.0F, std::abs(samples[i]));
            if (mag > bucket_peak)
                bucket_peak = mag;
            if (++bucket_count == bucket_size) {
                envelope.push_back(bucket_peak);
                bucket_peak = 0.0F;
                bucket_count = 0;
            }
        }
    };

    while (!(stop && stop->load(std::memory_order_relaxed)) && in.next()) {
        const AVFrame& f = *in.frame;
        if (!resampler) {
            AVChannelLayout mono = AV_CHANNEL_LAYOUT_MONO;
            SwrContext* raw = nullptr;
            if (swr_alloc_set_opts2(&raw, &mono, AV_SAMPLE_FMT_FLT, kWorkRate, &f.ch_layout,
                                    AVSampleFormat(f.format), f.sample_rate, 0, nullptr) < 0)
                return {};
            resampler.reset(raw);
            if (swr_init(raw) < 0)
                return {};
        }
        const int room = swr_get_out_samples(resampler.get(), f.nb_samples);
        if (room <= 0)
            continue;
        if (int(scratch.size()) < room)
            scratch.resize(std::size_t(room));
        auto* out_ptr = reinterpret_cast<std::uint8_t*>(scratch.data());
        const int got =
            swr_convert(resampler.get(), &out_ptr, room,
                        const_cast<const std::uint8_t**>(f.extended_data), f.nb_samples);
        if (got > 0)
            ingest(scratch.data(), got);
    }
    if (resampler && !(stop && stop->load(std::memory_order_relaxed))) {
        const int tail = swr_get_out_samples(resampler.get(), 0);
        if (tail > 0) {
            if (int(scratch.size()) < tail)
                scratch.resize(std::size_t(tail));
            auto* out_ptr = reinterpret_cast<std::uint8_t*>(scratch.data());
            const int got = swr_convert(resampler.get(), &out_ptr, tail, nullptr, 0);
            if (got > 0)
                ingest(scratch.data(), got);
        }
    }
    if (stop && stop->load(std::memory_order_relaxed))
        return {};
    if (bucket_count > 0)
        envelope.push_back(bucket_peak);
    return envelope;
}

} // namespace lcut
