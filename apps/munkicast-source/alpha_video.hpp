// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QFile>
#include <QImage>
#include <QTimer>
#include <algorithm>
#include <cstring>
#include <functional>
#include <lcomp/composite.hpp>
#include <optional>
#include <stdexcept>
#include <string_view>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

// WebM alpha lives in block side data. FFmpeg's native VP8/VP9 decoders discard
// it; libvpx returns YUVA. Without libvpx, decode the auxiliary VP8/VP9 stream separately.
class AlphaVideo {
    AVFormatContext* input_ = nullptr;
    AVCodecContext* decoder_ = nullptr;
    AVCodecContext* alpha_decoder_ = nullptr;
    AVFrame* alpha_frame_ = nullptr;
    AVPacket* packet_ = nullptr;
    AVFrame* frame_ = nullptr;
    SwsContext* convert_ = nullptr;
    int converts_ = -1;
    int stream_ = -1;
    bool draining_ = false, paused_ = false;
    QTimer timer_;
    std::function<qint64()> position_;
    double speed_ = 1;
    QImage pending_;
    /// Instead of `pending_`: planes as they were decoded, for a renderer that turns them into
    /// colours on the card.
    std::optional<lcomp::Picture> pending_planes_;
    std::function<void(lcomp::Picture)> publish_planes_;
    qint64 due_ = 0;
    qint64 end_ = 0;
    std::function<void(const QImage&)> publish_;
    std::function<void()> finished_;
    // Short clips (stingers, overlays) are read once into memory so playback never waits on
    // the file's storage -- a network share stalling mid-clip froze every source reading it.
    QByteArray bytes_;
    qint64 offset_ = 0;
    AVIOContext* io_ = nullptr;

    static int read_memory(void* opaque, uint8_t* buffer, int size) {
        auto* self = static_cast<AlphaVideo*>(opaque);
        const auto left = self->bytes_.size() - self->offset_;
        if (left <= 0) return AVERROR_EOF;
        const auto n = static_cast<int>(std::min<qint64>(size, left));
        std::memcpy(buffer, self->bytes_.constData() + self->offset_, static_cast<std::size_t>(n));
        self->offset_ += n;
        return n;
    }
    static int64_t seek_memory(void* opaque, int64_t offset, int whence) {
        auto* self = static_cast<AlphaVideo*>(opaque);
        const qint64 size = self->bytes_.size();
        if ((whence & ~AVSEEK_FORCE) == AVSEEK_SIZE) return size;
        const qint64 base = whence == SEEK_CUR ? self->offset_ : whence == SEEK_END ? size : 0;
        const qint64 target = base + offset;
        if (target < 0 || target > size) return AVERROR(EINVAL);
        self->offset_ = target;
        return target;
    }

    qint64 position() const {
        return static_cast<qint64>(static_cast<double>(position_()) / speed_);
    }

    /// The card's decoder where it has one for the file, and NV12 out of it for all but the files
    /// with a colour to every pixel. What is composited here goes out as NV12 in any case.
    static AVPixelFormat on_card(AVCodecContext* c, const AVPixelFormat* offered) {
        const auto* own = av_pix_fmt_desc_get(c->sw_pix_fmt);
        for (const auto* f = offered; *f != AV_PIX_FMT_NONE; ++f) {
            if (*f != AV_PIX_FMT_VIDEOTOOLBOX) continue;
            if (own && own->log2_chroma_w == 1 && !(own->flags & AV_PIX_FMT_FLAG_ALPHA) &&
                c->colorspace != AVCOL_SPC_BT2020_NCL && c->colorspace != AVCOL_SPC_BT2020_CL) {
                av_buffer_unref(&c->hw_frames_ctx);
                if (AVBufferRef* made = av_hwframe_ctx_alloc(c->hw_device_ctx)) {
                    auto* frames = reinterpret_cast<AVHWFramesContext*>(made->data);
                    frames->format = *f;
                    frames->sw_format = AV_PIX_FMT_NV12;
                    frames->width = c->coded_width;
                    frames->height = c->coded_height;
                    if (av_hwframe_ctx_init(made) >= 0) c->hw_frames_ctx = made;
                    else av_buffer_unref(&made);
                }
            }
            return *f;
        }
        return avcodec_default_get_format(c, offered);
    }

    /// The frame in hand, brought out of the card's memory. As planes when there is somebody to
    /// take them, and otherwise for swscale.
    void bring_back() {
        if (!frame_->hw_frames_ctx) return;
        AVFrame* here = av_frame_alloc();
        // Looked at where it is, which with the processor's own memory costs nothing.
        if (!here || av_hwframe_map(here, frame_, AV_HWFRAME_MAP_READ) < 0 ||
            av_frame_copy_props(here, frame_) < 0) {
            av_frame_free(&here);
            throw std::runtime_error("decoded video could not be read back");
        }
        av_frame_unref(frame_);
        av_frame_move_ref(frame_, here);
        av_frame_free(&here);
    }

    /// One that does not say which matrix it was made with is taken to be what its size says.
    bool hd() const {
        return frame_->colorspace == AVCOL_SPC_BT709 ||
               (frame_->colorspace == AVCOL_SPC_UNSPECIFIED && frame_->height >= 720);
    }

    std::optional<lcomp::Picture> planes() const {
        const int w = frame_->width, h = frame_->height;
        if (!publish_planes_ || frame_->format != AV_PIX_FMT_NV12 || w % 2 || h % 2)
            return std::nullopt;
        const auto row = static_cast<std::size_t>(w);
        auto held = std::make_shared<std::vector<std::uint8_t>>(row * static_cast<std::size_t>(h) * 3 / 2);
        auto* to = held->data();
        for (int plane = 0; plane < 2; ++plane)
            for (int y = 0; y < (plane ? h / 2 : h); ++y, to += row)
                std::memcpy(to, frame_->data[plane] + std::ptrdiff_t(y) * frame_->linesize[plane], row);
        lcomp::Picture out;
        out.width = w;
        out.height = h;
        out.stride = static_cast<std::uint32_t>(w);
        out.status = lcomp::PictureStatus::Complete;
        out.yuv = 3;
        out.yuv_matrix = static_cast<std::uint8_t>((hd() ? 1 : 0) |
                                                   (frame_->color_range == AVCOL_RANGE_JPEG ? 2 : 0));
        out.borrowed = held->data();
        out.owner = std::move(held);
        return out;
    }

    void tick() {
        try {
            if (!pending_.isNull() || pending_planes_) {
                if (position() < due_) {
                    timer_.start(static_cast<int>(std::min<qint64>(due_ - position(), 1000)));
                    return;
                }
                if (pending_planes_) publish_planes_(*std::exchange(pending_planes_, std::nullopt));
                else publish_(std::exchange(pending_, {}));
                if (paused_) return;
            }
            for (int tries = 0; tries < 64; ++tries) {
                const int received = avcodec_receive_frame(decoder_, frame_);
                if (received == 0) {
                    const int w = frame_->width, h = frame_->height;
                    if (w < 1 || h < 1 || w > 8192 || h > 8192 ||
                        static_cast<std::int64_t>(w) * h * 4 > 128 * 1024 * 1024)
                        throw std::runtime_error("alpha video dimensions exceed image budget");
                    bring_back();
                    pending_planes_ = planes();
                    if (!pending_planes_) {
                    // swscale SIMD writes whole pixel blocks; keep row ends inside the allocation.
                    QImage converted((w + 15) & ~15, h, QImage::Format_RGBA8888);
                    if (converted.isNull())
                        throw std::runtime_error("alpha video allocation failed");
                    const auto* before = convert_;
                    convert_ = sws_getCachedContext(
                        convert_, w, h, static_cast<AVPixelFormat>(frame_->format), w, h,
                        AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
                    if (!convert_)
                        throw std::runtime_error("alpha video conversion unavailable");
                    // Left to itself swscale takes every file for standard definition.
                    const bool wide = frame_->colorspace == AVCOL_SPC_BT2020_NCL ||
                                      frame_->colorspace == AVCOL_SPC_BT2020_CL;
                    const bool full = frame_->color_range == AVCOL_RANGE_JPEG;
                    if (const int said = (wide ? 4 : hd() ? 2 : 0) | (full ? 1 : 0);
                        said != converts_ || convert_ != before) {
                        const int* matrix = sws_getCoefficients(wide   ? SWS_CS_BT2020
                                                                : hd() ? SWS_CS_ITU709
                                                                       : SWS_CS_ITU601);
                        sws_setColorspaceDetails(convert_, matrix, full, matrix, 1, 0, 1 << 16, 1 << 16);
                        converts_ = said;
                    }
                    uint8_t* dst[] = {converted.bits()};
                    int stride[] = {static_cast<int>(converted.bytesPerLine())};
                    if (sws_scale(convert_, frame_->data, frame_->linesize, 0, h, dst, stride) != h)
                        throw std::runtime_error("alpha video conversion failed");
                    if (alpha_decoder_ && alpha_frame_->data[0]) {
                        if (alpha_frame_->width != w || alpha_frame_->height != h ||
                            alpha_frame_->format != AV_PIX_FMT_YUV420P ||
                            alpha_frame_->pts != frame_->pts)
                            throw std::runtime_error(
                                "alpha video planes do not match colour frame");
                        for (int y = 0; y < h; ++y) {
                            auto* row = converted.scanLine(y);
                            const auto* alpha =
                                alpha_frame_->data[0] + y * alpha_frame_->linesize[0];
                            for (int x = 0; x < w; ++x)
                                row[x * 4 + 3] = alpha[x];
                        }
                        av_frame_unref(alpha_frame_);
                    }
                    pending_ = converted.width() == w ? converted : converted.copy(0, 0, w, h);
                    if (pending_.isNull())
                        throw std::runtime_error("alpha video allocation failed");
                    }
                    const auto* stream = input_->streams[stream_];
                    const auto start =
                        stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
                    const auto pts = frame_->best_effort_timestamp;
                    due_ = pts == AV_NOPTS_VALUE
                               ? position()
                               : static_cast<qint64>(
                                     static_cast<double>(av_rescale_q(
                                         pts - start, stream->time_base, AVRational{1, 1000})) /
                                     speed_);
                    const auto duration =
                        av_rescale_q(frame_->duration, stream->time_base, AVRational{1, 1000});
                    end_ = due_ + static_cast<qint64>(static_cast<double>(duration) / speed_);
                    av_frame_unref(frame_);
                    timer_.start(0);
                    return;
                }
                if (received == AVERROR_EOF) {
                    if (position() < end_)
                        timer_.start(static_cast<int>(std::min<qint64>(end_ - position(), 1000)));
                    else
                        finished_();
                    return;
                }
                if (received != AVERROR(EAGAIN))
                    throw std::runtime_error("alpha video decode failed");
                if (draining_)
                    throw std::runtime_error("alpha video decoder stalled");
                const int read = av_read_frame(input_, packet_);
                if (read == AVERROR_EOF) {
                    draining_ = true;
                    if (avcodec_send_packet(decoder_, nullptr) < 0)
                        throw std::runtime_error("alpha video flush failed");
                } else if (read < 0) {
                    throw std::runtime_error("alpha video read failed");
                } else {
                    if (alpha_decoder_ && packet_->stream_index == stream_) {
                        std::size_t size = 0;
                        const auto* data = av_packet_get_side_data(
                            packet_, AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL, &size);
                        // Matroska BlockAddID is an eight-byte big-endian integer; 1 is alpha.
                        constexpr uint8_t alpha_id[] = {0, 0, 0, 0, 0, 0, 0, 1};
                        if (data && size > 8 && std::memcmp(data, alpha_id, 8) == 0) {
                            AVPacket auxiliary{};
                            auxiliary.data = const_cast<uint8_t*>(data + 8);
                            auxiliary.size = static_cast<int>(size - 8);
                            auxiliary.pts = packet_->pts;
                            auxiliary.dts = packet_->dts;
                            if (avcodec_send_packet(alpha_decoder_, &auxiliary) < 0 ||
                                avcodec_receive_frame(alpha_decoder_, alpha_frame_) < 0)
                                throw std::runtime_error("alpha video auxiliary decode failed");
                        }
                    }
                    const int sent = packet_->stream_index == stream_
                                         ? avcodec_send_packet(decoder_, packet_)
                                         : 0;
                    av_packet_unref(packet_);
                    if (sent < 0)
                        throw std::runtime_error("alpha video packet rejected");
                }
            }
            timer_.start(0);
        } catch (const std::exception& error) {
            qWarning("media source: %s", error.what());
            publish_({});
        }
    }

  public:
    // The custom I/O callbacks hold `this`.
    AlphaVideo(const AlphaVideo&) = delete;
    AlphaVideo& operator=(const AlphaVideo&) = delete;
    AlphaVideo() {
        timer_.setSingleShot(true);
        timer_.setTimerType(Qt::PreciseTimer);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { tick(); });
    }

    ~AlphaVideo() {
        timer_.stop();
        sws_freeContext(convert_);
        av_frame_free(&frame_);
        av_packet_free(&packet_);
        avcodec_free_context(&decoder_);
        avcodec_free_context(&alpha_decoder_);
        av_frame_free(&alpha_frame_);
        avformat_close_input(&input_);
        if (io_) av_freep(&io_->buffer);
        avio_context_free(&io_);
    }

    bool open(const QString& path, bool alpha_only = true, bool card = false) {
        // ponytail: whole-file read up to 64 MB; longer clips still stream from disk.
        if (QFile file(path); file.size() > 0 && file.size() <= 64 * 1024 * 1024 &&
                              file.open(QIODevice::ReadOnly)) {
            bytes_ = file.readAll();
            constexpr int chunk = 64 * 1024;
            auto* buffer = static_cast<unsigned char*>(av_malloc(chunk));
            if (bytes_.size() == file.size() && buffer &&
                (io_ = avio_alloc_context(buffer, chunk, 0, this, read_memory, nullptr, seek_memory))) {
                input_ = avformat_alloc_context();
                if (!input_) return false;
                input_->pb = io_;
                input_->flags |= AVFMT_FLAG_CUSTOM_IO;
            } else {
                av_free(buffer);
                bytes_.clear();
            }
        }
        if (avformat_open_input(&input_, io_ ? nullptr : path.toUtf8().constData(), nullptr, nullptr) < 0)
            return false;
        if (avformat_find_stream_info(input_, nullptr) < 0)
            return false;
        stream_ = av_find_best_stream(input_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (stream_ < 0)
            return false;
        const auto* stream = input_->streams[stream_];
        const auto* alpha = av_dict_get(stream->metadata, "alpha_mode", nullptr, 0);
        const bool has_alpha = alpha && std::string_view(alpha->value) == "1";
        if (alpha_only && !has_alpha) return false;
        const auto codec = stream->codecpar->codec_id;
        const auto* implementation =
            has_alpha
                ? avcodec_find_decoder_by_name(codec == AV_CODEC_ID_VP9 ? "libvpx-vp9" : "libvpx")
                : avcodec_find_decoder(codec);
        const bool separate_alpha = has_alpha && !implementation;
        if (separate_alpha && (codec == AV_CODEC_ID_VP8 || codec == AV_CODEC_ID_VP9))
            implementation = avcodec_find_decoder(codec);
        if (!implementation)
            throw std::runtime_error("Media decoder unavailable");
        decoder_ = avcodec_alloc_context3(implementation);
        if (!decoder_ || avcodec_parameters_to_context(decoder_, stream->codecpar) < 0)
            throw std::runtime_error("alpha video decoder allocation failed");
        decoder_->thread_count = separate_alpha ? 1 : 2;
        decoder_->max_pixels = 128 * 1024 * 1024 / 4;
        if (card && !has_alpha &&
            av_hwdevice_ctx_create(&decoder_->hw_device_ctx, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, nullptr,
                                   nullptr, 0) >= 0)
            decoder_->get_format = on_card;
        if (avcodec_open2(decoder_, implementation, nullptr) < 0)
            throw std::runtime_error("alpha video decoder could not open");
        if (separate_alpha) {
            alpha_decoder_ = avcodec_alloc_context3(implementation);
            alpha_frame_ = av_frame_alloc();
            if (!alpha_decoder_ || !alpha_frame_)
                throw std::runtime_error("alpha video auxiliary allocation failed");
            alpha_decoder_->thread_count = 1;
            alpha_decoder_->max_pixels = decoder_->max_pixels;
            if (avcodec_open2(alpha_decoder_, implementation, nullptr) < 0)
                throw std::runtime_error("alpha video auxiliary decoder could not open");
        }
        packet_ = av_packet_alloc();
        frame_ = av_frame_alloc();
        if (!packet_ || !frame_)
            throw std::runtime_error("alpha video frame allocation failed");
        return true;
    }

    void pause() { paused_ = true; timer_.stop(); }
    void resume() { paused_ = false; timer_.start(0); }
    void rewind() {
        paused_ = false;
        timer_.stop();
        const auto* stream = input_->streams[stream_];
        const auto start = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
        if (av_seek_frame(input_, stream_, start, AVSEEK_FLAG_BACKWARD) < 0)
            throw std::runtime_error("alpha video seek failed");
        avcodec_flush_buffers(decoder_);
        if (alpha_decoder_) {
            avcodec_flush_buffers(alpha_decoder_);
            av_frame_unref(alpha_frame_);
        }
        pending_ = {};
        pending_planes_.reset();
        draining_ = false;
        due_ = end_ = 0;
        timer_.start(0);
    }

    bool has_audio() const {
        return av_find_best_stream(input_, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) >= 0;
    }

    void start(double speed, std::function<qint64()> position,
               std::function<void(const QImage&)> publish, std::function<void()> finished,
               std::function<void(lcomp::Picture)> publish_planes = {}) {
        publish_planes_ = std::move(publish_planes);
        speed_ = speed;
        publish_ = std::move(publish);
        finished_ = std::move(finished);
        position_ = std::move(position);
        timer_.start(0);
    }
};
