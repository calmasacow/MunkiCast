// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Encode and mux for the Phase-0 gate.
//
// Two things here are deliberate and load-bearing, and both come from earlier ADRs:
//
//  1. Colour conversion is configured, never inferred (ADR-0014). The capture side proved a device
//     will declare a range it does not deliver, so the matrix and range used to turn RGB into YUV
//     are stated explicitly and written into the bitstream, rather than left to libswscale's
//     defaults - which vary with resolution and would silently change the picture.
//
//  2. Audio carries the clock. Its presentation timestamps come from its own sample counter, which
//     is exact by construction, and video is placed against that same origin. Wall-clock arrival
//     time is used for neither.

#include "lencode/encoder.hpp"

#include "lencode/hardware.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <format>
#include <future>
#include <lcore/log.hpp>
#include <limits>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <utility>
#ifdef _WIN32
#include "mf_d3d11.hpp"
#include <filesystem>
#include <io.h>
#include <share.h>
#else
#include <unistd.h>
#endif

// FFmpeg's dynamic CUDA loader: the driver is opened at runtime, so no CUDA toolkit is needed to
// build and machines without NVIDIA still start. Included before hwcontext_cuda.h, whose cuda.h
// include it satisfies. A system FFmpeg without nv-codec-headers builds without GPU input.
#if MUNKICAST_HAVE_FFNVCODEC
#include <ffnvcodec/dynlink_loader.h>
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/hwcontext.h>
#ifdef __APPLE__
#include <libavutil/hwcontext_videotoolbox.h>
#endif
#if MUNKICAST_HAVE_FFNVCODEC
#include <libavutil/hwcontext_cuda.h>
#endif
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}
#ifdef __APPLE__
#undef nil
#endif

namespace munkicast::encode {

const char* tier_name(VideoTier t) {
    switch (t) {
    case VideoTier::MediaFoundation:
        return "h264_mf";
    case VideoTier::Vulkan:
        return "h264_vulkan";
    case VideoTier::Nvenc:
        return "h264_nvenc";
    case VideoTier::X264:
        return "libx264";
    case VideoTier::Vaapi:
        return "h264_vaapi";
    case VideoTier::VideoToolbox:
        return "h264_videotoolbox";
    default:
        return "none";
    }
}

struct ReplayPacket {
    std::shared_ptr<AVPacket> packet;
    AVRational time_base;
    std::int64_t time_ns = 0;
    bool video = false;
};

struct PacketDeleter {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};
using OutputPacket = std::unique_ptr<AVPacket, PacketDeleter>;

struct Encoder {
    RuntimeConfig cfg;
    EncoderStats stats;

    AVFormatContext* fmt = nullptr;
    int file_fd = -1;
    bool network = false;
    std::chrono::steady_clock::time_point deadline;

    AVCodecContext* vctx = nullptr;
#ifdef _WIN32
    std::unique_ptr<MfD3d11Encoder> native;
#endif
    AVStream* vst = nullptr;
    AVFrame* vframe = nullptr;
    SwsContext* sws = nullptr;

    // Device input (NVENC reading Vulkan memory through CUDA). All null on the CPU path.
    AVBufferRef* cuda_device = nullptr;
    AVBufferRef* cuda_frames = nullptr;
#if MUNKICAST_HAVE_FFNVCODEC
    CudaFunctions* cu = nullptr;
    struct Imported {
        std::uint64_t id = 0;
        CUexternalMemory memory = nullptr;
        CUdeviceptr pointer = 0;
    };
    std::vector<Imported> imported;
#endif

    AVCodecContext* actx = nullptr;
    AVStream* ast = nullptr;
    AVFrame* aframe = nullptr;
    AVFrame* ascratch = nullptr;
    SwrContext* swr = nullptr;
    AVAudioFifo* fifo = nullptr;
    std::int64_t audio_samples = 0; ///< the master clock, in samples

    AVPacket* pkt = nullptr;
    bool video_header_sent = false;

    /// The shared time origin, set by whichever stream submits first. Without one, the two streams
    /// start at different zeroes and the file plays with a fixed offset that looks like drift.
    std::int64_t t0_ns = AV_NOPTS_VALUE;
    std::atomic<bool> header_written = false;
    /// The file is open, and its container's header waits for the encoder's own: some hardware
    /// encoders publish that with their first frame, and Matroska cannot add it later.
    std::atomic<bool> header_due = false;
    std::vector<EncoderPtr> outputs;
    mutable std::mutex output_mutex;
    std::string output_error;
    std::condition_variable output_ready;
    std::deque<OutputPacket> output_packets;
    std::size_t output_bytes = 0;
    bool output_finishing = false;
    std::jthread output_writer;
    std::int64_t output_origin_ns = 0;
    bool rebase_output = false;
    bool force_keyframe = false;
    std::deque<ReplayPacket> replay;
    std::uint32_t replay_seconds = 0;
    std::uint64_t replay_limit = 0;
    std::shared_ptr<std::atomic<std::uint64_t>> replay_bytes =
        std::make_shared<std::atomic<std::uint64_t>>(0);
    std::future<ReplayResult> replay_save;
    std::int64_t replay_latest_ns = 0;
};

namespace {

bool network_path(const std::string& path) {
    return path.starts_with("rtmp://") || path.starts_with("rtmps://");
}

// FFmpeg protocol diagnostics may contain the full publish URL, including the key.
thread_local bool private_network_log = false;

struct NetworkOperation {
    bool previous = private_network_log;

    explicit NetworkOperation(Encoder& enc) {
        static std::once_flag logging;
        std::call_once(logging, [] {
            av_log_set_callback([](void* ctx, int level, const char* fmt, va_list args) {
                if (!private_network_log)
                    av_log_default_callback(ctx, level, fmt, args);
            });
        });
        private_network_log = previous || enc.network;
        enc.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    }

    ~NetworkOperation() { private_network_log = previous; }
};

int network_interrupt(void* opaque) {
    return std::chrono::steady_clock::now() >= static_cast<Encoder*>(opaque)->deadline;
}

int file_write(void* opaque, const std::uint8_t* data, int size) {
    const int fd = static_cast<Encoder*>(opaque)->file_fd;
    int written = 0;
    while (written < size) {
#ifdef _WIN32
        const auto count = ::_write(fd, data + written, static_cast<unsigned>(size - written));
#else
        const auto count = ::write(fd, data + written, static_cast<std::size_t>(size - written));
#endif
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return AVERROR(count == 0 ? EIO : errno);
        written += static_cast<int>(count);
    }
    return written;
}

std::int64_t file_seek(void* opaque, std::int64_t offset, int whence) {
    const int fd = static_cast<Encoder*>(opaque)->file_fd;
    if (whence == AVSEEK_SIZE) {
#ifdef _WIN32
        struct _stati64 info{};
        return ::_fstati64(fd, &info) == 0 ? info.st_size : AVERROR(errno);
#else
        struct stat info{};
        return ::fstat(fd, &info) == 0 ? info.st_size : AVERROR(errno);
#endif
    }
#ifdef _WIN32
    const auto result = ::_lseeki64(fd, offset, whence & ~AVSEEK_FORCE);
#else
    const auto result = ::lseek(fd, offset, whence & ~AVSEEK_FORCE);
#endif
    return result < 0 ? AVERROR(errno) : result;
}

std::string av_err(int e) {
    char b[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(e, b, sizeof b);
    return b;
}

bool write_header(Encoder& output, AVDictionary* opts, std::string& error) {
    // Fragmented containers remain playable after an interrupted recording.
    if (!output.network)
        av_dict_set(&opts, "movflags", "frag_keyframe+delay_moov+default_base_moof", 0);
    const int result = avformat_write_header(output.fmt, &opts);
    av_dict_free(&opts);
    output.header_written = result >= 0;
    output.header_due = false;
    if (result < 0)
        error = std::format("avformat_write_header: {}", av_err(result));
    return result >= 0;
}

// Only the writer touches a running muxer. Closing is allowed to wait for storage;
// rendering and the other destinations must never wait for a file/socket write.
bool close_muxer(Encoder& output, std::string& error) {
    NetworkOperation operation(output);
    if (output.header_due && !write_header(output, nullptr, error)) {
        error = "The recording stopped before its first picture.";
        return false;
    }
    if (!output.header_written)
        return true;
    int result = av_write_trailer(output.fmt);
    if (output.fmt->pb) {
        avio_flush(output.fmt->pb);
        if (result >= 0 && output.fmt->pb->error < 0)
            result = output.fmt->pb->error;
    }
#ifdef _WIN32
    if (result >= 0 && output.file_fd >= 0 && ::_commit(output.file_fd) < 0)
#else
    if (result >= 0 && output.file_fd >= 0 && ::fsync(output.file_fd) < 0)
#endif
        result = AVERROR(errno);
    if (output.network) {
        const int closed = avio_closep(&output.fmt->pb);
        if (result >= 0)
            result = closed;
    } else if (output.fmt->pb) {
        av_freep(&output.fmt->pb->buffer);
        avio_context_free(&output.fmt->pb);
    }
    if (output.file_fd >= 0) {
#ifdef _WIN32
        if (::_close(output.file_fd) < 0 && result >= 0)
#else
        if (::close(output.file_fd) < 0 && result >= 0)
#endif
            result = AVERROR(errno);
        output.file_fd = -1;
    }
    output.header_written = false;
    if (result < 0) {
        error = std::format("Output did not close cleanly: {}", av_err(result));
        return false;
    }
    return true;
}

void write_output(Encoder& output) {
    std::vector<OutputPacket> early; // Sound from before the first picture.
    const auto write = [&](AVPacket* packet) {
        av_packet_rescale_ts(packet, packet->time_base,
                             output.fmt->streams[packet->stream_index]->time_base);
        const int result = av_interleaved_write_frame(output.fmt, packet);
        return result >= 0 && output.fmt->pb && output.fmt->pb->error < 0 ? output.fmt->pb->error
                                                                          : result;
    };
    for (;;) {
        OutputPacket packet;
        {
            std::unique_lock lock(output.output_mutex);
            output.output_ready.wait(lock, [&] {
                return output.output_finishing || !output.output_error.empty() ||
                       !output.output_packets.empty();
            });
            if (!output.output_error.empty() || output.output_packets.empty()) {
                output.output_packets.clear();
                output.output_bytes = 0;
                break;
            }
            packet = std::move(output.output_packets.front());
            output.output_packets.pop_front();
        }
        // av_interleaved_write_frame consumes the packet reference, including its size.
        const auto bytes = static_cast<std::size_t>(packet->size);
        // The writer owns its muxer's parameters. MOV needs the delayed header before its
        // first fragment; FLV consumes the packet side data itself and emits a sequence tag.
        int result = 0;
        std::size_t header_size = 0;
        const auto* header =
            av_packet_get_side_data(packet.get(), AV_PKT_DATA_NEW_EXTRADATA, &header_size);
        if (!output.network && packet->stream_index == output.vst->index && header &&
            !output.vst->codecpar->extradata_size) {
            auto* copy =
                static_cast<std::uint8_t*>(av_mallocz(header_size + AV_INPUT_BUFFER_PADDING_SIZE));
            if (copy) {
                std::memcpy(copy, header, header_size);
                output.vst->codecpar->extradata = copy;
                output.vst->codecpar->extradata_size = static_cast<int>(header_size);
            } else
                result = AVERROR(ENOMEM);
        }
        NetworkOperation operation(output);
        std::string failure;
        if (output.header_due && packet->stream_index != output.vst->index)
            early.push_back(std::move(packet));
        else if (result >= 0 && (!output.header_due || write_header(output, nullptr, failure))) {
            for (auto& waiting : early)
                if (result >= 0)
                    result = write(waiting.get());
            early.clear();
            if (result >= 0)
                result = write(packet.get());
        }
        if (result < 0)
            failure = std::format("Output write failed: {}", av_err(result));
        std::lock_guard lock(output.output_mutex);
        output.output_bytes -= bytes;
        if (output.output_error.empty())
            output.output_error = std::move(failure);
    }
    std::string error;
    close_muxer(output, error);
    std::lock_guard lock(output.output_mutex);
    if (output.output_error.empty())
        output.output_error = std::move(error);
}

void enqueue_output(Encoder& output, AVPacket* packet) {
    OutputPacket owned(packet);
    std::lock_guard lock(output.output_mutex);
    if (!output.output_error.empty() || output.output_finishing)
        return;
    // ponytail: 1,024 compressed packets / 64 MiB per destination, including the
    // in-flight bytes. A sustained slow sink stops explicitly; never silently drop
    // recording packets or grow memory without bound. Tune only with soak evidence.
    if (!packet || output.output_packets.size() >= 1024 ||
        static_cast<std::size_t>(packet->size) > 64 * 1048576 - output.output_bytes) {
        output.output_error = packet ? "Output stopped: write queue filled; destination too slow."
                                     : "Cannot allocate output packet.";
    } else {
        try {
            output.output_packets.push_back(std::move(owned));
            output.output_bytes += static_cast<std::size_t>(packet->size);
            if (!output.output_writer.joinable())
                output.output_writer = std::jthread([&output] { write_output(output); });
        } catch (const std::exception&) {
            output.output_error = "Cannot queue output or start its writer.";
        }
    }
    output.output_ready.notify_one();
}

bool open_muxer(Encoder* enc, std::string& error) {
    const auto& cfg = enc->cfg;
    int r = 0;
    AVDictionary* opts = nullptr;
    if (enc->network) {
        enc->fmt->flags |= AVFMT_FLAG_FLUSH_PACKETS;
        enc->fmt->max_interleave_delta = 1'000'000;
        enc->fmt->interrupt_callback = {network_interrupt, enc};
        av_dict_set(&opts, "rw_timeout", "5000000", 0);
        av_dict_set(&opts, "rtmp_live", "live", 0);
        av_dict_set(&opts, "tls_verify", "1", 0);
        if ((r = avio_open2(&enc->fmt->pb, cfg.path.c_str(), AVIO_FLAG_WRITE,
                            &enc->fmt->interrupt_callback, &opts)) < 0) {
            av_dict_free(&opts);
            error = std::format("Could not connect to RTMP server: {}", av_err(r));
            return false;
        }
        av_dict_free(&opts);
        av_dict_set(&opts, "flvflags", "no_duration_filesize", 0);
    } else {
        // Create exclusively: neither an existing take nor a symlink may be overwritten.
#ifdef _WIN32
        const auto path = std::filesystem::path(
            std::u8string(reinterpret_cast<const char8_t*>(cfg.path.data()), cfg.path.size()));
        const auto opened = ::_wsopen_s(&enc->file_fd, path.c_str(),
                                        _O_WRONLY | _O_CREAT | _O_EXCL | _O_NOINHERIT | _O_BINARY,
                                        _SH_DENYWR, _S_IREAD | _S_IWRITE);
        if (opened)
            enc->file_fd = -1;
#else
        enc->file_fd = ::open(cfg.path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
#endif
        if (enc->file_fd < 0) {
            error = std::format("Cannot create recording '{}': {}", cfg.path, std::strerror(errno));
            return false;
        }
        constexpr int buffer_size = 32768;
        auto* buffer = static_cast<std::uint8_t*>(av_malloc(buffer_size));
        if (!buffer) {
            error = "cannot allocate the recording write buffer";
            return false;
        }
        enc->fmt->pb =
            avio_alloc_context(buffer, buffer_size, 1, enc, nullptr, file_write, file_seek);
        if (!enc->fmt->pb) {
            av_free(buffer);
            error = "cannot allocate the recording file writer";
            return false;
        }
        enc->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    }
    enc->fmt->flags |= AVFMT_FLAG_FLUSH_PACKETS;
    enc->header_due = !enc->network && !enc->vst->codecpar->extradata_size;
    return enc->header_due || write_header(*enc, opts, error);
}

// Keep the keyframe preceding the time cutoff. Memory pressure drops whole GOPs; a GOP
// larger than the cap is discarded until another keyframe arrives. Audio cannot lead its video.
void buffer_packet(Encoder& enc, AVCodecContext* ctx) {
    if (!enc.replay_seconds)
        return;
    const bool video = ctx == enc.vctx;
    const bool key = video && (enc.pkt->flags & AV_PKT_FLAG_KEY);
    const auto time = av_rescale_q(enc.pkt->dts, ctx->time_base, AVRational{1, 1000000000});
    if (video)
        enc.replay_latest_ns = time;
    const auto drop_gop = [&] {
        if (enc.replay.empty())
            return;
        enc.replay.pop_front();
        while (!enc.replay.empty() &&
               !(enc.replay.front().video && (enc.replay.front().packet->flags & AV_PKT_FLAG_KEY)))
            enc.replay.pop_front();
    };
    for (;;) {
        const auto next = std::find_if(
            enc.replay.begin() + (enc.replay.empty() ? 0 : 1), enc.replay.end(),
            [](const auto& p) { return p.video && (p.packet->flags & AV_PKT_FLAG_KEY); });
        if (next == enc.replay.end() ||
            next->time_ns >
                enc.replay_latest_ns - static_cast<std::int64_t>(enc.replay_seconds) * 1000000000LL)
            break;
        drop_gop();
    }
    std::uint64_t charge = (enc.pkt->buf ? static_cast<std::uint64_t>(enc.pkt->buf->size)
                                         : static_cast<std::uint64_t>(enc.pkt->size)) +
                           sizeof(AVPacket) + sizeof(ReplayPacket) + 128;
    for (int i = 0; i < enc.pkt->side_data_elems; ++i)
        charge += enc.pkt->side_data[i].size;
    while (!enc.replay.empty() && enc.replay_bytes->load() + charge > enc.replay_limit)
        drop_gop();
    if ((enc.replay.empty() && !key) || charge > enc.replay_limit ||
        enc.replay_bytes->load() > enc.replay_limit - charge)
        return;
    auto* copy = av_packet_clone(enc.pkt);
    if (!copy)
        return;
    enc.replay_bytes->fetch_add(charge);
    enc.replay.push_back(
        {std::shared_ptr<AVPacket>(copy,
                                   [bytes = enc.replay_bytes, charge](AVPacket* p) {
                                       av_packet_free(&p);
                                       bytes->fetch_sub(charge);
                                   }),
         ctx->time_base, time, video});
}

bool publish_packet(Encoder& enc, AVCodecContext* ctx, std::uint64_t& bytes, std::string& error) {
    // Media Foundation can supply H.264 headers during its first stream-format change.
    // Publish them before the first packet reaches a writer or a replay snapshot.
    if (ctx == enc.vctx && !enc.video_header_sent && ctx->extradata_size > 0) {
        auto* header =
            av_packet_new_side_data(enc.pkt, AV_PKT_DATA_NEW_EXTRADATA, ctx->extradata_size);
        if (!header) {
            error = "Cannot copy the encoder's sequence header";
            return false;
        }
        std::memcpy(header, ctx->extradata, ctx->extradata_size);
        enc.video_header_sent = true;
    }
    bytes += static_cast<std::uint64_t>(enc.pkt->size);
    buffer_packet(enc, ctx);
    const bool video = ctx == enc.vctx;
    const auto write =
        [&](Encoder& output) {
            if (!encoder_output_active(output, 0))
                return;
            if (output.output_origin_ns == AV_NOPTS_VALUE) {
                if (!video || !(enc.pkt->flags & AV_PKT_FLAG_KEY))
                    return;
                output.output_origin_ns =
                    av_rescale_q(enc.pkt->dts, ctx->time_base, AVRational{1, 1000000000});
            }
            const auto origin =
                av_rescale_q(output.output_origin_ns, AVRational{1, 1000000000}, ctx->time_base);
            if (output.rebase_output && enc.pkt->dts < origin)
                return;
            AVPacket* packet = av_packet_clone(enc.pkt);
            if (packet) {
                auto* stream = video ? output.vst : output.ast;
                packet->pts -= origin;
                packet->dts -= origin;
                packet->stream_index = stream->index;
                packet->time_base = ctx->time_base; // The writer knows the container's.
            }
            enqueue_output(output, packet);
        };
    write(enc);
    for (auto& output : enc.outputs)
        if (output)
            write(*output);
    av_packet_unref(enc.pkt);
    if (!enc.replay_seconds && !encoder_output_active(enc, 0) &&
        std::ranges::none_of(enc.outputs, [](const auto& output) {
            return output && encoder_output_active(*output, 0);
        })) {
        error = encoder_output_error(enc, 0);
        if (error.empty())
            error = "No output destinations remain";
        return false;
    }
    return true;
}

#ifdef _WIN32
MfD3d11Encoder::Output native_output(Encoder& enc) {
    return [&enc](std::span<const std::uint8_t> data, std::int64_t pts, std::int64_t duration,
                  bool key, std::span<const std::uint8_t> header, std::string& error) {
        auto* ctx = enc.vctx;
        if (!header.empty() && !ctx->extradata_size) {
            ctx->extradata = static_cast<std::uint8_t*>(
                av_mallocz(header.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (!ctx->extradata) {
                error = "Cannot allocate H.264 header";
                return false;
            }
            std::memcpy(ctx->extradata, header.data(), header.size());
            ctx->extradata_size = static_cast<int>(header.size());
        }
        av_packet_unref(enc.pkt);
        if (av_new_packet(enc.pkt, static_cast<int>(data.size())) < 0) {
            error = "Cannot allocate H.264 packet";
            return false;
        }
        std::memcpy(enc.pkt->data, data.data(), data.size());
        enc.pkt->pts = enc.pkt->dts = av_rescale_q(pts, {1, 1000000000}, ctx->time_base);
        enc.pkt->duration = av_rescale_q(duration, {1, 1000000000}, ctx->time_base);
        if (key)
            enc.pkt->flags |= AV_PKT_FLAG_KEY;
        return publish_packet(enc, ctx, enc.stats.video_bytes, error);
    };
}

bool native_host(Encoder& enc, const std::uint8_t* y, int ys, const std::uint8_t* uv, int uvs,
                 std::int64_t pts_ns, std::string& error) {
    if (enc.t0_ns == AV_NOPTS_VALUE)
        enc.t0_ns = pts_ns;
    const auto start = std::chrono::steady_clock::now();
    const bool key = std::exchange(enc.force_keyframe, false);
    if (!enc.native->host_frame(y, ys, uv, uvs, pts_ns - enc.t0_ns, key, native_output(enc), error))
        return false;
    enc.stats.video_encode_ms.push_back(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
            .count());
    ++enc.stats.video_frames;
    return true;
}
#endif

/// Drains packets from an encoder into the muxer.
bool drain(Encoder& enc, AVCodecContext* ctx, AVStream*, std::uint64_t& bytes, std::string& error) {
    for (;;) {
        const int r = avcodec_receive_packet(ctx, enc.pkt);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF)
            return true;
        if (r < 0) {
            error = std::format("avcodec_receive_packet: {}", av_err(r));
            return false;
        }
        if (!publish_packet(enc, ctx, bytes, error))
            return false;
    }
}

#ifdef __linux__
/// Surfaces on one Intel or AMD card, for an encoder there to read. Null with `why` when there is
/// no such card or its driver does not load.
AVBufferRef* vaapi_frames(const RuntimeConfig& cfg, std::string& why) {
    why = cfg.device.empty() ? "no Intel or AMD graphics card"
                                   : "no graphics card at " + cfg.device;
    for (const auto& card : gpus()) {
        if (card.driver.empty() || (!cfg.device.empty() && card.address != cfg.device))
            continue;
        AVDictionary* options = nullptr;
        av_dict_set(&options, "driver", card.driver.c_str(), 0);
        AVBufferRef* device = nullptr;
        const int opened = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI,
                                                  card.node.c_str(), options, 0);
        av_dict_free(&options);
        if (opened < 0) {
            why = std::format("{}: its VAAPI driver does not load ({})", card.name, av_err(opened));
            continue;
        }
        AVBufferRef* result = av_hwframe_ctx_alloc(device);
        av_buffer_unref(&device);
        if (!result)
            continue;
        auto* frames = reinterpret_cast<AVHWFramesContext*>(result->data);
        frames->format = AV_PIX_FMT_VAAPI;
        frames->sw_format = AV_PIX_FMT_NV12;
        frames->width = static_cast<int>(cfg.width);
        frames->height = static_cast<int>(cfg.height);
        if (const int made = av_hwframe_ctx_init(result); made >= 0)
            return result;
        else
            why = std::format("{}: no video surfaces ({})", card.name, av_err(made));
        av_buffer_unref(&result);
    }
    return nullptr;
}
#endif

/// Tries one video encoder by name. Returns nullptr when the encoder is absent or refuses to open,
/// which is the ladder's whole mechanism - "not available" and "present but unusable here" must
/// both fall through to the next rung rather than abort the run.
AVCodecContext* try_video(const char* name, const RuntimeConfig& cfg, AVFormatContext* fmt,
                          std::string& why, AVBufferRef* hw_frames = nullptr) {
#ifdef _WIN32
    // ponytail: FFmpeg 7.1 shuts MF down twice when hardware enumeration is empty;
    // remove this preflight when the bundled FFmpeg balances failed initialization.
    if (std::strcmp(name, "h264_mf") == 0 && cfg.video_options.contains("hw_encoding") &&
        cfg.video_options.at("hw_encoding") == "1" && !mf_hardware_h264_available()) {
        why = "No Media Foundation H.264 hardware encoder is available";
        return nullptr;
    }
#endif
    const AVCodec* codec = avcodec_find_encoder_by_name(name);
    if (codec == nullptr) {
        why = "not built into this libavcodec";
        return nullptr;
    }
    AVCodecContext* c = avcodec_alloc_context3(codec);
    if (c == nullptr) {
        why = "avcodec_alloc_context3 failed";
        return nullptr;
    }
    c->width = static_cast<int>(cfg.width);
    c->height = static_cast<int>(cfg.height);
    c->time_base = AVRational{cfg.fps_den, cfg.fps_num};
    c->framerate = AVRational{cfg.fps_num, cfg.fps_den};
    // NV12 rather than I420: it is what NVENC wants natively, what the GPU convert shader
    // produces, and what a Vulkan video encode surface will be (G8_B8R8_2PLANE_420_UNORM). A
    // codec that cannot take it falls back to I420, and the GPU convert path is then refused
    // rather than silently feeding it the wrong layout.
    c->pix_fmt =
        cfg.video_options.contains("profile") && cfg.video_options.at("profile") == "main10"
            ? AV_PIX_FMT_P010LE
            : AV_PIX_FMT_NV12;
    // AVCodec::pix_fmts was removed in FFmpeg 7; avcodec_get_supported_config is the current
    // way to ask, and it can answer "no list", which means the codec accepts anything.
    {
        const AVPixelFormat* fmts = nullptr;
        int n = 0;
        if (avcodec_get_supported_config(c, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0,
                                         reinterpret_cast<const void**>(&fmts), &n) >= 0 &&
            fmts != nullptr) {
            bool format_ok = false;
            for (int k = 0; k < n; ++k)
                if (fmts[k] == c->pix_fmt)
                    format_ok = true;
            if (!format_ok)
                c->pix_fmt =
                    c->pix_fmt == AV_PIX_FMT_P010LE ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
        }
    }
    if (hw_frames) {
        c->hw_frames_ctx = av_buffer_ref(hw_frames);
        c->pix_fmt = reinterpret_cast<AVHWFramesContext*>(hw_frames->data)->format;
        c->sw_pix_fmt = AV_PIX_FMT_NV12;
    }
#ifdef __APPLE__
    if (std::string_view{name}.ends_with("_videotoolbox")) {
        AVBufferRef* device = nullptr;
        const int opened = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
                                                 nullptr, nullptr, 0);
        if (opened >= 0) c->hw_frames_ctx = av_hwframe_ctx_alloc(device);
        av_buffer_unref(&device);
        if (!c->hw_frames_ctx) {
            why = "Cannot create VideoToolbox frame context";
            avcodec_free_context(&c); return nullptr;
        }
        auto* frames = reinterpret_cast<AVHWFramesContext*>(c->hw_frames_ctx->data);
        frames->format = AV_PIX_FMT_VIDEOTOOLBOX;
        frames->sw_format = AV_PIX_FMT_NV12;
        frames->width = c->width; frames->height = c->height;
        static_cast<AVVTFramesContext*>(frames->hwctx)->color_range = AVCOL_RANGE_MPEG;
        const int initialized = av_hwframe_ctx_init(c->hw_frames_ctx);
        if (initialized < 0) {
            why = "Cannot initialize VideoToolbox frames: " + av_err(initialized);
            avcodec_free_context(&c); return nullptr;
        }
        c->pix_fmt = AV_PIX_FMT_VIDEOTOOLBOX;
        c->sw_pix_fmt = AV_PIX_FMT_NV12;
    }
#endif
    c->bit_rate = cfg.bitrate;
    c->gop_size =
        cfg.keyframe_interval_ms == 0
            ? -1
            : std::max(1, static_cast<int>(
                              (static_cast<std::int64_t>(cfg.fps_num) * cfg.keyframe_interval_ms +
                               static_cast<std::int64_t>(cfg.fps_den) * 500) /
                              (static_cast<std::int64_t>(cfg.fps_den) * 1000)));
    c->max_b_frames = 0; // live: no reordering delay
    // State the colour properties rather than leaving them unset. An unset matrix in an H.264
    // bitstream means "assume BT.601", which is wrong for everything we produce.
    c->colorspace = AVCOL_SPC_BT709;
    c->color_primaries = AVCOL_PRI_BT709;
    c->color_trc = AVCOL_TRC_BT709;
    c->color_range = AVCOL_RANGE_MPEG;
    if (fmt && (fmt->oformat->flags & AVFMT_GLOBALHEADER) != 0)
        c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    if (cfg.video_options.empty() && std::strcmp(name, "libx264") == 0) {
        av_opt_set(c->priv_data, "preset", "veryfast", 0);
        av_opt_set(c->priv_data, "tune", "zerolatency", 0);
    } else if (cfg.video_options.empty() && std::strcmp(name, "h264_nvenc") == 0) {
        av_opt_set(c->priv_data, "preset", "p4", 0);
        av_opt_set(c->priv_data, "tune", "ll", 0);
        av_opt_set(c->priv_data, "rc", "cbr", 0);
    }

    AVDictionary* options = nullptr;
    for (const auto& [key, value] : cfg.video_options) {
        if (key == "x264-params") {
            AVDictionary* parameters = nullptr;
            char* serialised = nullptr;
            const int parsed = av_dict_parse_string(&parameters, value.c_str(), "=", " :", 0);
            if (parsed >= 0)
                av_dict_get_string(parameters, &serialised, '=', ':');
            av_dict_free(&parameters);
            if (parsed < 0 || !serialised) {
                why = "x264 options must be key=value pairs separated by spaces or colons";
                av_dict_free(&options);
                avcodec_free_context(&c);
                return nullptr;
            }
            av_dict_set(&options, key.c_str(), serialised, 0);
            av_free(serialised);
        } else {
            av_dict_set(&options, key.c_str(), value.c_str(), 0);
        }
    }
    if (!cfg.custom_options.empty() &&
        av_dict_parse_string(&options, cfg.custom_options.c_str(), "=", " :", 0) < 0) {
        why = "encoder options must be key=value pairs separated by spaces or colons";
        av_dict_free(&options);
        avcodec_free_context(&c);
        return nullptr;
    }
    if (std::string_view{name}.ends_with("_videotoolbox")) {
        // A hardware selection must never be satisfied by VideoToolbox's software encoder.
        av_dict_set(&options, "allow_sw", "0", 0);
        av_dict_set(&options, "require_sw", "0", 0);
        av_dict_set(&options, "realtime", "1", 0);
    }
    const int r = avcodec_open2(c, codec, &options);
    const std::string unused =
        av_dict_count(options) ? av_dict_get(options, "", nullptr, AV_DICT_IGNORE_SUFFIX)->key : "";
    av_dict_free(&options);
    if (r < 0 || !unused.empty()) {
        why = r < 0 ? av_err(r) : "unrecognised encoder option: " + unused;
        avcodec_free_context(&c);
        return nullptr;
    }
    return c;
}

#if MUNKICAST_HAVE_FFNVCODEC
// The CUDA device whose UUID is the Vulkan compositor's, so NVENC reads memory on that GPU.
// Null when there is none: no NVIDIA driver, or the compositor runs on another vendor's GPU.
AVBufferRef* cuda_device_for(const std::array<std::uint8_t, 16>& uuid, CudaFunctions* cu) {
    int count = 0;
    if (!cu->cuDeviceGetUuid || cu->cuInit(0) != CUDA_SUCCESS ||
        cu->cuDeviceGetCount(&count) != CUDA_SUCCESS)
        return nullptr;
    for (int i = 0; i < count; ++i) {
        CUdevice device = 0;
        CUuuid id{};
        if (cu->cuDeviceGet(&device, i) != CUDA_SUCCESS ||
            cu->cuDeviceGetUuid(&id, device) != CUDA_SUCCESS ||
            std::memcmp(id.bytes, uuid.data(), uuid.size()) != 0)
            continue;
        AVBufferRef* result = nullptr;
        if (av_hwdevice_ctx_create(&result, AV_HWDEVICE_TYPE_CUDA, std::to_string(i).c_str(),
                                   nullptr, 0) < 0)
            return nullptr;
        return result;
    }
    return nullptr;
}

// Reopens an NV12 NVENC context to take CUDA frames. Any failure leaves the CPU-input encoder.
void open_device_input(Encoder& enc, const char* name, AVFormatContext* fmt) {
    // HEVC reads the same NV12 as H.264. Ten-bit HEVC is P010 and stays on system memory.
    if ((std::strcmp(name, "h264_nvenc") != 0 && std::strcmp(name, "hevc_nvenc") != 0) ||
        enc.vctx->pix_fmt != AV_PIX_FMT_NV12 ||
        std::ranges::all_of(enc.cfg.gpu_uuid, [](auto b) { return b == 0; }))
        return;
    const auto give_up = [&](const char* why) {
        lc::warn("NVENC GPU input unavailable ({}); using system-memory frames", why);
        av_buffer_unref(&enc.cuda_frames);
        av_buffer_unref(&enc.cuda_device);
        cuda_free_functions(&enc.cu);
    };
    if (cuda_load_functions(&enc.cu, nullptr) < 0 || !enc.cu->cuImportExternalMemory ||
        !enc.cu->cuExternalMemoryGetMappedBuffer || !enc.cu->cuDestroyExternalMemory)
        return give_up("CUDA driver lacks external memory");
    enc.cuda_device = cuda_device_for(enc.cfg.gpu_uuid, enc.cu);
    if (!enc.cuda_device)
        return give_up("compositor GPU is not a CUDA device");
    enc.cuda_frames = av_hwframe_ctx_alloc(enc.cuda_device);
    if (!enc.cuda_frames)
        return give_up("frames context");
    auto* frames = reinterpret_cast<AVHWFramesContext*>(enc.cuda_frames->data);
    frames->format = AV_PIX_FMT_CUDA;
    frames->sw_format = AV_PIX_FMT_NV12;
    frames->width = enc.vctx->width;
    frames->height = enc.vctx->height;
    frames->initial_pool_size = 0; // Frames point at imported memory; the pool is never drawn.
    if (av_hwframe_ctx_init(enc.cuda_frames) < 0)
        return give_up("frames context init");
    auto cfg = enc.cfg;
    std::string why;
    // try_video sets NV12; the CUDA context replaces it with hardware frames of that layout.
    AVCodecContext* hardware = try_video(name, cfg, fmt, why, enc.cuda_frames);
    if (!hardware)
        return give_up(why.c_str());
    avcodec_free_context(&enc.vctx);
    enc.vctx = hardware;
    lc::info("NVENC reads frames from GPU memory (zero-copy)");
}
#else
void open_device_input(Encoder&, const char*, AVFormatContext*) {}
#endif

} // namespace

namespace {
/// As `try_video`, on the graphics card the encoder's name implies.
AVCodecContext* open_video(const char* name, const RuntimeConfig& cfg, AVFormatContext* fmt,
                           std::string& why) {
#ifdef __linux__
    if (std::string_view{name}.ends_with("_vaapi")) {
        AVBufferRef* frames = vaapi_frames(cfg, why);
        if (!frames)
            return nullptr;
        auto* opened = try_video(name, cfg, fmt, why, frames);
        if (!opened) {
            // Newer Intel chips only have the fixed-function encoder, and it has to be asked for.
            auto fixed = cfg;
            fixed.video_options["low_power"] = "1";
            std::string also;
            opened = try_video(name, fixed, fmt, also, frames);
        }
        av_buffer_unref(&frames);
        return opened;
    }
#endif
    return try_video(name, cfg, fmt, why);
}
} // namespace

bool encoder_opens(const std::string& codec, const std::string& implementation,
                   const std::string& device) {
    RuntimeConfig cfg;
    cfg.width = cfg.source_width = 640; // Above the smallest picture any of the cards take.
    cfg.height = cfg.source_height = 360;
    cfg.fps_num = 30;
    cfg.bitrate = 2'000'000;
    cfg.device = device;
    std::string why;
    // A card that is not there is an answer here, not something to put in the log.
#ifdef _WIN32
    if (implementation == "mediafoundation") {
        cfg.force_tier = ffmpeg_name(codec, implementation);
        const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        // Opening is not enough to go by: some only refuse once there is a picture.
        int packets = 0;
        if (auto native = MfD3d11Encoder::open(cfg, why)) {
            const MfD3d11Encoder::Output take = [&](auto, auto, auto, auto, auto, auto&) {
                ++packets;
                return true;
            };
            const std::vector<std::uint8_t> grey(std::size_t{cfg.width} * cfg.height * 3 / 2, 128);
            const int stride = static_cast<int>(cfg.width);
            bool good = true;
            for (int i = 0; good && i < 4; ++i)
                good = native->host_frame(grey.data(), stride,
                                          grey.data() + std::size_t{cfg.width} * cfg.height, stride,
                                          1'000'000'000LL * i / cfg.fps_num, i == 0, take, why);
            if (!good || !native->finish(take, why))
                packets = 0;
        }
        if (SUCCEEDED(com))
            CoUninitialize();
        if (!packets)
            lc::info("{} on {} is not offered: {}", codec, device, why);
        return packets > 0;
    }
#endif
    const int level = av_log_get_level();
    av_log_set_level(AV_LOG_QUIET);
    AVCodecContext* c = open_video(ffmpeg_name(codec, implementation).c_str(), cfg, nullptr, why);
    av_log_set_level(level);
    const bool opened = c != nullptr;
    avcodec_free_context(&c);
    return opened;
}

EncoderPtr encoder_open(const RuntimeConfig& cfg, std::string& error) {
    auto enc = EncoderPtr(new Encoder());
    enc->cfg = cfg;
    enc->network = network_path(cfg.path);
    NetworkOperation operation(*enc);
    if (cfg.path.find('\0') != std::string::npos) {
        error = "the recording path contains a null character";
        return nullptr;
    }
    if (enc->cfg.source_width == 0)
        enc->cfg.source_width = cfg.width;
    if (enc->cfg.source_height == 0)
        enc->cfg.source_height = cfg.height;

    int r = avformat_alloc_output_context2(&enc->fmt, nullptr,
                                           enc->network       ? "flv"
                                           : cfg.path.empty() ? "matroska"
                                                              : nullptr,
                                           cfg.path.empty() ? nullptr : cfg.path.c_str());
    if (r < 0 || enc->fmt == nullptr) {
        error = std::format("avformat_alloc_output_context2: {}", av_err(r));
        return nullptr;
    }

    // Walk the ladder. Pinning a tier is for bisecting a problem, not for normal use.
    struct Rung {
        VideoTier tier;
        const char* name;
    };

    std::vector<Rung> ladder = {
#ifdef _WIN32
        {VideoTier::MediaFoundation, "h264_mf"},
#endif
#ifdef __APPLE__
        {VideoTier::VideoToolbox, "h264_videotoolbox"},
#else
        {VideoTier::Nvenc, "h264_nvenc"},
#endif
        {VideoTier::X264, "libx264"},
    };
    if (!cfg.force_tier.empty()) {
        const auto tier = cfg.force_tier.ends_with("_videotoolbox") ? VideoTier::VideoToolbox
                          : cfg.force_tier.ends_with("_mf")         ? VideoTier::MediaFoundation
                          : cfg.force_tier.ends_with("_nvenc")      ? VideoTier::Nvenc
                          : cfg.force_tier.ends_with("_vaapi")      ? VideoTier::Vaapi
                          : cfg.force_tier == "libx264"             ? VideoTier::X264
                                                                    : VideoTier::None;
        ladder = {{tier, cfg.force_tier.c_str()}};
    }
    for (const Rung& rung : ladder) {
        std::string why;
#ifdef _WIN32
        const bool media_foundation = std::string_view{rung.name}.ends_with("_mf");
        if (media_foundation && (cfg.d3d11_device || !cfg.device.empty())) {
            enc->native = MfD3d11Encoder::open(enc->cfg, why);
            if (enc->native) {
                enc->vctx = avcodec_alloc_context3(nullptr);
                if (!enc->vctx) {
                    error = "Cannot allocate H.264 metadata";
                    return nullptr;
                }
                auto* c = enc->vctx;
                c->codec_type = AVMEDIA_TYPE_VIDEO;
                c->codec_id = std::strcmp(rung.name, "hevc_mf") == 0 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
                c->width = cfg.width;
                c->height = cfg.height;
                c->pix_fmt = AV_PIX_FMT_NV12;
                c->time_base = {cfg.fps_den, cfg.fps_num};
                c->framerate = {cfg.fps_num, cfg.fps_den};
                c->bit_rate = cfg.bitrate;
                c->colorspace = AVCOL_SPC_BT709;
                c->color_range = AVCOL_RANGE_MPEG;
                c->color_primaries = AVCOL_PRI_BT709;
                c->color_trc = AVCOL_TRC_BT709;
                const auto header = enc->native->header();
                if (!header.empty()) {
                    c->extradata = static_cast<std::uint8_t*>(
                        av_mallocz(header.size() + AV_INPUT_BUFFER_PADDING_SIZE));
                    if (!c->extradata) {
                        error = "Cannot allocate H.264 header";
                        return nullptr;
                    }
                    std::memcpy(c->extradata, header.data(), header.size());
                    c->extradata_size = static_cast<int>(header.size());
                }
                enc->stats.hardware = true;
                lc::info("Native D3D11 encoder: {}", enc->native->name());
            } else
                lc::info("Native D3D11 encoding unavailable: {}", why);
        }
        // A card that was asked for by name is not quietly swapped for another.
        if (!enc->vctx && media_foundation && !cfg.device.empty()) {
            error = why.empty() ? "the chosen graphics card does not encode this" : why;
            return nullptr;
        }
        if (!enc->vctx && std::strcmp(rung.name, "h264_mf") == 0 &&
            !cfg.video_options.contains("hw_encoding")) {
            auto hardware = cfg;
            hardware.video_options["hw_encoding"] = "1";
            enc->vctx = try_video(rung.name, hardware, enc->fmt, why);
            enc->stats.hardware = enc->vctx != nullptr;
            if (!enc->vctx)
                lc::info("Media Foundation hardware encoder unavailable: {}; trying software", why);
        }
#endif
        if (!enc->vctx)
            enc->vctx = open_video(rung.name, cfg, enc->fmt, why);
        if (enc->vctx != nullptr) {
            enc->stats.tier = rung.tier;
            enc->stats.video_encoder = rung.name;
            open_device_input(*enc, rung.name, enc->fmt);
            break;
        }
        error = std::format("{}: {}", rung.name, why);
        lc::warn("encoder tier {} unavailable: {}", rung.name, why);
    }
    if (enc->vctx == nullptr) {
        if (error.empty())
            error = "no usable video encoder";
        return nullptr;
    }
    lc::info("video encoder: {} ({}x{} @ {}/{}, {} kbps)", enc->stats.video_encoder, cfg.width,
             cfg.height, cfg.fps_num, cfg.fps_den, cfg.bitrate / 1000);

    enc->vst = avformat_new_stream(enc->fmt, nullptr);
    if (enc->vst == nullptr) {
        error = "avformat_new_stream (video) failed";
        return nullptr;
    }
    enc->vst->time_base = enc->vctx->time_base;
    enc->vst->avg_frame_rate = enc->vctx->framerate;
    enc->vst->r_frame_rate = enc->vctx->framerate;
    avcodec_parameters_from_context(enc->vst->codecpar, enc->vctx);

    enc->vframe = av_frame_alloc();
    enc->vframe->format = enc->vctx->hw_frames_ctx ? AV_PIX_FMT_NV12 : enc->vctx->pix_fmt;
    enc->vframe->width = enc->vctx->width;
    enc->vframe->height = enc->vctx->height;
    enc->vframe->colorspace = enc->vctx->colorspace;
    enc->vframe->color_range = enc->vctx->color_range;
    if ((r = av_frame_get_buffer(enc->vframe, 0)) < 0) {
        error = std::format("av_frame_get_buffer (video): {}", av_err(r));
        return nullptr;
    }

    // The frame API selects optimized conversions and divides work between CPU threads.
    // The legacy sws_scale path processes RGBA -> NV12 on one thread even for hardware encode.
    enc->sws = sws_alloc_context();
    if (enc->sws == nullptr) {
        error = "sws_alloc_context failed";
        return nullptr;
    }
    const int scale_flags = cfg.rescale_filter == "lanczos"   ? SWS_LANCZOS
                            : cfg.rescale_filter == "bicubic" ? SWS_BICUBIC
                                                              : SWS_BILINEAR;
    if (av_opt_set_int(enc->sws, "threads", 0, 0) < 0 ||
        av_opt_set_int(enc->sws, "sws_flags", scale_flags, 0) < 0) {
        error = "cannot configure video color conversion";
        return nullptr;
    }
#ifdef _WIN32
    // FFmpeg 7.1 needs geometry before initializing its threaded frame scaler.
    for (const auto& [name, value] :
         {std::pair{"srcw", static_cast<int>(enc->cfg.source_width)},
          {"srch", static_cast<int>(enc->cfg.source_height)},
          {"dstw", enc->vframe->width},
          {"dsth", enc->vframe->height},
          {"src_format", int(cfg.source_rgba ? AV_PIX_FMT_RGBA : AV_PIX_FMT_BGRA)},
          {"dst_format", enc->vframe->format},
          {"threads", int(std::clamp(std::thread::hardware_concurrency(), 1u, 8u))}}) {
        if (av_opt_set_int(enc->sws, name, value, 0) < 0) {
            error = "cannot configure Windows video color conversion";
            return nullptr;
        }
    }
    if (sws_init_context(enc->sws, nullptr, nullptr) < 0 ||
        sws_setColorspaceDetails(enc->sws, sws_getCoefficients(SWS_CS_ITU709), 1,
                                 sws_getCoefficients(SWS_CS_ITU709), 0, 0, 1 << 16, 1 << 16) < 0) {
        error = "cannot initialize Windows video color conversion";
        return nullptr;
    }
#endif
    enc->vframe->color_primaries = enc->vctx->color_primaries;
    enc->vframe->color_trc = enc->vctx->color_trc;

    // --- audio ---
    if (cfg.audio_channels > 0) {
        const AVCodec* acodec = cfg.audio_codec == "aac"    ? avcodec_find_encoder(AV_CODEC_ID_AAC)
                                : cfg.audio_codec == "opus" ? avcodec_find_encoder(AV_CODEC_ID_OPUS)
                                                            : nullptr;
        if (acodec == nullptr) {
            error = "no encoder available for audio codec: " + cfg.audio_codec;
            return nullptr;
        }
        enc->actx = avcodec_alloc_context3(acodec);
        enc->actx->sample_fmt = AV_SAMPLE_FMT_FLTP;
        const AVSampleFormat* formats = nullptr;
        int format_count = 0;
        if (avcodec_get_supported_config(enc->actx, acodec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0,
                                         reinterpret_cast<const void**>(&formats),
                                         &format_count) >= 0 &&
            formats && format_count > 0 &&
            std::find(formats, formats + format_count, AV_SAMPLE_FMT_FLTP) ==
                formats + format_count)
            enc->actx->sample_fmt = formats[0];
        enc->actx->sample_rate = static_cast<int>(cfg.audio_rate);
        enc->actx->bit_rate = cfg.audio_bitrate;
        av_channel_layout_default(&enc->actx->ch_layout, static_cast<int>(cfg.audio_channels));
        enc->actx->time_base = AVRational{1, static_cast<int>(cfg.audio_rate)};
        if ((enc->fmt->oformat->flags & AVFMT_GLOBALHEADER) != 0)
            enc->actx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if ((r = avcodec_open2(enc->actx, acodec, nullptr)) < 0) {
            error = std::format("avcodec_open2 (audio): {}", av_err(r));
            return nullptr;
        }
        enc->stats.audio_encoder = acodec->name;

        enc->ast = avformat_new_stream(enc->fmt, nullptr);
        enc->ast->time_base = enc->actx->time_base;
        avcodec_parameters_from_context(enc->ast->codecpar, enc->actx);

        AVChannelLayout in_layout;
        av_channel_layout_default(&in_layout, static_cast<int>(cfg.audio_channels));
        r = swr_alloc_set_opts2(&enc->swr, &enc->actx->ch_layout, enc->actx->sample_fmt,
                                static_cast<int>(cfg.audio_rate), &in_layout, AV_SAMPLE_FMT_FLT,
                                static_cast<int>(cfg.audio_rate), 0, nullptr);
        if (r < 0 || swr_init(enc->swr) < 0) {
            error = "swr_init failed";
            return nullptr;
        }
        enc->fifo = av_audio_fifo_alloc(enc->actx->sample_fmt, static_cast<int>(cfg.audio_channels),
                                        enc->actx->frame_size * 8);

        enc->aframe = av_frame_alloc();
        enc->aframe->format = enc->actx->sample_fmt;
        enc->aframe->nb_samples = enc->actx->frame_size;
        av_channel_layout_copy(&enc->aframe->ch_layout, &enc->actx->ch_layout);
        if ((r = av_frame_get_buffer(enc->aframe, 0)) < 0) {
            error = std::format("av_frame_get_buffer (audio): {}", av_err(r));
            return nullptr;
        }
        lc::info("audio encoder: {} ({} Hz, {} ch, {} kbps, frame {})", enc->stats.audio_encoder,
                 cfg.audio_rate, cfg.audio_channels, cfg.audio_bitrate / 1000,
                 enc->actx->frame_size);
    }

    if (!cfg.path.empty() && !open_muxer(enc.get(), error))
        return nullptr;
    enc->pkt = av_packet_alloc();
    return enc;
}

namespace {
EncoderPtr copy_output(Encoder& enc, const std::string& path, std::string& error) {
    if (path.empty() || path.find('\0') != std::string::npos) {
        error = "Invalid output path";
        return nullptr;
    }
    auto output = EncoderPtr(new Encoder());
    output->cfg = enc.cfg;
    output->cfg.path = path;
    output->network = network_path(path);
    output->output_origin_ns = AV_NOPTS_VALUE;
    output->rebase_output = true;
    NetworkOperation operation(*output);
    int result = avformat_alloc_output_context2(&output->fmt, nullptr,
                                                output->network ? "flv" : nullptr, path.c_str());
    if (result < 0 || !output->fmt) {
        error = "Cannot create output container";
        return nullptr;
    }
    const auto stream = [&](AVStream* source, AVCodecContext* codec) -> AVStream* {
        auto* copy = avformat_new_stream(output->fmt, nullptr);
        if (!copy || avcodec_parameters_from_context(copy->codecpar, codec) < 0)
            return nullptr;
        copy->codecpar->codec_tag = 0;
        copy->time_base = source->time_base;
        copy->avg_frame_rate = source->avg_frame_rate;
        copy->r_frame_rate = source->r_frame_rate;
        return copy;
    };
    output->vst = stream(enc.vst, enc.vctx);
    if (enc.ast)
        output->ast = stream(enc.ast, enc.actx);
    if (!output->vst || (enc.ast && !output->ast)) {
        error = "Cannot copy output stream parameters";
        return nullptr;
    }
    if (!open_muxer(output.get(), error))
        return nullptr;
    return output;
}
} // namespace

std::optional<std::size_t> encoder_add_output(Encoder& enc, const std::string& path,
                                              std::string& error) {
    auto output = copy_output(enc, path, error);
    if (!output)
        return std::nullopt;
    enc.outputs.push_back(std::move(output));
    enc.force_keyframe = true;
    return enc.outputs.size();
}

bool encoder_set_replay(Encoder& enc, std::uint32_t seconds, std::uint64_t bytes,
                        std::string& error) {
    if (seconds > 86400 || (seconds && (bytes < 1048576 || bytes > 1099511627776ULL))) {
        error = "Replay requires 1–86400 seconds and 1–1048576 MB.";
        return false;
    }
    enc.replay.clear();
    enc.replay_seconds = seconds;
    enc.replay_limit = bytes;
    enc.force_keyframe = true;
    return true;
}

ReplayStats encoder_replay_stats(const Encoder& enc) {
    const auto duration =
        enc.replay.empty() ? 0
                           : std::max<std::int64_t>(
                                 0, (enc.replay_latest_ns - enc.replay.front().time_ns) / 1000000);
    return {enc.replay_bytes->load(), static_cast<std::uint64_t>(duration), enc.replay_seconds != 0,
            enc.replay_save.valid()};
}

std::optional<ReplayResult> encoder_poll_replay(Encoder& enc) {
    if (!enc.replay_save.valid() ||
        enc.replay_save.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return std::nullopt;
    return enc.replay_save.get();
}

bool encoder_save_replay(Encoder& enc, const std::string& path, std::string& error) {
    if (enc.replay.empty() || !enc.replay_seconds) {
        error = "Replay buffer is not ready yet.";
        return false;
    }
    if (enc.replay_save.valid()) {
        error = "A replay clip is already being saved.";
        return false;
    }
    if (path.empty() || network_path(path) || !path.ends_with(".mkv")) {
        error = "A replay clip requires a local MKV path.";
        return false;
    }
    auto output = copy_output(enc, path, error);
    // Its pictures are in the buffer, so what header there is to come has come.
    if (!output || (output->header_due && !write_header(*output, nullptr, error)))
        return false;
    auto snapshot = enc.replay;
    try {
        enc.replay_save = std::async(std::launch::async, [output = std::move(output),
                                                          snapshot = std::move(snapshot),
                                                          path]() mutable {
            ReplayResult result{path, {}};
            const auto origin = snapshot.front().time_ns;
            for (const auto& stored : snapshot) {
                if (stored.time_ns < origin)
                    continue;
                auto* packet = av_packet_clone(stored.packet.get());
                if (!packet) {
                    result.error = "Cannot allocate replay packet.";
                    break;
                }
                auto* stream = stored.video ? output->vst : output->ast;
                const auto base = av_rescale_q(origin, AVRational{1, 1000000000}, stored.time_base);
                packet->pts -= base;
                packet->dts -= base;
                packet->stream_index = stream->index;
                av_packet_rescale_ts(packet, stored.time_base, stream->time_base);
                const int written = av_interleaved_write_frame(output->fmt, packet);
                av_packet_free(&packet);
                if (written < 0) {
                    result.error = "Could not write replay clip: " + av_err(written);
                    break;
                }
            }
            std::string closed;
            if (!encoder_remove_output(*output, 0, closed)) {
                if (!result.error.empty())
                    result.error += " ";
                result.error += closed;
            }
            return result;
        });
    } catch (const std::exception& e) {
        error = std::string("Cannot start replay writer: ") + e.what();
        return false;
    }
    return true;
}

bool encoder_output_active(const Encoder& enc, std::size_t id) {
    if (id != 0)
        return id <= enc.outputs.size() && enc.outputs[id - 1] &&
               encoder_output_active(*enc.outputs[id - 1], 0);
    std::lock_guard lock(enc.output_mutex);
    return (enc.header_written || enc.header_due) && !enc.output_finishing && enc.output_error.empty();
}

std::string encoder_output_error(const Encoder& enc, std::size_t id) {
    if (id != 0)
        return id <= enc.outputs.size() && enc.outputs[id - 1]
                   ? encoder_output_error(*enc.outputs[id - 1], 0)
                   : std::string{};
    std::lock_guard lock(enc.output_mutex);
    return enc.output_error;
}

bool encoder_remove_output(Encoder& enc, std::size_t id, std::string& error) {
    Encoder* output = id == 0                    ? &enc
                      : id <= enc.outputs.size() ? enc.outputs[id - 1].get()
                                                 : nullptr;
    if (!output)
        return true;
    {
        std::lock_guard lock(output->output_mutex);
        output->output_finishing = true;
    }
    output->output_ready.notify_one();
    if (output->output_writer.joinable()) {
        output->output_writer.join();
    } else {
        std::string closed;
        close_muxer(*output, closed);
        std::lock_guard lock(output->output_mutex);
        output->output_packets.clear();
        output->output_bytes = 0;
        if (output->output_error.empty())
            output->output_error = std::move(closed);
    }
    const auto failure = encoder_output_error(*output, 0);
    if (!failure.empty())
        error = failure;
    return failure.empty();
}

namespace {
/// Hands over a finished frame in host memory, through the encoder's own GPU if it has one.
bool submit_host(Encoder& enc, AVFrame* frame, std::string& error) {
    const auto t_begin = std::chrono::steady_clock::now();
    frame->pict_type = enc.force_keyframe ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    enc.force_keyframe = false;
    // An encoder opened for frames of the compositor's GPU still takes the occasional host frame
    // (every GPU slot still queued in NVENC); one on another GPU takes nothing else.
    AVFrame* upload = nullptr;
    if (enc.vctx->hw_frames_ctx) {
        upload = av_frame_alloc();
        if (!upload || av_hwframe_get_buffer(enc.vctx->hw_frames_ctx, upload, 0) < 0 ||
            av_hwframe_transfer_data(upload, frame, 0) < 0 ||
            av_frame_copy_props(upload, frame) < 0) {
            av_frame_free(&upload);
            error = "cannot upload the frame to the GPU encoder";
            return false;
        }
    }
    const int r = avcodec_send_frame(enc.vctx, upload ? upload : frame);
    av_frame_free(&upload);
    if (r < 0) {
        error = std::format("avcodec_send_frame (video): {}", av_err(r));
        return false;
    }
    if (!drain(enc, enc.vctx, enc.vst, enc.stats.video_bytes, error))
        return false;
    enc.stats.video_encode_ms.push_back(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_begin)
            .count());
    ++enc.stats.video_frames;
    return true;
}
} // namespace

bool encoder_video(Encoder& enc, const std::uint8_t* bgra, std::size_t stride, std::int64_t pts_ns,
                   std::string& error) {
    if (!bgra || stride < static_cast<std::size_t>(enc.cfg.source_width) * 4 ||
        stride > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        error = "invalid video frame stride or pixels";
        return false;
    }
    if (enc.t0_ns == AV_NOPTS_VALUE)
        enc.t0_ns = pts_ns;

    if (av_frame_make_writable(enc.vframe) < 0) {
        error = "av_frame_make_writable (video) failed";
        return false;
    }
    // Timed separately. An earlier version started the clock *after* sws_scale and still called
    // the result "encode+convert", so the colour conversion - the more expensive of the two - was
    // not in the number at all. A stage that is not measured must not appear in the label.
    const auto t_convert = std::chrono::steady_clock::now();
    AVFrame source{};
    source.format = enc.cfg.source_rgba ? AV_PIX_FMT_RGBA : AV_PIX_FMT_BGRA;
    source.width = static_cast<int>(enc.cfg.source_width);
    source.height = static_cast<int>(enc.cfg.source_height);
    source.data[0] = const_cast<std::uint8_t*>(bgra);
    source.linesize[0] = static_cast<int>(stride);
    source.colorspace = AVCOL_SPC_BT709;
    source.color_range = AVCOL_RANGE_JPEG;
    source.color_primaries = enc.vframe->color_primaries;
    source.color_trc = enc.vframe->color_trc;
#ifdef _WIN32
    // Borrow the caller's pixels until the synchronous scaler releases its reference.
    source.extended_data = source.data;
    source.buf[0] = av_buffer_create(
        source.data[0], stride * source.height, [](void*, std::uint8_t*) {}, nullptr,
        AV_BUFFER_FLAG_READONLY);
    const int converted =
        source.buf[0] ? sws_scale_frame(enc.sws, enc.vframe, &source) : AVERROR(ENOMEM);
    av_frame_unref(&source);
#else
    const int converted = sws_scale_frame(enc.sws, enc.vframe, &source);
#endif
    if (converted < 0) {
        error = std::format("video color conversion: {}", av_err(converted));
        return false;
    }
    enc.stats.convert_ms.push_back(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_convert)
            .count());

    enc.vframe->pts =
        av_rescale_q(pts_ns - enc.t0_ns, AVRational{1, 1'000'000'000}, enc.vctx->time_base);

#ifdef _WIN32
    if (enc.native)
        return native_host(enc, enc.vframe->data[0], enc.vframe->linesize[0], enc.vframe->data[1],
                           enc.vframe->linesize[1], pts_ns, error);
#endif
    return submit_host(enc, enc.vframe, error);
}

bool encoder_audio(Encoder& enc, const float* interleaved, std::uint32_t frames,
                   std::int64_t pts_ns, std::string& error) {
    if (enc.actx == nullptr)
        return true;
    if (enc.t0_ns == AV_NOPTS_VALUE)
        enc.t0_ns = pts_ns;

    const std::uint8_t* in[1] = {reinterpret_cast<const std::uint8_t*>(interleaved)};
    // Reuse a scratch planar frame across calls instead of heap-allocating 60 times/sec.
    if (!enc.ascratch || enc.ascratch->nb_samples < static_cast<int>(frames)) {
        av_frame_free(&enc.ascratch);
        enc.ascratch = av_frame_alloc();
        if (!enc.ascratch) {
            error = "av_frame_alloc (audio scratch) failed";
            return false;
        }
        enc.ascratch->format = enc.actx->sample_fmt;
        enc.ascratch->nb_samples = std::max(static_cast<int>(frames), enc.actx->frame_size * 2);
        av_channel_layout_copy(&enc.ascratch->ch_layout, &enc.actx->ch_layout);
        if (av_frame_get_buffer(enc.ascratch, 0) < 0) {
            av_frame_free(&enc.ascratch);
            error = "av_frame_get_buffer (audio scratch) failed";
            return false;
        }
    }
    const int converted = swr_convert(enc.swr, enc.ascratch->data, static_cast<int>(frames), in,
                                      static_cast<int>(frames));
    if (converted < 0) {
        error = "swr_convert failed";
        return false;
    }
    av_audio_fifo_write(enc.fifo, reinterpret_cast<void**>(enc.ascratch->data), converted);

    // Drain the FIFO in exact encoder-frame units. AAC will not accept a partial frame, and
    // padding one would inject silence that accumulates as drift.
    while (av_audio_fifo_size(enc.fifo) >= enc.actx->frame_size) {
        if (av_frame_make_writable(enc.aframe) < 0) {
            error = "av_frame_make_writable (audio) failed";
            return false;
        }
        av_audio_fifo_read(enc.fifo, reinterpret_cast<void**>(enc.aframe->data),
                           enc.actx->frame_size);
        // The master clock: an exact running sample count, never a wall-clock reading.
        enc.aframe->pts = enc.audio_samples;
        enc.audio_samples += enc.actx->frame_size;

        const int r = avcodec_send_frame(enc.actx, enc.aframe);
        if (r < 0) {
            error = std::format("avcodec_send_frame (audio): {}", av_err(r));
            return false;
        }
        if (!drain(enc, enc.actx, enc.ast, enc.stats.audio_bytes, error))
            return false;
        ++enc.stats.audio_frames;
    }
    return true;
}

bool encoder_finish(Encoder& enc, std::string& error) {
#ifdef _WIN32
    if (enc.native) {
        if (!enc.native->finish(native_output(enc), error))
            return false;
    } else
#endif
        if (enc.vctx != nullptr) {
        avcodec_send_frame(enc.vctx, nullptr);
        if (!drain(enc, enc.vctx, enc.vst, enc.stats.video_bytes, error))
            return false;
    }
    if (enc.actx != nullptr) {
        avcodec_send_frame(enc.actx, nullptr);
        if (!drain(enc, enc.actx, enc.ast, enc.stats.audio_bytes, error))
            return false;
    }
    bool success = encoder_remove_output(enc, 0, error);
    for (std::size_t i = 0; i < enc.outputs.size(); ++i) {
        std::string output_error;
        if (!encoder_remove_output(enc, i + 1, output_error)) {
            if (!error.empty())
                error += " ";
            error += output_error;
            success = false;
        }
    }
    return success;
}

bool encoder_video_nv12(Encoder& enc, const std::uint8_t* y, int y_stride, const std::uint8_t* uv,
                        int uv_stride, std::int64_t pts_ns, std::string& error,
                        std::shared_ptr<const void> owner) {
    if (!encoder_is_nv12(enc)) {
        error = "encoder was not opened with NV12; the GPU convert path cannot feed it";
        return false;
    }
    if (!y || !uv || y_stride < enc.vctx->width || uv_stride < enc.vctx->width) {
        error = "invalid NV12 frame planes or strides";
        return false;
    }
    if (enc.t0_ns == AV_NOPTS_VALUE)
        enc.t0_ns = pts_ns;

#ifdef _WIN32
    if (enc.native)
        return native_host(enc, y, y_stride, uv, uv_stride, pts_ns, error);
#endif
    const auto pts =
        av_rescale_q(pts_ns - enc.t0_ns, AVRational{1, 1'000'000'000}, enc.vctx->time_base);
    if (owner) {
        // The pixels are already in the encoder's layout: lend them rather than copy them.
        std::unique_ptr<AVFrame, decltype([](AVFrame* f) { av_frame_free(&f); })> frame{
            av_frame_alloc()};
        if (!frame || av_frame_copy_props(frame.get(), enc.vframe) < 0) {
            error = "cannot allocate a video frame";
            return false;
        }
        frame->format = AV_PIX_FMT_NV12;
        frame->width = enc.vctx->width;
        frame->height = enc.vctx->height;
        frame->data[0] = const_cast<std::uint8_t*>(y);
        frame->data[1] = const_cast<std::uint8_t*>(uv);
        frame->linesize[0] = y_stride;
        frame->linesize[1] = uv_stride;
        auto* held = new std::shared_ptr<const void>(std::move(owner));
        frame->buf[0] = av_buffer_create(
            frame->data[0],
            static_cast<std::size_t>(uv - y) +
                static_cast<std::size_t>(uv_stride) * static_cast<std::size_t>(frame->height / 2),
            [](void* opaque, std::uint8_t*) {
                delete static_cast<std::shared_ptr<const void>*>(opaque);
            },
            held, AV_BUFFER_FLAG_READONLY);
        if (!frame->buf[0]) {
            delete held;
            error = "cannot wrap the video frame";
            return false;
        }
        frame->pts = pts;
        return submit_host(enc, frame.get(), error);
    }
    if (av_frame_make_writable(enc.vframe) < 0) {
        error = "av_frame_make_writable (video) failed";
        return false;
    }

    // Not a conversion - the pixels are already in the encoder's layout. This is only the copy
    // into FFmpeg's own buffer, which exists because the frame must stay valid until the encoder
    // is done with it. Timed separately so it cannot hide inside a number labelled "encode".
    const auto t_copy = std::chrono::steady_clock::now();
    av_image_copy_plane(enc.vframe->data[0], enc.vframe->linesize[0], y, y_stride, enc.vctx->width,
                        enc.vctx->height);
    av_image_copy_plane(enc.vframe->data[1], enc.vframe->linesize[1], uv, uv_stride,
                        enc.vctx->width, enc.vctx->height / 2);
    enc.stats.copy_ms.push_back(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_copy)
            .count());
    enc.vframe->pts = pts;
    return submit_host(enc, enc.vframe, error);
}

bool encoder_is_nv12(const Encoder& enc) {
    return enc.vctx && (enc.vctx->hw_frames_ctx
                            ? reinterpret_cast<const AVHWFramesContext*>(enc.vctx->hw_frames_ctx->data)
                                      ->sw_format == AV_PIX_FMT_NV12
                            : enc.vctx->pix_fmt == AV_PIX_FMT_NV12);
}

bool encoder_takes_device_frames(const Encoder& enc) {
    if (!enc.vctx) return false;
#ifdef _WIN32
    if (enc.native && !enc.native->shares_device())
        return false;
    if (enc.native)
        return (enc.cfg.width == enc.cfg.source_width && enc.cfg.height == enc.cfg.source_height) ||
               enc.cfg.rescale_filter == "bilinear";
#endif
#ifdef __APPLE__
    // ponytail: bicubic/Lanczos resizing stays on CPU until matching Metal kernels are validated.
    if (enc.vctx->pix_fmt == AV_PIX_FMT_VIDEOTOOLBOX)
        return (enc.cfg.width == enc.cfg.source_width && enc.cfg.height == enc.cfg.source_height) ||
               (enc.cfg.rescale_filter != "bicubic" && enc.cfg.rescale_filter != "lanczos");
#endif
    return enc.vctx->pix_fmt == AV_PIX_FMT_CUDA;
}

#ifdef _WIN32
bool encoder_video_d3d11(Encoder& enc, std::shared_ptr<const capture::D3d11Frame> frame,
                         std::int64_t pts_ns, std::string& error) {
    if (!enc.native || !encoder_takes_device_frames(enc)) {
        error = "Encoder does not accept native D3D11 frames";
        return false;
    }
    if (enc.t0_ns == AV_NOPTS_VALUE)
        enc.t0_ns = pts_ns;
    const auto start = std::chrono::steady_clock::now();
    const bool key = std::exchange(enc.force_keyframe, false);
    if (!enc.native->frame(std::move(frame), pts_ns - enc.t0_ns, key, native_output(enc), error))
        return false;
    enc.stats.convert_ms.push_back(0);
    enc.stats.copy_ms.push_back(0);
    enc.stats.video_encode_ms.push_back(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
            .count());
    ++enc.stats.video_frames;
    return true;
}
#endif

#ifdef __APPLE__
bool encoder_video_apple(Encoder& enc, CVPixelBufferRef pixels, std::shared_ptr<const void> owner,
                         std::int64_t pts_ns, std::string& error) {
    if (!enc.vctx || enc.vctx->pix_fmt != AV_PIX_FMT_VIDEOTOOLBOX || !pixels || !owner ||
        CVPixelBufferGetPixelFormatType(pixels) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        CVPixelBufferGetWidth(pixels) != enc.cfg.width || CVPixelBufferGetHeight(pixels) != enc.cfg.height) {
        error = "Invalid VideoToolbox NV12 frame or encoder"; return false;
    }
    auto* frame = av_frame_alloc();
    if (!frame) { error = "Cannot allocate VideoToolbox frame"; return false; }
    auto* held = new std::shared_ptr<const void>(std::move(owner));
    frame->buf[0] = av_buffer_create(nullptr, 0, [](void* opaque, std::uint8_t*) {
        delete static_cast<std::shared_ptr<const void>*>(opaque);
    }, held, 0);
    if (!frame->buf[0]) {
        delete held; av_frame_free(&frame);
        error = "Cannot retain VideoToolbox frame"; return false;
    }
    frame->format = AV_PIX_FMT_VIDEOTOOLBOX;
    frame->width = enc.vctx->width; frame->height = enc.vctx->height;
    frame->hw_frames_ctx = av_buffer_ref(enc.vctx->hw_frames_ctx);
    if (!frame->hw_frames_ctx) {
        av_frame_free(&frame); error = "Cannot retain VideoToolbox frame context"; return false;
    }
    frame->data[3] = reinterpret_cast<std::uint8_t*>(pixels);
    frame->colorspace = enc.vctx->colorspace; frame->color_range = enc.vctx->color_range;
    frame->color_primaries = enc.vctx->color_primaries; frame->color_trc = enc.vctx->color_trc;
    if (enc.t0_ns == AV_NOPTS_VALUE) enc.t0_ns = pts_ns;
    frame->pts = av_rescale_q(pts_ns - enc.t0_ns, AVRational{1, 1000000000}, enc.vctx->time_base);
    frame->pict_type = enc.force_keyframe ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    enc.force_keyframe = false;
    const auto start = std::chrono::steady_clock::now();
    if (enc.stats.video_frames == 0)
        lc::info("VideoToolbox input: native NV12 surface (no host pixel conversion)");
    const int sent = avcodec_send_frame(enc.vctx, frame);
    av_frame_free(&frame);
    if (sent < 0) { error = "VideoToolbox submit: " + av_err(sent); return false; }
    if (!drain(enc, enc.vctx, enc.vst, enc.stats.video_bytes, error)) return false;
    enc.stats.convert_ms.push_back(0);
    enc.stats.copy_ms.push_back(0);
    enc.stats.video_encode_ms.push_back(std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count());
    ++enc.stats.video_frames;
    return true;
}
#endif

#if MUNKICAST_HAVE_FFNVCODEC
bool encoder_video_device(Encoder& enc, int fd, std::uint64_t size, std::uint64_t id,
                          std::uint32_t pitch, std::shared_ptr<const void> owner,
                          std::int64_t pts_ns, std::string& error) {
    if (!encoder_takes_device_frames(enc)) {
        error = "the encoder was not opened for GPU frames";
        return false;
    }
    const auto height = static_cast<std::uint64_t>(enc.vctx->height);
    if (fd < 0 || pitch < static_cast<std::uint32_t>(enc.vctx->width) ||
        size < std::uint64_t{pitch} * height * 3 / 2) {
        error = "invalid GPU frame";
        return false;
    }
    auto* device = reinterpret_cast<AVHWDeviceContext*>(enc.cuda_device->data);
    auto* cuda = static_cast<AVCUDADeviceContext*>(device->hwctx);
    CUcontext ignored = nullptr;
    if (enc.cu->cuCtxPushCurrent(cuda->cuda_ctx) != CUDA_SUCCESS) {
        error = "cannot enter the CUDA context";
        return false;
    }
    auto found = std::ranges::find(enc.imported, id, &Encoder::Imported::id);
    if (found == enc.imported.end()) {
        // CUDA takes ownership of the descriptor it imports, so give it a duplicate.
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC handle{};
        handle.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
        handle.handle.fd = ::dup(fd);
        handle.size = size;
        handle.flags = 1; // CUDA_EXTERNAL_MEMORY_DEDICATED: the export is a dedicated allocation.
        Encoder::Imported entry{id};
        CUDA_EXTERNAL_MEMORY_BUFFER_DESC buffer{};
        buffer.size = size;
        if (handle.handle.fd < 0 ||
            enc.cu->cuImportExternalMemory(&entry.memory, &handle) != CUDA_SUCCESS) {
            if (handle.handle.fd >= 0)
                ::close(handle.handle.fd);
            enc.cu->cuCtxPopCurrent(&ignored);
            error = "CUDA could not import the GPU frame";
            return false;
        }
        if (enc.cu->cuExternalMemoryGetMappedBuffer(&entry.pointer, entry.memory, &buffer) !=
            CUDA_SUCCESS) {
            enc.cu->cuDestroyExternalMemory(entry.memory);
            enc.cu->cuCtxPopCurrent(&ignored);
            error = "CUDA could not map the GPU frame";
            return false;
        }
        // ponytail: the producer keeps at most eight slots; imports for retired ids are freed
        // only when the encoder closes. Resizing a canvas mid-output stops the output anyway.
        enc.imported.push_back(entry);
        found = std::prev(enc.imported.end());
    }
    enc.cu->cuCtxPopCurrent(&ignored);
    if (enc.t0_ns == AV_NOPTS_VALUE)
        enc.t0_ns = pts_ns;

    AVFrame* frame = av_frame_alloc();
    if (!frame) {
        error = "cannot allocate a GPU frame";
        return false;
    }
    frame->format = AV_PIX_FMT_CUDA;
    frame->width = enc.vctx->width;
    frame->height = enc.vctx->height;
    frame->hw_frames_ctx = av_buffer_ref(enc.cuda_frames);
    frame->data[0] = reinterpret_cast<std::uint8_t*>(found->pointer);
    frame->data[1] = frame->data[0] + std::uint64_t{pitch} * height;
    frame->linesize[0] = frame->linesize[1] = static_cast<int>(pitch);
    // NVENC holds a reference to this buffer until it has read the frame; releasing it releases
    // `owner`, which is what returns the slot to the compositor.
    auto* held = new std::shared_ptr<const void>(std::move(owner));
    frame->buf[0] = av_buffer_create(
        nullptr, 0, [](void* opaque, std::uint8_t*) { delete static_cast<std::shared_ptr<const void>*>(opaque); },
        held, 0);
    if (!frame->buf[0] || !frame->hw_frames_ctx) {
        if (!frame->buf[0])
            delete held;
        av_frame_free(&frame);
        error = "cannot wrap the GPU frame";
        return false;
    }
    frame->colorspace = enc.vctx->colorspace;
    frame->color_range = enc.vctx->color_range;
    frame->color_primaries = enc.vctx->color_primaries;
    frame->color_trc = enc.vctx->color_trc;
    frame->pts = av_rescale_q(pts_ns - enc.t0_ns, AVRational{1, 1'000'000'000}, enc.vctx->time_base);
    frame->pict_type = enc.force_keyframe ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    enc.force_keyframe = false;

    const auto t_begin = std::chrono::steady_clock::now();
    const int r = avcodec_send_frame(enc.vctx, frame);
    av_frame_free(&frame);
    if (r < 0) {
        error = std::format("avcodec_send_frame (video): {}", av_err(r));
        return false;
    }
    if (!drain(enc, enc.vctx, enc.vst, enc.stats.video_bytes, error))
        return false;
    enc.stats.video_encode_ms.push_back(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_begin)
            .count());
    ++enc.stats.video_frames;
    return true;
}
#else
bool encoder_video_device(Encoder&, int, std::uint64_t, std::uint64_t, std::uint32_t,
                          std::shared_ptr<const void>, std::int64_t, std::string& error) {
    error = "this build has no CUDA support";
    return false;
}
#endif

const EncoderStats& encoder_stats(Encoder& enc) {
    return enc.stats;
}

void encoder_close(Encoder* enc) {
    if (enc == nullptr)
        return;
    std::string ignored;
    encoder_remove_output(*enc, 0, ignored);
    // A secondary writer owns only its muxer and packet references, but join it
    // before releasing this encoder's streams and the rest of its resources.
    enc->outputs.clear();
#ifdef _WIN32
    enc->native.reset();
#endif
    if (enc->pkt != nullptr)
        av_packet_free(&enc->pkt);
    if (enc->sws != nullptr)
        sws_freeContext(enc->sws);
    if (enc->swr != nullptr)
        swr_free(&enc->swr);
    if (enc->fifo != nullptr)
        av_audio_fifo_free(enc->fifo);
    if (enc->vframe != nullptr)
        av_frame_free(&enc->vframe);
    if (enc->aframe != nullptr)
        av_frame_free(&enc->aframe);
    if (enc->ascratch != nullptr)
        av_frame_free(&enc->ascratch);
    if (enc->vctx != nullptr)
        avcodec_free_context(&enc->vctx);
    // After NVENC is gone: it may still have held mapped imports until its context closed.
#if MUNKICAST_HAVE_FFNVCODEC
    if (enc->cu) {
        auto* device = reinterpret_cast<AVHWDeviceContext*>(enc->cuda_device->data);
        CUcontext previous = nullptr;
        enc->cu->cuCtxPushCurrent(static_cast<AVCUDADeviceContext*>(device->hwctx)->cuda_ctx);
        for (const auto& entry : enc->imported) {
            enc->cu->cuMemFree(entry.pointer); // A mapped buffer is freed before its memory.
            enc->cu->cuDestroyExternalMemory(entry.memory);
        }
        enc->cu->cuCtxPopCurrent(&previous);
        cuda_free_functions(&enc->cu);
    }
#endif
    av_buffer_unref(&enc->cuda_frames);
    av_buffer_unref(&enc->cuda_device);
    if (enc->actx != nullptr)
        avcodec_free_context(&enc->actx);
    if (enc->fmt != nullptr) {
        if (enc->network) {
            avio_closep(&enc->fmt->pb);
        } else if (enc->fmt->pb != nullptr) {
            av_freep(&enc->fmt->pb->buffer);
            avio_context_free(&enc->fmt->pb);
        }
        avformat_free_context(enc->fmt);
    }
    if (enc->file_fd >= 0)
#ifdef _WIN32
        ::_close(enc->file_fd);
#else
        ::close(enc->file_fd);
#endif
    delete enc;
}

} // namespace munkicast::encode
