// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ldoc/document.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#ifdef __APPLE__
struct __CVBuffer;
#endif
#ifdef _WIN32
struct ID3D11Device;

namespace munkicast::capture {
struct D3d11Frame;
}
#endif

namespace munkicast::encode {

/// Which encoder tier was actually used. ADR-0006 specifies a ladder rather than one encoder,
/// because the top rung is not available everywhere and failing to start a show is not an option.
enum class VideoTier {
    None,
    MediaFoundation, ///< Native Windows encoder, negotiated at runtime.
    Vulkan,          ///< h264_vulkan on OUR VkDevice - no interop in the hot path
    Nvenc,           ///< h264_nvenc, software frames (costs an upload)
    X264,            ///< libx264 - the floor, always present
    Vaapi,        ///< Intel and AMD on Linux, on whichever card was named
    VideoToolbox, ///< Apple hardware video encoder, with software fallback disabled
};

const char* tier_name(VideoTier t);

/// What the runtime needs to open an encoder. Deliberately not ldoc::EncoderConfig: that one
/// is what the *document* says, in the operator's terms, and this one is what FFmpeg needs, in
/// the muxer's. `runtime_config` below is the single place the first becomes the second.
struct RuntimeConfig {
    std::string path; ///< file (container from extension), or RTMP/RTMPS URL (FLV)
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    /// Zero uses the output size. The compositor supplies RGBA at the canvas size;
    /// the capture spike supplies BGRA at the output size.
    std::uint32_t source_width = 0;
    std::uint32_t source_height = 0;
    bool source_rgba = false;
    std::int32_t fps_num = 60;
    std::int32_t fps_den = 1;
    std::int64_t bitrate = 12'000'000;
    std::string force_tier; ///< Encoder name from tier_name(); empty = walk the ladder
    std::int32_t keyframe_interval_ms = 2000;
    std::map<std::string, std::string> video_options;
    std::string custom_options;
    std::string rescale_filter = "bilinear";
    /// Which card, as `Gpu::address`, for VAAPI and Media Foundation. Empty leaves it to them:
    /// the first card with a VAAPI encoder, or whatever Windows picks.
    std::string device;
    /// Non-zero: open NVENC on this CUDA device (Vulkan deviceUUID) for encoder_video_device.
    /// Ignored, with CPU input kept, when the tier is not NVENC or no CUDA device matches.
    std::array<std::uint8_t, 16> gpu_uuid{};
#ifdef _WIN32
    /// Optional sharing device, qualified by the compositor at runtime. The encoder retains
    /// its own COM reference; no graphics driver or vendor is assumed.
    ID3D11Device* d3d11_device = nullptr;
#endif

    /// Audio. Zero channels disables the audio stream entirely, which is useful for isolating a
    /// video problem but is NOT the Phase-0 gate - the gate requires synced audio.
    std::uint32_t audio_rate = 48000;
    std::uint32_t audio_channels = 2;
    std::int64_t audio_bitrate = 160'000;
    std::string audio_codec = "aac";
};

struct EncoderStats {
    VideoTier tier = VideoTier::None;
    std::string video_encoder;
    std::string audio_encoder;
    bool hardware = false; ///< Media Foundation hardware negotiation succeeded.
    std::uint64_t video_frames = 0;
    std::uint64_t audio_frames = 0;
    std::uint64_t video_bytes = 0;
    std::uint64_t audio_bytes = 0;
    /// Wall time spent inside avcodec_send_frame/receive_packet, which is the number that says
    /// whether this encoder can hold the show's frame budget.
    std::vector<double> video_encode_ms;
    std::vector<double> convert_ms;
    std::vector<double> copy_ms;
};

struct Encoder;
void encoder_close(Encoder*);

struct EncoderDeleter {
    void operator()(Encoder* p) const { encoder_close(p); }
};

using EncoderPtr = std::unique_ptr<Encoder, EncoderDeleter>;

/// Whether an encoder opens on this computer, in the document's words. `device` as in
/// `RuntimeConfig::device`. Tried exactly as a recording would open it.
[[nodiscard]] bool encoder_opens(const std::string& codec, const std::string& implementation,
                                 const std::string& device = {});

/// Opens the output file and brings up both streams. Walks the encoder ladder unless pinned.
EncoderPtr encoder_open(const RuntimeConfig& cfg, std::string& error);

/// Add a muxer sharing the existing compressed streams; starts on the next keyframe.
/// Destination 0 is the original output. Removing a destination leaves other outputs running.
/// Packet writes run on bounded per-destination queues. Poll active/error for asynchronous
/// failures; removing/finishing drains queued packets and reports write/close failures.
std::optional<std::size_t> encoder_add_output(Encoder& enc, const std::string& path,
                                              std::string& error);
bool encoder_remove_output(Encoder& enc, std::size_t id, std::string& error);
bool encoder_output_active(const Encoder& enc, std::size_t id);
std::string encoder_output_error(const Encoder& enc, std::size_t id);

struct ReplayStats {
    std::uint64_t bytes = 0, duration_ms = 0;
    bool active = false, saving = false;
};

struct ReplayResult {
    std::string path, error;
};

/// Zero seconds disables buffering. Stored packets share this encode with every other output.
bool encoder_set_replay(Encoder& enc, std::uint32_t seconds, std::uint64_t bytes,
                        std::string& error);
ReplayStats encoder_replay_stats(const Encoder& enc);
bool encoder_save_replay(Encoder& enc, const std::string& path, std::string& error);
std::optional<ReplayResult> encoder_poll_replay(Encoder& enc);

/// Submits one BGRA frame, or RGBA when source_rgba is set in RuntimeConfig.
/// `pts_ns` is on the SAME clock as encoder_audio's - see ADR-0017: the
/// muxer does not care which clock, only that there is exactly one.
bool encoder_video(Encoder& enc, const std::uint8_t* bgra, std::size_t stride, std::int64_t pts_ns,
                   std::string& error);

/// Submits interleaved float32 audio. `frames` is sample-frames, not bytes.
bool encoder_audio(Encoder& enc, const float* interleaved, std::uint32_t frames,
                   std::int64_t pts_ns, std::string& error);

/// Flushes encoders and writes the trailer. Fragmented MP4 retains completed fragments on crash.
bool encoder_finish(Encoder& enc, std::string& error);

const EncoderStats& encoder_stats(Encoder& enc);

/// Submits a frame already in the encoder's NV12 layout from host memory, skipping colour
/// conversion. Planes must match the encoder's output size, with positive strides. With `owner`
/// the planes are read in place and kept until the encoder is done; without, they are copied.
bool encoder_video_nv12(Encoder& enc, const std::uint8_t* y, int y_stride, const std::uint8_t* uv,
                        int uv_stride, std::int64_t pts_ns, std::string& error,
                        std::shared_ptr<const void> owner = {});

/// Whether the encoder takes NV12 from host memory, uploading it to its own GPU if it has one.
bool encoder_is_nv12(const Encoder& enc);

/// Whether the encoder accepts native compositor frames (CUDA/NVENC or Metal/VideoToolbox).
bool encoder_takes_device_frames(const Encoder& enc);
#ifdef _WIN32
bool encoder_video_d3d11(Encoder&, std::shared_ptr<const capture::D3d11Frame>, std::int64_t pts_ns,
                         std::string& error);
#endif
#ifdef __APPLE__
/// Submit limited-range NV12 without copying pixels. Holds owner until VideoToolbox is done.
bool encoder_video_apple(Encoder& enc, __CVBuffer* pixels, std::shared_ptr<const void> owner,
                         std::int64_t pts_ns, std::string& error);
#endif

/// Encodes an NV12 frame that never left the GPU: Vulkan memory exported as an opaque fd
/// (`fd`, `size` bytes; luma at 0, chroma at `pitch * height`). CUDA imports it once per `id`
/// and NVENC reads it in place. `owner` is kept until NVENC has read the frame; the producer
/// must not overwrite the memory while it lives. `fd` stays owned by the caller.
bool encoder_video_device(Encoder& enc, int fd, std::uint64_t size, std::uint64_t id,
                          std::uint32_t pitch, std::shared_ptr<const void> owner,
                          std::int64_t pts_ns, std::string& error);

/// FFmpeg's name for what the document calls a codec and an implementation.
[[nodiscard]] std::string ffmpeg_name(const std::string& codec, const std::string& implementation);

/// What the document says, in the terms the muxer needs.
///
/// The one place the two halves meet. `ldoc::Encode` carries what the operator chose -- a
/// codec, an implementation, a bitrate in kbps, an optional rescale -- and this turns it into
/// the pixel sizes, the bits per second and the tier name that `encoder_open` works in. Kept
/// here rather than in ldoc because ldoc knows nothing about FFmpeg and should not start.
///
/// `canvas` supplies the size when the encode has no rescale of its own, and the frame rate
/// always: a rescale changes how big the picture is, never how often it arrives.
[[nodiscard]] RuntimeConfig runtime_config(const ldoc::Encode& encode,
                                           const ldoc::AudioEncode& audio,
                                           const ldoc::Canvas& canvas, std::string path);

} // namespace munkicast::encode
