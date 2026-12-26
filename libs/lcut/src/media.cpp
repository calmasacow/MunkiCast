// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lcut/media.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <list>
#include <thread>

namespace lcut {
namespace {

/// Files kept open. A timeline cuts between a handful of sources over and over; opening one
/// again at every cut is a visible hitch.
constexpr std::size_t kOpenFiles = 12;
/// Frames kept from going backwards or stepping to and fro, by how much they weigh.
constexpr std::size_t kFrameBytes = 192ULL * 1024 * 1024;
constexpr int kSoundBlock = kSampleRate;
constexpr std::size_t kSoundBlocks = 90;

struct FormatDeleter {
    void operator()(AVFormatContext* p) const { avformat_close_input(&p); }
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

    bool open(const std::string& path, AVMediaType type) {
        AVFormatContext* raw = nullptr;
        if (avformat_open_input(&raw, path.c_str(), nullptr, nullptr) < 0)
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
        codec->thread_count =
            int(std::clamp(std::thread::hardware_concurrency() / 2, 1U, 8U));
        if (avcodec_open2(codec.get(), decoder, nullptr) < 0)
            return false;
        origin = raw->start_time != AV_NOPTS_VALUE ? double(raw->start_time) / AV_TIME_BASE : 0.0;
        return true;
    }

    void seek(double seconds) {
        const auto to = std::int64_t((std::max(0.0, seconds) + origin) * AV_TIME_BASE);
        // To the keyframe at or before it. Some containers cannot say; then from the start.
        if (avformat_seek_file(format.get(), -1, INT64_MIN, to, to, 0) < 0)
            av_seek_frame(format.get(), -1, 0, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(codec.get());
        draining = false;
    }

    /// The next frame, into `frame`. False at the end of the file.
    bool next() {
        for (;;) {
            const int got = avcodec_receive_frame(codec.get(), frame.get());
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
                if (ours)
                    avcodec_send_packet(codec.get(), packet.get());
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
    double length = 0.0;
    /// How long one frame lasts, for when the next one does not say.
    double each = 1.0 / 30.0;
    /// Quarter turns clockwise to put a phone's picture the right way up.
    int turns = 0;
    double pixel_shape = 1.0;

    /// The frame last decoded and the one after it, which is what says how long it lasts.
    std::unique_ptr<AVFrame, FrameDeleter> held{av_frame_alloc()};
    double held_at = -1.0;
    double next_at = -1.0;
    bool have = false;
    bool have_next = false;
    bool finished = false;

    std::unique_ptr<SwsContext, SwsDeleter> scaler;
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

    void remember(double from, double to, ImagePtr picture, int w, int h) {
        weight += picture->px.size();
        kept.push_front({from, to, w, h, std::move(picture)});
        while (weight > kFrameBytes && kept.size() > 2) {
            weight -= kept.back().picture->px.size();
            kept.pop_back();
        }
    }

    ImagePtr convert(int box_w, int box_h) {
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
        const int sw = turns % 2 ? h : w;
        const int sh = turns % 2 ? w : h;

        const auto* desc = av_pix_fmt_desc_get(AVPixelFormat(f.format));
        const bool alpha = desc && (desc->flags & AV_PIX_FMT_FLAG_ALPHA);
        // The old names that carried the range in them; the scaler wants the plain one.
        const auto plain = [](int format) {
            switch (format) {
            case AV_PIX_FMT_YUVJ420P: return AV_PIX_FMT_YUV420P;
            case AV_PIX_FMT_YUVJ422P: return AV_PIX_FMT_YUV422P;
            case AV_PIX_FMT_YUVJ444P: return AV_PIX_FMT_YUV444P;
            default:                  return AVPixelFormat(format);
            }
        };
        scaler.reset(sws_getCachedContext(scaler.release(), f.width, f.height, plain(f.format),
                                          sw, sh, AV_PIX_FMT_RGBA,
                                          SWS_BILINEAR | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT,
                                          nullptr, nullptr, nullptr));
        if (!scaler)
            return nullptr;
        // A file that does not say which matrix it was made with is taken to be what its size
        // says it is.
        const int matrix = f.colorspace == AVCOL_SPC_BT2020_NCL ||
                                   f.colorspace == AVCOL_SPC_BT2020_CL
                               ? SWS_CS_BT2020
                           : f.colorspace == AVCOL_SPC_BT709       ? SWS_CS_ITU709
                           : f.colorspace == AVCOL_SPC_UNSPECIFIED ? (f.height >= 720
                                                                          ? SWS_CS_ITU709
                                                                          : SWS_CS_ITU601)
                                                                   : SWS_CS_ITU601;
        const int* coefficients = sws_getCoefficients(matrix);
        const bool full = f.color_range == AVCOL_RANGE_JPEG || plain(f.format) != f.format;
        sws_setColorspaceDetails(scaler.get(), coefficients, full, coefficients, 1, 0, 1 << 16,
                                 1 << 16);

        auto out = std::make_shared<Image>(sw, sh);
        std::uint8_t* planes[4] = {out->px.data()};
        const int strides[4] = {int(out->stride())};
        if (sws_scale(scaler.get(), f.data, f.linesize, 0, f.height, planes, strides) <= 0)
            return nullptr;
        if (alpha) {
            for (std::size_t i = 0; i < out->px.size(); i += 4)
                for (std::size_t c = 0; c < 3; ++c)
                    out->px[i + c] = std::uint8_t((out->px[i + c] * out->px[i + 3] + 127) / 255);
        } else {
            for (std::size_t i = 3; i < out->px.size(); i += 4)
                out->px[i] = 255;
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
        const int got = swr_convert(resampler.get(), &to, room,
                                    const_cast<const std::uint8_t**>(f.extended_data),
                                    f.nb_samples);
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
        for (std::int64_t i = std::max(from, spare_at);
             i < std::min(from + kSoundBlock, reached); ++i)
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

MediaReader::MediaReader() = default;
MediaReader::~MediaReader() = default;

void MediaReader::close() {
    videos_.clear();
    audios_.clear();
}

namespace {
/// The one not used for longest makes way.
template <typename Map> void make_room(Map& files) {
    if (files.size() < kOpenFiles)
        return;
    files.erase(std::ranges::min_element(files, {}, [](const auto& f) { return f.second->used; }));
}
} // namespace

MediaReader::Video* MediaReader::video(const std::string& path) {
    auto it = videos_.find(path);
    if (it == videos_.end()) {
        make_room(videos_);
        auto v = std::make_unique<Video>();
        v->good = v->in.open(path, AVMEDIA_TYPE_VIDEO);
        if (v->good) {
            const AVStream& s = *v->in.stream;
            const AVRational rate =
                av_guess_frame_rate(v->in.format.get(), v->in.stream, nullptr);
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
            if (const AVPacketSideData* side =
                    av_packet_side_data_get(par.coded_side_data, par.nb_coded_side_data,
                                            AV_PKT_DATA_DISPLAYMATRIX)) {
                const double angle =
                    av_display_rotation_get(reinterpret_cast<const std::int32_t*>(side->data));
                if (std::isfinite(angle))
                    v->turns = ((int(std::lround(-angle / 90.0)) % 4) + 4) % 4;
            }
        }
        it = videos_.emplace(path, std::move(v)).first;
    }
    it->second->used = ++clock_;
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
    Video* v = video(path);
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
    const bool reading_on = v->have && at >= v->held_at && at < v->held_at + 3.0;
    if (!reading_on && !(v->still && v->have)) {
        v->in.seek(at);
        v->have = v->have_next = v->finished = false;
        if (!v->step())
            return nullptr;
        if (v->held_at > at + v->each) {
            // It landed late, which some files do. Start again from the beginning.
            v->in.seek(0.0);
            v->have = v->have_next = v->finished = false;
            if (!v->step())
                return nullptr;
        }
    }
    while (v->have_next && at >= v->next_at) {
        if (backwards) {
            // The ones passed on the way are the ones about to be asked for.
            if (ImagePtr passed = v->convert(w, h))
                v->remember(v->held_at, until(), std::move(passed), w, h);
        }
        if (!v->step())
            break;
    }
    ImagePtr made = v->convert(w, h);
    if (made) {
        const bool first = v->held_at > at;
        const bool last = !v->have_next;
        v->remember(first ? 0.0 : v->held_at, last ? 1e18 : until(), made, w, h);
    }
    return made;
}

ImagePtr MediaReader::glance(const std::string& path, double seconds, int w, int h) {
    Video* v = video(path);
    if (!v || w <= 0 || h <= 0)
        return nullptr;
    v->in.seek(v->still ? 0.0 : seconds);
    v->have = v->have_next = v->finished = false;
    return v->step() ? v->convert(w, h) : nullptr;
}

bool MediaReader::sound(const std::string& path, double from, double step,
                        std::span<float> out) {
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
            out[std::size_t(n) * 2 + c] =
                p1 + 0.5F * f *
                         (p2 - p0 +
                          f * (2.0F * p0 - 5.0F * p1 + 4.0F * p2 - p3 +
                               f * (3.0F * (p1 - p2) + p3 - p0)));
        }
    }
    return true;
}

} // namespace lcut
