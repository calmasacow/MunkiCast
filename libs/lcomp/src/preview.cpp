// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lcomp/preview.hpp"

#include "lcore/environment.hpp"
#include "ldoc/json.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <limits>
#include <ranges>
#include <span>
#ifndef _WIN32
#include <spawn.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <utility>

#ifndef _WIN32
extern char** environ;
#endif

namespace lcomp {
namespace {

enum class Kind : std::uint8_t {
    Hello = 1,
    Project = 2,
    Scene = 3,
    Commit = 4,
    Quit = 5,
    Frame = 6,
    Ack = 7,
    Fault = 8,
    Audio = 9,
    Pcm = 10,
    Record = 11,
    RecordState = 12,
    Capture = 13,
    Projector = 14,
    ProjectorState = 15,
};

constexpr std::size_t kMaxDocument = 32u * 1024u * 1024u;

void append_u16(std::vector<std::byte>& out, std::uint16_t v) {
    out.push_back(static_cast<std::byte>(v & 0xffu));
    out.push_back(static_cast<std::byte>((v >> 8) & 0xffu));
}

void append_u32(std::vector<std::byte>& out, std::uint32_t v) {
    for (int shift = 0; shift < 32; shift += 8)
        out.push_back(static_cast<std::byte>((v >> shift) & 0xffu));
}

void append_u64(std::vector<std::byte>& out, std::uint64_t v) {
    for (int shift = 0; shift < 64; shift += 8)
        out.push_back(static_cast<std::byte>((v >> shift) & 0xffu));
}

[[nodiscard]] bool take_u16(std::span<const std::byte> in, std::size_t& at, std::uint16_t& v) {
    if (at + 2 > in.size())
        return false;
    v = static_cast<std::uint16_t>(std::to_integer<unsigned>(in[at]) |
                                   (std::to_integer<unsigned>(in[at + 1]) << 8));
    at += 2;
    return true;
}

[[nodiscard]] bool take_u32(std::span<const std::byte> in, std::size_t& at, std::uint32_t& v) {
    if (at + 4 > in.size())
        return false;
    v = 0;
    for (int shift = 0; shift < 32; shift += 8)
        v |= static_cast<std::uint32_t>(std::to_integer<unsigned>(in[at++])) << shift;
    return true;
}

[[nodiscard]] bool take_u64(std::span<const std::byte> in, std::size_t& at, std::uint64_t& v) {
    if (at + 8 > in.size()) return false;
    v = 0;
    for (int shift = 0; shift < 64; shift += 8)
        v |= static_cast<std::uint64_t>(std::to_integer<unsigned>(in[at++])) << shift;
    return true;
}

[[nodiscard]] std::expected<std::string, std::string> read_memfd(const lipc::Resource& fd,
                                                                 std::uint32_t claimed) {
    if (!fd.valid())
        return std::unexpected(std::string{"the document arrived without its buffer"});
    if (claimed > kMaxDocument)
        return std::unexpected(std::string{"a document larger than 32MB was refused"});
    if (claimed == 0)
        return std::string{};
    auto mapped = lipc::map_memory(fd, claimed, false);
    if (!mapped)
        return std::unexpected(mapped.error());
    std::string text{static_cast<const char*>(*mapped), claimed};
    lipc::unmap_memory(*mapped, claimed);
    return text;
}

[[nodiscard]] std::expected<lipc::Resource, std::string> memfd_containing(const char* name,
                                                                          std::string_view bytes) {
    const std::size_t n = bytes.empty() ? 1 : bytes.size();
    auto fd = lipc::make_shared_memory(name, n);
    if (!fd)
        return std::unexpected(fd.error());
    if (bytes.empty())
        return std::move(*fd);
    auto view = lipc::map_memory(*fd, bytes.size(), true);
    if (!view)
        return std::unexpected(view.error());
    std::memcpy(*view, bytes.data(), bytes.size());
    lipc::unmap_memory(*view, bytes.size());
    return std::move(*fd);
}

[[nodiscard]] const lipc::Resource* only_fd(const lipc::Message& message) {
    return message.fds.size() == 1 ? &message.fds.front() : nullptr;
}

struct Assembly {
    std::optional<ldoc::Project> project;
    std::string error;

    void reset() {
        project.reset();
        error.clear();
    }
};

[[nodiscard]] std::expected<void, std::string> send_fault(lipc::Channel& channel,
                                                          std::string_view text) {
    std::vector<std::byte> payload;
    payload.push_back(static_cast<std::byte>(Kind::Fault));
    const std::size_t take = std::min(text.size(), std::size_t{1024});
    payload.reserve(1 + take);
    for (std::size_t i = 0; i < take; ++i)
        payload.push_back(static_cast<std::byte>(text[i]));
    return channel.send(payload);
}

[[nodiscard]] std::expected<void, std::string> send_ack(lipc::Channel& channel) {
    const std::byte payload[] = {static_cast<std::byte>(Kind::Ack)};
    return channel.send(payload);
}

struct Slot {
    lipc::Resource fd;
    std::shared_ptr<void> view;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::uint32_t stride = 0;
    std::uint8_t yuv = 0;
    bool immutable = false;
};

[[nodiscard]] std::expected<void, std::string>
send_frame(lipc::Channel& channel, const ldoc::Id& canvas, const Picture& picture,
           std::vector<std::pair<ldoc::Id, Slot>>& slots) {
    const std::string id = canvas.to_string();
    if (id.size() != lc::kUlidLength)
        return std::unexpected(std::string{"a canvas id was not 26 characters"});

    const auto rows = static_cast<std::size_t>(std::max(0, picture.height));
    const auto size =
        static_cast<std::size_t>(picture.stride) * rows * (picture.yuv >= 2 ? 3 : 2) / 2;
    const bool borrowed = picture.borrowed && picture.owner;
    const bool immutable = borrowed && picture.seal_transport;
    const bool have_pixels =
        picture.stride > 0 && picture.read_from() &&
        (picture.borrowed != nullptr || picture.pixels.size() == size);
    const std::span<const std::uint8_t> pixels{picture.read_from(), have_pixels ? size : 0};

    bool fresh = false;
    Slot* slot = nullptr;
    if (have_pixels) {
        for (auto& [key, existing] : slots) {
            if (key == canvas) {
                slot = &existing;
                break;
            }
        }
        if (immutable || slot == nullptr || slot->immutable || !slot->view ||
            slot->width != picture.width || slot->height != picture.height ||
            slot->stride != picture.stride || slot->yuv != picture.yuv) {
            const std::string name = "preview-" + id;
            auto created = lipc::make_shared_memory(name.c_str(), pixels.size());
            if (!created)
                return std::unexpected(created.error());
            if (slot == nullptr) {
                slots.push_back({canvas, Slot{}});
                slot = &slots.back().second;
            }
            slot->view.reset();
            slot->fd = std::move(*created);
            auto view = lipc::map_memory(slot->fd, pixels.size(), true);
            if (!view)
                return std::unexpected(view.error());
            slot->view = std::shared_ptr<void>(*view, [size = pixels.size()](void* pointer) {
                lipc::unmap_memory(pointer, size);
            });
            slot->width = picture.width;
            slot->height = picture.height;
            slot->stride = picture.stride;
            slot->yuv = picture.yuv;
            slot->immutable = immutable;
            fresh = true;
        }
        // Mutable previews reuse their mapping as well as their allocation. Remapping every
        // tick puts thousands of shared-page faults back on the output clock on Windows.
        std::memcpy(slot->view.get(), pixels.data(), pixels.size());
        if (immutable) {
            // No writable view may survive sealing an immutable worker frame.
            slot->view.reset();
            if (auto sealed = lipc::seal_memory(slot->fd); !sealed)
                return std::unexpected(sealed.error());
        }
    }

    std::vector<std::byte> payload;
    payload.reserve(1 + lc::kUlidLength + 4 + 4 + 4 + 1 + 1 + 4 + 8 + 8 + 4 + 4);
    payload.push_back(static_cast<std::byte>(Kind::Frame));
    for (char c : id)
        payload.push_back(static_cast<std::byte>(c));
    const auto wire_w =
        picture.width > 0 ? static_cast<std::uint32_t>(picture.width) : std::uint32_t{0};
    const auto wire_h =
        picture.height > 0 ? static_cast<std::uint32_t>(picture.height) : std::uint32_t{0};
    append_u32(payload, wire_w);
    append_u32(payload, wire_h);
    append_u32(payload, have_pixels ? picture.stride : 0u);
    payload.push_back(static_cast<std::byte>(picture.status));
    // After the status, before the counters: the format the pixels are in. A reader that does not
    // know the value refuses the frame, which is the whole reason it is sent rather than inferred
    // -- 16-bit pixels read as 8-bit ones would be a plausible-looking wrong picture.
    payload.push_back(static_cast<std::byte>(picture.format));
    payload.push_back(static_cast<std::byte>(picture.yuv));
    payload.push_back(static_cast<std::byte>(picture.yuv_matrix));
    append_u32(payload, static_cast<std::uint32_t>(picture.gaps.size()));
    append_u64(payload, picture.render_ns);
    append_u64(payload, picture.rendered_frames);
    append_u64(payload, picture.render_lag_frames);
    append_u32(payload, picture.fps_num);
    append_u32(payload, picture.fps_den);

    if (fresh) {
        const lipc::NativeResource raw = slot->fd.get();
        return channel.send(payload, std::span<const lipc::NativeResource>(&raw, 1));
    }
    return channel.send(payload);
}

} // namespace

bool send_would_block(const std::string& error) {
    return error.find("temporarily unavailable") != std::string::npos ||
           error.find("would block") != std::string::npos;
}

PreviewLink::PreviewLink(lipc::Channel channel, bool borrow_immutable)
    : channel_(std::move(channel)), borrow_immutable_(borrow_immutable) {}

PreviewLink::~PreviewLink() = default;

std::expected<void, std::string> PreviewLink::take_hello(int timeout_ms) {
    auto event = receive(timeout_ms);
    if (!event)
        return std::unexpected(event.error());
    if (!event->has_value())
        return std::unexpected(std::string{"the renderer did not say hello"});
    if ((*event)->kind == PreviewEvent::Kind::PeerGone)
        return std::unexpected(std::string{"the renderer exited before saying hello"});
    if ((*event)->kind == PreviewEvent::Kind::Fault)
        return std::unexpected((*event)->fault);
    if ((*event)->kind != PreviewEvent::Kind::Hello)
        return std::unexpected(
            std::string{"the renderer spoke first with something other than hello"});
    return {};
}

std::expected<void, std::string> PreviewLink::send_project(const ldoc::Project& project,
                                                           std::uint32_t max_edge) {
    // Serialise once. The length in the message has to be the length of the bytes in the
    // memfd, and a second call would be a second document the two could disagree about.
    const std::string project_bytes = ldoc::project_to_json(project);
    if (project_bytes.size() > std::numeric_limits<std::uint32_t>::max())
        return std::unexpected(std::string{"the project file does not fit in a length"});
    auto project_fd = memfd_containing("doc-project", project_bytes);
    if (!project_fd)
        return std::unexpected(project_fd.error());

    struct SceneBuffer {
        std::string bytes;
        lipc::Resource fd;
    };

    std::vector<SceneBuffer> scenes;
    scenes.reserve(project.scenes.size());
    for (const ldoc::Scene& scene : project.scenes) {
        SceneBuffer buffer;
        buffer.bytes = ldoc::scene_to_json(scene);
        if (buffer.bytes.size() > std::numeric_limits<std::uint32_t>::max())
            return std::unexpected(std::string{"a scene file does not fit in a length"});
        auto fd = memfd_containing("doc-scene", buffer.bytes);
        if (!fd)
            return std::unexpected(fd.error());
        buffer.fd = std::move(*fd);
        scenes.push_back(std::move(buffer));
    }

    const auto send_doc = [this](Kind kind, std::uint32_t length, const lipc::Resource& fd) {
        std::vector<std::byte> payload;
        payload.push_back(static_cast<std::byte>(kind));
        append_u32(payload, length);
        const lipc::NativeResource raw = fd.get();
        return channel_.send(payload, std::span<const lipc::NativeResource>(&raw, 1));
    };

    if (auto sent =
            send_doc(Kind::Project, static_cast<std::uint32_t>(project_bytes.size()), *project_fd);
        !sent)
        return sent;
    for (const SceneBuffer& scene : scenes) {
        if (auto sent =
                send_doc(Kind::Scene, static_cast<std::uint32_t>(scene.bytes.size()), scene.fd);
            !sent)
            return sent;
    }
    return refresh(max_edge);
}

std::expected<void, std::string> PreviewLink::refresh(std::uint32_t max_edge) {
    if (max_edge > static_cast<std::uint32_t>(kMaxPreviewEdge))
        return std::unexpected("preview edge exceeds limit");
    std::vector<std::byte> commit{static_cast<std::byte>(Kind::Commit)};
    append_u32(commit, max_edge);
    return channel_.send(commit);
}

std::expected<void, std::string> PreviewLink::send_record(const RecordRequest& request) {
    if (request.start && request.encode.is_nil())
        return std::unexpected(std::string{"a recording needs an encode"});
    // A path long enough to be a problem is a bug on the way in, not something to truncate.
    if (request.path.size() > 32768)
        return std::unexpected(std::string{"that path is too long to record to"});
    std::vector<std::byte> payload{static_cast<std::byte>(Kind::Record)};
    payload.push_back(static_cast<std::byte>((request.start ? 1 : 0) | (static_cast<unsigned>(request.operation) << 1)));
    for (char c : request.encode.to_string())
        payload.push_back(static_cast<std::byte>(c));
    for (char c : request.output.to_string())
        payload.push_back(static_cast<std::byte>(c));
    for (char c : request.path)
        payload.push_back(static_cast<std::byte>(c));
    return channel_.send(payload);
}

std::expected<void, std::string> PreviewLink::send_projector(const std::string& request) {
    if (request.empty() || request.size() > 4096)
        return std::unexpected(std::string{"invalid projector request size"});
    std::vector<std::byte> payload{static_cast<std::byte>(Kind::Projector)};
    for (char c : request)
        payload.push_back(static_cast<std::byte>(c));
    return channel_.send(payload);
}

void PreviewLink::quit() {
    if (!channel_.valid())
        return;
    const std::byte payload[] = {static_cast<std::byte>(Kind::Quit)};
    (void)channel_.send(payload);
}

std::expected<std::optional<PreviewEvent>, std::string> PreviewLink::poll() {
    auto message = channel_.receive();
    if (!message) {
        if (message.error() == lipc::Empty::WouldBlock)
            return std::optional<PreviewEvent>{};
        PreviewEvent gone;
        gone.kind = PreviewEvent::Kind::PeerGone;
        return gone;
    }
    return decode(std::move(*message));
}

std::expected<std::optional<PreviewEvent>, std::string> PreviewLink::receive(int timeout_ms) {
    auto ready = channel_.wait(timeout_ms);
    if (!ready)
        return std::unexpected(ready.error());
    if (!*ready)
        return std::optional<PreviewEvent>{};
    return poll();
}

std::expected<PreviewEvent, std::string> PreviewLink::decode(lipc::Message message) {
    if (message.payload.empty())
        return std::unexpected(std::string{"the renderer sent an empty message"});
    const auto kind = static_cast<Kind>(std::to_integer<unsigned>(message.payload[0]));
    const std::span<const std::byte> payload = message.payload;

    if (kind == Kind::ProjectorState) {
        if (payload.size() > 16385)
            return std::unexpected(std::string{"invalid projector status size"});
        PreviewEvent event;
        event.kind = PreviewEvent::Kind::Projector;
        event.projector.assign(reinterpret_cast<const char*>(payload.data() + 1),
                               payload.size() - 1);
        return event;
    }
    if (kind == Kind::Ack) {
        PreviewEvent event;
        event.kind = PreviewEvent::Kind::Ack;
        return event;
    }
    if (kind == Kind::Fault) {
        PreviewEvent event;
        event.kind = PreviewEvent::Kind::Fault;
        event.fault.assign(reinterpret_cast<const char*>(payload.data() + 1), payload.size() - 1);
        return event;
    }
    if (kind == Kind::Hello) {
        std::size_t at = 1;
        std::uint16_t version = 0;
        if (!take_u16(payload, at, version))
            return std::unexpected(std::string{"the hello was cut short"});
        if (version != kPreviewProtocol)
            return std::unexpected(
                std::format("the renderer speaks preview protocol {}, and this build speaks {}",
                            version, kPreviewProtocol));
        PreviewEvent event;
        event.kind = PreviewEvent::Kind::Hello;
        return event;
    }
    if (kind == Kind::RecordState) {
        if (payload.size() < 47 + lc::kUlidLength + 8)
            return std::unexpected(std::string{"a recording state was cut short"});
        PreviewEvent event;
        event.kind = PreviewEvent::Kind::Record;
        event.record.running = std::to_integer<unsigned>(payload[1]) != 0;
        std::size_t at = 2;
        if (!take_u64(payload, at, event.record.frames) ||
            !take_u64(payload, at, event.record.missed) ||
            !take_u64(payload, at, event.record.encode_lag))
            return std::unexpected(std::string{"recording counters were cut short"});
        const auto flags = std::to_integer<unsigned>(payload[at++]);
        if (flags > 31) return std::unexpected(std::string{"invalid output state flags"});
        event.record.recording = (flags & 1) != 0;
        event.record.streaming = (flags & 2) != 0;
        event.record.control_reply = (flags & 4) != 0;
        event.record.replay = (flags & 8) != 0;
        event.record.replay_saving = (flags & 16) != 0;
        std::uint32_t path_size = 0;
        if (!take_u64(payload, at, event.record.replay_bytes) ||
            !take_u64(payload, at, event.record.replay_duration_ms) ||
            !take_u32(payload, at, path_size) || path_size > 32768 || path_size > payload.size() - at)
            return std::unexpected(std::string{"invalid replay state"});
        event.record.clip_path.assign(reinterpret_cast<const char*>(payload.data() + at), path_size);
        at += path_size;
        if (payload.size() - at < lc::kUlidLength + 8)
            return std::unexpected(std::string{"a recording state carried no destination"});
        const std::string id{reinterpret_cast<const char*>(payload.data() + at), lc::kUlidLength};
        at += lc::kUlidLength;
        // A nil id is how "nothing is running" is said, and parse rejects it, so it is not an
        // error here -- only an unparseable non-nil id is.
        if (const auto parsed = ldoc::Id::parse(id); parsed)
            event.record.output = *parsed;
        else if (id != ldoc::Id::nil().to_string())
            return std::unexpected(std::string{"a recording state carried an invalid destination"});
        if (!take_u64(payload, at, event.record.bytes))
            return std::unexpected(std::string{"a recording state carried no byte count"});
        if (at >= payload.size())
            return std::unexpected(std::string{"a recording state carried no destination count"});
        for (auto left = std::to_integer<unsigned>(payload[at++]); left; --left) {
            RecordState::Running running;
            if (payload.size() - at < lc::kUlidLength)
                return std::unexpected(std::string{"a recording state cut a destination short"});
            if (const auto parsed = ldoc::Id::parse(std::string_view(
                    reinterpret_cast<const char*>(payload.data() + at), lc::kUlidLength)))
                running.output = *parsed;
            at += lc::kUlidLength;
            for (auto* value : {&running.frames, &running.missed, &running.encode_lag, &running.bytes})
                if (!take_u64(payload, at, *value))
                    return std::unexpected(std::string{"a recording state cut a destination short"});
            event.record.outputs.push_back(running);
        }
        event.record.error.assign(reinterpret_cast<const char*>(payload.data() + at),
                                  payload.size() - at);
        return event;
    }
    if (kind == Kind::Pcm) {
        if (payload.size() < 27 || (payload.size() - 27) % 8 || payload.size() > 38427)
            return std::unexpected(std::string{"invalid PCM packet size"});
        const auto id = ldoc::Id::parse(std::string_view(reinterpret_cast<const char*>(payload.data() + 1), 26));
        if (!id) return std::unexpected(std::string{"invalid PCM source"});
        PreviewEvent event;
        event.kind = PreviewEvent::Kind::Pcm;
        event.pcm.source = *id;
        for (std::size_t at = 27; at < payload.size();) {
            std::uint32_t bits = 0;
            if (!take_u32(payload, at, bits)) return std::unexpected(std::string{"truncated PCM"});
            const auto sample = std::bit_cast<float>(bits);
            if (!std::isfinite(sample)) return std::unexpected(std::string{"non-finite PCM"});
            event.pcm.samples.push_back(sample);
        }
        return event;
    }
    if (kind == Kind::Capture) {
        PreviewEvent event;
        event.kind = PreviewEvent::Kind::Capture;
        std::size_t at = 1;
        std::uint32_t count = 0;
        if (!take_u32(payload, at, count) || count > 1024)
            return std::unexpected(std::string{"invalid capture count"});
        for (std::uint32_t i = 0; i < count; ++i) {
            if (payload.size() - at < 26)
                return std::unexpected(std::string{"truncated capture source"});
            auto id = ldoc::Id::parse(std::string_view(
                reinterpret_cast<const char*>(payload.data() + at), 26));
            at += 26;
            CaptureState state;
            std::uint16_t length = 0;
            if (!id || !take_u32(payload, at, state.negotiated) ||
                !take_u32(payload, at, state.received) || !take_u16(payload, at, length) ||
                length > 1024 || payload.size() - at < length)
                return std::unexpected(std::string{"invalid capture state"});
            state.source = *id;
            state.error.assign(reinterpret_cast<const char*>(payload.data() + at), length);
            at += length;
            event.capture.push_back(std::move(state));
        }
        if (at != payload.size()) return std::unexpected(std::string{"trailing capture data"});
        return event;
    }
    if (kind == Kind::Audio) {
        PreviewEvent event;
        event.kind = PreviewEvent::Kind::Audio;
        std::size_t at = 1;
        std::uint32_t count = 0;
        if (!take_u32(payload, at, count) || count > 1024 || payload.size() != 5 + count * 35)
            return std::unexpected(std::string{"invalid audio meter packet"});
        for (std::uint32_t i = 0; i < count; ++i) {
            auto id = ldoc::Id::parse(std::string_view(reinterpret_cast<const char*>(payload.data() + at), 26));
            if (!id) return std::unexpected(std::string{"invalid audio meter node"});
            at += 26;
            std::uint32_t left = 0, right = 0;
            if (!take_u32(payload, at, left) || !take_u32(payload, at, right) || left > 1000000 || right > 1000000)
                return std::unexpected(std::string{"invalid audio meter level"});
            const auto available = std::to_integer<unsigned>(payload[at++]);
            if (available > 1) return std::unexpected(std::string{"invalid audio meter status"});
            event.audio.push_back({*id, static_cast<float>(left) / 1000000.0f,
                static_cast<float>(right) / 1000000.0f, available != 0});
        }
        return event;
    }
    if (kind != Kind::Frame)
        return std::unexpected(std::string{"the renderer sent a message this build does not know"});

    std::size_t at = 1;
    if (at + lc::kUlidLength > payload.size())
        return std::unexpected(std::string{"a frame arrived without its canvas"});
    const std::string id{reinterpret_cast<const char*>(payload.data() + at), lc::kUlidLength};
    at += lc::kUlidLength;
    const auto canvas = ldoc::Id::parse(id);
    if (!canvas)
        return std::unexpected(std::string{"a frame named a canvas that is not an id"});

    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;
    if (!take_u32(payload, at, width) || !take_u32(payload, at, height) ||
        !take_u32(payload, at, stride))
        return std::unexpected(std::string{"a frame's size was cut short"});
    if (at >= payload.size())
        return std::unexpected(std::string{"a frame arrived without its status"});
    const auto status_byte = std::to_integer<unsigned>(payload[at++]);
    if (status_byte > static_cast<unsigned>(PictureStatus::Unsupported))
        return std::unexpected(
            std::string{"a frame arrived with a status this build does not know"});
    if (at >= payload.size())
        return std::unexpected(std::string{"a frame arrived without its pixel format"});
    const auto format_byte = std::to_integer<unsigned>(payload[at++]);
    if (format_byte > static_cast<unsigned>(PixelFormat::Rgba16))
        return std::unexpected(
            std::string{"a frame arrived in a pixel format this build does not know"});
    const auto format = static_cast<PixelFormat>(format_byte);
    if (at + 2 > payload.size())
        return std::unexpected(std::string{"a frame arrived without YUV metadata"});
    const auto yuv = std::to_integer<unsigned>(payload[at++]);
    const auto matrix = std::to_integer<unsigned>(payload[at++]);
    if ((yuv && !borrow_immutable_) || yuv > 3 || matrix > 3 ||
        (yuv && (format != PixelFormat::Rgba8 || width % 2 || height % 2 ||
                 stride != width * (yuv == 1 ? 2u : 1u))))
        return std::unexpected(std::string{"invalid packed YUV frame metadata"});
    std::uint32_t gaps = 0;
    if (!take_u32(payload, at, gaps))
        return std::unexpected(std::string{"a frame's gap count was cut short"});
    PreviewEvent event;
    std::uint64_t render_ns = 0, rendered_frames = 0, render_lag_frames = 0;
    std::uint32_t fps_num = 0, fps_den = 0;
    if (!take_u64(payload, at, render_ns) || !take_u64(payload, at, rendered_frames) ||
        !take_u64(payload, at, render_lag_frames) ||
        !take_u32(payload, at, fps_num) || !take_u32(payload, at, fps_den) ||
        at != payload.size())
        return std::unexpected(std::string{"a frame's render statistics were cut short or malformed"});
    if (width > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) ||
        height > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
        return std::unexpected(std::string{"a frame's dimension does not fit"});

    event.kind = PreviewEvent::Kind::Frame;
    event.frame.canvas = *canvas;
    event.frame.width = static_cast<std::int32_t>(width);
    event.frame.height = static_cast<std::int32_t>(height);
    event.frame.stride = stride;
    event.frame.format = format;
    event.frame.yuv = static_cast<std::uint8_t>(yuv);
    event.frame.yuv_matrix = static_cast<std::uint8_t>(matrix);
    event.frame.status = static_cast<PictureStatus>(status_byte);
    event.frame.gaps = gaps;
    event.frame.render_ns = render_ns;
    event.frame.rendered_frames = rendered_frames;
    event.frame.render_lag_frames = render_lag_frames;
    event.frame.fps_num = fps_num;
    event.frame.fps_den = fps_den;

    if (stride == 0 || width == 0 || height == 0)
        return event;

    if (width > static_cast<std::uint32_t>(kMaxPreviewEdge) ||
        height > static_cast<std::uint32_t>(kMaxPreviewEdge))
        return std::unexpected(std::string{"a frame is larger than this preview will map"});
    // The stride rule is per-format now, not a constant 4 bytes: a 16-bit frame needs twice the
    // row, and checking it against 4 would accept a row half the size it must be.
    if ((!yuv && stride < width * bytes_per_pixel(format)) ||
        height > (std::numeric_limits<std::size_t>::max() / stride))
        return std::unexpected(std::string{"a frame's stride does not fit its width"});
    const std::size_t need = static_cast<std::size_t>(stride) * height * (yuv >= 2 ? 3 : 2) / 2;
    if (borrow_immutable_ && need > 128ull * 1024 * 1024)
        return std::unexpected(std::string{"worker frame exceeds image budget"});

    Mapping* mapping = nullptr;
    for (auto& [key, existing] : mappings_) {
        if (key == id) {
            mapping = &existing;
            break;
        }
    }
    if (!message.fds.empty()) {
        if (message.fds.size() != 1)
            return std::unexpected(std::string{"a frame carried more than one buffer"});
        Mapping fresh;
        fresh.fd = std::move(message.fds.front());
        const bool borrow = borrow_immutable_ && lipc::memory_is_immutable(fresh.fd);
        auto view = lipc::map_memory(fresh.fd, need, false, borrow);
        if (!view)
            return std::unexpected(view.error());
        fresh.view = *view;
        fresh.bytes = need;
        if (borrow) {
            auto lease = std::make_shared<Mapping>(std::move(fresh));
            event.frame.mapped = {static_cast<const std::uint8_t*>(lease->view), need};
            event.frame.storage = std::move(lease);
            return event;
        }
        if (mapping == nullptr) {
            mappings_.push_back({id, std::move(fresh)});
            mapping = &mappings_.back().second;
        } else {
            *mapping = std::move(fresh);
        }
    }
    if (mapping == nullptr || mapping->view == nullptr || mapping->bytes < need)
        return std::unexpected(std::string{"a frame arrived before its buffer"});

    event.frame.pixels.resize(need);
    std::memcpy(event.frame.pixels.data(), mapping->view, need);
    return event;
}

std::expected<void, std::string> serve_preview(lipc::Channel channel, FrameSource frames,
                                               FramesDone done, FramesFresh fresh,
                                               CanvasRenderer render, AudioMeters audio,
                                               AudioPcm pcm, RecordHooks record,
                                               std::function<std::vector<CaptureState>()> capture,
                                               ProjectorHooks projectors) {
    std::vector<std::byte> hello{static_cast<std::byte>(Kind::Hello)};
    append_u16(hello, kPreviewProtocol);
    if (auto sent = channel.send(hello); !sent)
        return sent;

    Assembly assembly;
    std::optional<ldoc::Project> project;
    bool assembling = false, document_changed = true, preview_pending = false;
    std::uint32_t preview_edge = 0;

    /// Exact rational output clock: avoids cumulative nanosecond truncation drift across
    /// arbitrarily long shows (e.g. 60/1 or 60000/1001 fps).
    struct RationalClock {
        std::int64_t num = 0;
        std::int64_t den = 1;
        std::chrono::steady_clock::time_point origin{};
        std::int64_t slot = 0;

        [[nodiscard]] std::chrono::steady_clock::time_point at(std::int64_t s) const {
            const std::int64_t whole_sec = (s / num) * den;
            const std::int64_t rem = s % num;
            const std::int64_t rem_num = rem * den;
            const std::int64_t extra_sec = rem_num / num;
            const std::int64_t frac_ns = ((rem_num % num) * 1'000'000'000LL) / num;
            return origin + std::chrono::seconds(whole_sec + extra_sec) +
                   std::chrono::nanoseconds(frac_ns);
        }
        [[nodiscard]] std::chrono::steady_clock::time_point next() const { return at(slot); }
        [[nodiscard]] std::chrono::nanoseconds nominal_period() const {
            return std::chrono::nanoseconds(
                std::max<std::int64_t>(1, 1'000'000'000LL * den / num));
        }
        [[nodiscard]] std::int64_t advance_to(std::chrono::steady_clock::time_point now) {
            if (at(slot + 1) > now)
                return 0;
            const auto elapsed_ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(now - origin).count();
            auto target = slot;
            if (elapsed_ns > 0) {
                const std::int64_t secs = elapsed_ns / 1'000'000'000LL;
                const std::int64_t nsecs = elapsed_ns % 1'000'000'000LL;
                target = (secs * num) / den +
                         static_cast<std::int64_t>(
                             (static_cast<long double>(nsecs) * static_cast<long double>(num)) /
                             (1'000'000'000.0L * static_cast<long double>(den)));
            }
            while (at(target + 1) <= now)
                ++target;
            while (target > slot && at(target) > now)
                --target;
            const auto skipped = target - slot;
            slot = target;
            return skipped;
        }
    };

    std::optional<RationalClock> output_clock;
    std::optional<RecordState> latest_record;
    std::vector<std::pair<ldoc::Id, Slot>> slots;
    std::vector<std::pair<ldoc::Id, std::chrono::steady_clock::time_point>> display_deadlines;

    struct RenderStats {
        std::uint64_t ns = 0, frames = 0, missed = 0;
    };

    std::vector<std::pair<ldoc::Id, RenderStats>> stats;
    std::vector<std::pair<ldoc::Id, Picture>> output_pictures;
    double cycle_ms = 0, prepare_ms = 0, render_ms = 0, encode_ms = 0, publish_ms = 0;
    auto cycle_finished = std::chrono::steady_clock::now();

    const auto send_record_state = [&](const RecordState& state) {
        std::vector<std::byte> reply{static_cast<std::byte>(Kind::RecordState),
                                     static_cast<std::byte>(state.running ? 1 : 0)};
        append_u64(reply, state.frames);
        append_u64(reply, state.missed);
        append_u64(reply, state.encode_lag);
        reply.push_back(static_cast<std::byte>((state.recording ? 1 : 0) |
            (state.streaming ? 2 : 0) | (state.control_reply ? 4 : 0) |
            (state.replay ? 8 : 0) | (state.replay_saving ? 16 : 0)));
        append_u64(reply, state.replay_bytes);
        append_u64(reply, state.replay_duration_ms);
        append_u32(reply, static_cast<std::uint32_t>(state.clip_path.size()));
        for (char c : state.clip_path) reply.push_back(static_cast<std::byte>(c));
        for (char c : state.output.to_string()) reply.push_back(static_cast<std::byte>(c));
        append_u64(reply, state.bytes);
        const auto outputs = std::min<std::size_t>(state.outputs.size(), 255);
        reply.push_back(static_cast<std::byte>(outputs));
        for (const auto& o : std::span(state.outputs).first(outputs)) {
            for (char c : o.output.to_string()) reply.push_back(static_cast<std::byte>(c));
            for (const auto value : {o.frames, o.missed, o.encode_lag, o.bytes})
                append_u64(reply, value);
        }
        for (char c : state.error)
            reply.push_back(static_cast<std::byte>(c));
        return channel.send(reply);
    };

    const auto send_projector_state = [&](const std::string& json) {
        if (json.size() > 16384)
            return std::expected<void, std::string>{std::unexpected("projector status too large")};
        std::vector<std::byte> packet{static_cast<std::byte>(Kind::ProjectorState)};
        for (char c : json)
            packet.push_back(static_cast<std::byte>(c));
        return channel.send(packet);
    };

    const auto render_cycle = [&](bool publish, std::chrono::steady_clock::time_point frame_time,
                                  bool deliver_output) -> std::expected<void, std::string> {
        const auto cycle_started = std::chrono::steady_clock::now();
        render_ms = encode_ms = publish_ms = 0;
        if (publish && pcm) {
            const auto block = pcm();
            if (!block.samples.empty()) {
                if (block.samples.size() > 9600 || block.samples.size() % 2)
                    return std::unexpected(std::string{"invalid outgoing PCM block"});
                std::vector<std::byte> packet{static_cast<std::byte>(Kind::Pcm)};
                for (char c : block.source.to_string())
                    packet.push_back(static_cast<std::byte>(c));
                for (float sample : block.samples)
                    append_u32(packet,
                               std::bit_cast<std::uint32_t>(std::isfinite(sample) ? sample : 0));
                if (auto sent = channel.send(packet); !sent)
                    return sent;
            }
        }
        if (publish && capture) {
            const auto states = capture();
            if (states.size() > 1024)
                return std::unexpected(std::string{"too many capture sources"});
            std::vector<std::byte> packet{static_cast<std::byte>(Kind::Capture)};
            append_u32(packet, static_cast<std::uint32_t>(states.size()));
            for (const auto& state : states) {
                for (char c : state.source.to_string())
                    packet.push_back(static_cast<std::byte>(c));
                append_u32(packet, state.negotiated);
                append_u32(packet, state.received);
                const auto error = state.error.substr(0, 1024);
                append_u16(packet, static_cast<std::uint16_t>(error.size()));
                for (char c : error)
                    packet.push_back(static_cast<std::byte>(c));
            }
            if (auto sent = channel.send(packet); !sent)
                return sent;
        }
        if (audio) {
            const auto levels = audio(*project);
            if (publish) {
                if (levels.size() > 1024)
                    return std::unexpected(std::string{"too many audio meters"});
                std::vector<std::byte> meters{static_cast<std::byte>(Kind::Audio)};
                append_u32(meters, static_cast<std::uint32_t>(levels.size()));
                for (const auto& level : levels) {
                    const auto id = level.node.to_string();
                    for (char c : id)
                        meters.push_back(static_cast<std::byte>(c));
                    for (float peak : {level.left, level.right})
                        append_u32(meters, std::isfinite(peak)
                                               ? static_cast<std::uint32_t>(
                                                     std::clamp(peak, 0.0f, 1.0f) * 1000000.0f)
                                               : 0);
                    meters.push_back(static_cast<std::byte>(level.available));
                }
                if (auto sent = channel.send(meters); !sent)
                    return sent;
            }
        }

        // A commit with no document change behind it and no new captured frame would
        // composite to exactly the picture already on screen. The UI republishes at the
        // canvas rate, which is faster than a 30 Hz screen produces, so skipping here is
        // what stops a full scale and blit per duplicate. A document change always draws:
        // the project may have moved something even if no frame arrived.
        //
        // A recording is the exception: a file whose frames stop arriving when the
        // picture holds still is a file that plays back at the wrong speed.
        const bool recording =
            deliver_output && record.wants &&
            std::ranges::any_of(project->canvases,
                                [&record](const ldoc::Canvas& c) { return record.wants(c.id); });
        if (!recording && !document_changed && fresh && !fresh()) {
            return publish ? send_ack(channel) : std::expected<void, std::string>{};
        }
        document_changed = false;
        prepare_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                               cycle_started)
                         .count();
        std::erase_if(output_pictures, [&](const auto& entry) {
            return !record.wants || !record.wants(entry.first);
        });
        for (const ldoc::Canvas& canvas : project->canvases) {
            const auto started = std::chrono::steady_clock::now();
            const bool wants_output =
                deliver_output && record.wants && record.frame && record.wants(canvas.id);
            bool wants_display = projectors.wants && projectors.wants(canvas.id);
            if (wants_display && output_clock && record.wants && record.wants(canvas.id)) {
                // A recorded Program projector taps exactly the encoder's composition, even
                // when another canvas/projector has a faster independent clock.
                wants_display = wants_output;
            } else if (wants_display && canvas.fps.valid()) {
                auto deadline = std::ranges::find(
                    display_deadlines, canvas.id,
                    &std::pair<ldoc::Id, std::chrono::steady_clock::time_point>::first);
                if (deadline == display_deadlines.end()) {
                    display_deadlines.emplace_back(canvas.id, frame_time);
                    deadline = std::prev(display_deadlines.end());
                }
                const auto period = std::chrono::nanoseconds(
                    std::max<std::int64_t>(1, 1000000000LL * canvas.fps.den / canvas.fps.num));
                // One microsecond covers integer-nanosecond rounding between rational rates.
                const auto due = frame_time + std::chrono::microseconds(1);
                wants_display = due >= deadline->second;
                if (wants_display)
                    deadline->second += period * ((due - deadline->second) / period + 1);
            }
            if (!publish && !wants_output && !wants_display)
                continue;
            // Output-only and display-only cycles skip preview scaling and CPU readback.
            const auto edge = !publish ? kNoPreviewEdge : preview_edge;
            Picture* full_output = nullptr;
            if (wants_output && edge != 0) {
                auto stored = std::ranges::find(
                    output_pictures, canvas.id, &std::pair<ldoc::Id, Picture>::first);
                if (stored == output_pictures.end()) {
                    output_pictures.emplace_back(canvas.id, Picture{});
                    stored = std::prev(output_pictures.end());
                }
                // The previous synchronous encode already consumed these pixels. Keep
                // their allocation for the next frame instead of zeroing/freeing a new
                // 15 MiB RGBA vector sixty times a second at 1440p.
                full_output = &stored->second;
            }
            Picture picture;
            if (render) {
                picture = render(*project, canvas.id, edge, full_output, wants_display, frame_time);
            } else {
                picture = composite_canvas(*project, canvas.id, frames);
                if (full_output)
                    *full_output = picture;
                picture = preview_size(std::move(picture), edge);
            }
            const auto completed = std::chrono::steady_clock::now();
            render_ms += std::chrono::duration<double, std::milli>(completed - started).count();
            auto found = std::find_if(stats.begin(), stats.end(),
                                      [&](const auto& item) { return item.first == canvas.id; });
            if (found == stats.end()) {
                stats.push_back({canvas.id, RenderStats{}});
                found = std::prev(stats.end());
            }
            auto& total = found->second;
            const auto elapsed = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(completed - started).count());
            total.ns += elapsed;
            if (canvas.fps.valid() && elapsed > 0) {
                const auto budgets = std::ceil(static_cast<long double>(elapsed) * canvas.fps.num /
                                               (1000000000.0L * canvas.fps.den));
                total.missed += static_cast<std::uint64_t>(budgets) - 1;
            }
            ++total.frames;
            if (static const bool bench = !lc::environment("MUNKICAST_BENCHMARK").empty();
                bench && total.frames % 120 == 0)
                std::fprintf(stderr, "render %s: %.3f ms average, %llu frames, %llu missed\n",
                             canvas.name.c_str(),
                             static_cast<double>(total.ns) / static_cast<double>(total.frames) /
                                 1e6,
                             static_cast<unsigned long long>(total.frames),
                             static_cast<unsigned long long>(total.missed));
            picture.render_ns = total.ns;
            picture.rendered_frames = total.frames;
            picture.render_lag_frames = total.missed;
            picture.fps_num = canvas.fps.valid() ? static_cast<std::uint32_t>(canvas.fps.num) : 0;
            picture.fps_den = canvas.fps.valid() ? static_cast<std::uint32_t>(canvas.fps.den) : 0;
            if (wants_output) {
                const auto encode_started = std::chrono::steady_clock::now();
                if (const auto state =
                        record.frame(canvas.id, full_output ? *full_output : picture, frame_time)) {
                    latest_record = *state;
                    // One output's trouble must not be written over by the next one's counters.
                    if (!state->clip_path.empty() || !state->error.empty()) {
                        if (auto sent = send_record_state(*state); !sent)
                            return sent;
                        latest_record.reset();
                    }
                    if (!state->running) {
                        output_clock.reset();
                        if (!publish && latest_record) {
                            if (auto sent = send_record_state(*state); !sent)
                                return sent;
                            latest_record.reset();
                        }
                    }
                }
                encode_ms += std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - encode_started).count();
            }
            const auto publish_started = std::chrono::steady_clock::now();
            if (publish)
                if (auto sent = send_frame(channel, canvas.id, picture, slots); !sent)
                    return sent;
            publish_ms += std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - publish_started).count();
        }
        if (done)
            done();
        cycle_finished = std::chrono::steady_clock::now();
        cycle_ms = std::chrono::duration<double, std::milli>(cycle_finished - cycle_started).count();
        if (publish) {
            if (latest_record) {
                if (auto sent = send_record_state(*latest_record); !sent)
                    return sent;
                latest_record.reset();
            }
            return send_ack(channel);
        }
        return {};
    };

    std::optional<std::chrono::nanoseconds> previous_display_period;
    auto next_display = std::chrono::steady_clock::now();
    for (;;) {
        std::optional<std::chrono::nanoseconds> display_period;
        if (project && projectors.pump)
            display_period = projectors.pump(*project);
        if (display_period != previous_display_period) {
            previous_display_period = display_period;
            next_display = std::chrono::steady_clock::now();
        }
        if (display_period && output_clock && *display_period == output_clock->nominal_period())
            next_display = output_clock->next(); // Same-rate HDMI/encoder consume one composition.
        const auto now = std::chrono::steady_clock::now();
        const bool output_due = output_clock && now >= output_clock->next();
        const bool display_due = display_period && now >= next_display;
        const bool clocked = output_clock.has_value() || display_period.has_value();
        if (output_due || display_due || (!clocked && preview_pending)) {
            auto frame_time = now;
            if (output_due) {
                const auto skipped = output_clock->advance_to(now);
                frame_time = output_clock->next();
                // Keep inexpensive deadline evidence in ordinary runs. Full capture-picture
                // hashing is a separate opt-in diagnostic and changes the measured workload.
                if (skipped > 0)
                    std::fprintf(
                        stderr,
                        "OUTPUT_DEADLINE scheduled_ns=%lld missed=%lld cycle_ms=%.3f "
                        "prepare_ms=%.3f "
                        "render_ms=%.3f encode_ms=%.3f publish_ms=%.3f outside_cycle_ms=%.3f\n",
                        static_cast<long long>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                frame_time.time_since_epoch())
                                .count()),
                        static_cast<long long>(skipped), cycle_ms, prepare_ms, render_ms, encode_ms,
                        publish_ms,
                        std::chrono::duration<double, std::milli>(now - cycle_finished).count());
                ++output_clock->slot;
            }
            if (display_due) {
                const auto slot =
                    next_display + *display_period * ((now - next_display) / *display_period);
                if (!output_due)
                    frame_time = slot;
                next_display = slot + *display_period;
            }
            const bool publish =
                (!output_clock || output_due) ? std::exchange(preview_pending, false) : false;
            // A faster projector canvas must not duplicate encoded frames or change their
            // timestamps. Recording and display deadlines advance independently.
            if (auto result = render_cycle(publish, frame_time, output_due || !output_clock);
                !result)
                return result;
        }

        // Only requested previews/status cross the UI socket. A paused UI cannot stop HDMI.
        std::optional<std::chrono::steady_clock::time_point> wake;
        if (output_clock)
            wake = output_clock->next();
        if (display_period && (!wake || next_display < *wake))
            wake = next_display;
#ifdef _WIN32
        auto ready =
            channel.wait_until(wake.value_or(std::chrono::steady_clock::time_point::max()));
#else
        std::expected<bool, std::string> ready{false};
        if (wake) {
            const auto remaining = *wake - std::chrono::steady_clock::now();
            ready = channel.wait_ns(remaining > std::chrono::nanoseconds::zero()
                                        ? remaining
                                        : std::chrono::nanoseconds::zero());
        } else {
            ready = channel.wait(-1);
        }
#endif
        if (!ready)
            return std::unexpected(ready.error());
        if (!*ready)
            continue;
        auto message = channel.receive();
        if (!message) {
            if (message.error() == lipc::Empty::PeerGone)
                return {};
            continue;
        }
        const std::span<const std::byte> payload = message->payload;
        if (payload.empty())
            continue;
        const auto kind = static_cast<Kind>(std::to_integer<unsigned>(payload[0]));
        if (kind == Kind::Quit)
            return {};
        if (kind == Kind::Projector) {
            if (!project || !projectors.control || payload.size() <= 1 || payload.size() > 4097) {
                if (auto sent = send_projector_state(
                        R"({"windows":[],"error":"Projector control unavailable or invalid request."})");
                    !sent)
                    return sent;
            } else {
                const std::string request(reinterpret_cast<const char*>(payload.data() + 1),
                                          payload.size() - 1);
                if (auto sent = send_projector_state(projectors.control(request, *project)); !sent)
                    return sent;
            }
            continue;
        }
        if (kind == Kind::Record) {
            RecordState state;
            if (payload.size() < 54) {
                state.error = "a recording message was cut short";
            } else if (!record.control) {
                // Said rather than ignored: a client that asked to record and heard
                // nothing would sit there believing it was recording.
                state.error = "this renderer cannot record";
            } else if (!project) {
                state.error = "a recording was asked for before the project arrived";
            } else {
                const auto id = ldoc::Id::parse(
                    std::string_view(reinterpret_cast<const char*>(payload.data() + 2), 26));
                const auto output = ldoc::Id::parse(
                    std::string_view(reinterpret_cast<const char*>(payload.data() + 28), 26));
                if (!id || !output) {
                    state.error = "that is not an encode or output id";
                } else {
                    RecordRequest request;
                    const auto flags = std::to_integer<unsigned>(payload[1]);
                    if (flags > 7) return std::unexpected(std::string{"invalid output operation"});
                    request.start = (flags & 1) != 0;
                    request.operation = static_cast<RecordOperation>(flags >> 1);
                    request.encode = *id;
                    request.output = *output;
                    request.path.assign(reinterpret_cast<const char*>(payload.data() + 54),
                                        payload.size() - 54);
                    state = record.control(request, *project);
                }
            }
            latest_record.reset();
            if (!state.running) {
                output_clock.reset();
            } else if (project && record.wants) {
                // The fastest canvas being encoded sets the pace; encoders of slower ones take
                // only the frames that fall on their own rate.
                const ldoc::Canvas* fastest = nullptr;
                for (const auto& c : project->canvases)
                    if (record.wants(c.id) && c.fps.valid() &&
                        (!fastest || c.fps.hz() > fastest->fps.hz()))
                        fastest = &c;
                if (fastest &&
                    (!output_clock || output_clock->num * fastest->fps.den !=
                                          std::int64_t{fastest->fps.num} * output_clock->den))
                    output_clock = RationalClock{fastest->fps.num, fastest->fps.den,
                                                 std::chrono::steady_clock::now(), 0};
            }
            if (auto sent = send_record_state(state); !sent)
                return sent;
            continue;
        }

        if (kind == Kind::Project || kind == Kind::Scene) {
            if (kind == Kind::Project) {
                assembly.reset();
                assembling = true;
            } else if (!assembling) {
                assembly.error = "a scene arrived without a project";
                assembling = true;
            }
            std::size_t at = 1;
            std::uint32_t length = 0;
            if (!take_u32(payload, at, length)) {
                assembly.error = "a document message was cut short";
                continue;
            }
            const lipc::Resource* fd = only_fd(*message);
            if (fd == nullptr) {
                assembly.error = "a document message arrived without its buffer";
                continue;
            }
            auto text = read_memfd(*fd, length);
            if (!text) {
                assembly.error = text.error();
                continue;
            }
            if (kind == Kind::Project) {
                assembly.reset();
                auto parsed = ldoc::project_from_json(*text);
                if (!parsed)
                    assembly.error = parsed.error();
                else
                    assembly.project = std::move(parsed->project);
            } else if (assembly.project && assembly.error.empty()) {
                auto parsed = ldoc::scene_from_json(*text);
                if (!parsed)
                    assembly.error = parsed.error();
                else
                    assembly.project->scenes.push_back(std::move(parsed->scene));
            }
            continue;
        }
        if (kind != Kind::Commit)
            continue;

        std::size_t at = 1;
        std::uint32_t edge = 0;
        if (!take_u32(payload, at, edge) || at != payload.size() ||
            edge > static_cast<std::uint32_t>(kMaxPreviewEdge)) {
            if (auto sent = send_fault(channel, "invalid preview size"); !sent)
                return sent;
            if (auto sent = send_ack(channel); !sent)
                return sent;
            continue;
        }
        if (assembling) {
            assembling = false;
            if (!assembly.project || !assembly.error.empty()) {
                const auto why =
                    assembly.error.empty() ? "a commit arrived before its project" : assembly.error;
                assembly.reset();
                if (auto sent = send_fault(channel, why); !sent)
                    return sent;
                if (auto sent = send_ack(channel); !sent)
                    return sent;
                continue;
            }
            project = std::move(assembly.project);
            std::erase_if(display_deadlines, [&](const auto& entry) { return !project->canvas(entry.first); });
            assembly.reset();
            document_changed = true;
        }
        if (!project) {
            if (auto sent = send_fault(channel, "a commit arrived before its project"); !sent)
                return sent;
            if (auto sent = send_ack(channel); !sent)
                return sent;
            continue;
        }
        document_changed = document_changed || edge != preview_edge;
        preview_edge = edge;
        preview_pending = true;

        if (output_clock && record.wants &&
            !std::ranges::any_of(project->canvases,
                                 [&](const auto& c) { return record.wants(c.id); })) {
            auto state = record.control(RecordRequest{}, *project);
            state.error = "Output stopped because its canvas was removed." +
                          (state.error.empty() ? std::string{} : " " + state.error);
            output_clock.reset();
            latest_record.reset();
            if (auto sent = send_record_state(state); !sent)
                return sent;
        }
    }
}

std::filesystem::path worker_executable(const std::filesystem::path& build_path) {
#ifdef __APPLE__
    std::uint32_t size = 0;
    (void)_NSGetExecutablePath(nullptr, &size);
    std::vector<char> buffer(size);
    if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
        std::error_code error;
        const auto executable = std::filesystem::canonical(buffer.data(), error);
        if (!error) {
            const auto adjacent = executable.parent_path() / build_path.filename();
            if (std::filesystem::is_regular_file(adjacent, error)) return adjacent;
        }
    }
#endif
    return build_path;
}

#ifndef _WIN32
std::expected<pid_t, std::string> spawn_renderer(const std::filesystem::path& exe,
                                                 lipc::Resource child_end) {
    if (!child_end.valid())
        return std::unexpected(std::string{"there is no channel to hand the renderer"});
    if (exe.empty())
        return std::unexpected(std::string{"there is no renderer to start"});

    posix_spawn_file_actions_t actions;
    if (const int rc = ::posix_spawn_file_actions_init(&actions); rc != 0)
        return std::unexpected(std::format("posix_spawn_file_actions_init: {}", std::strerror(rc)));

    struct Actions {
        posix_spawn_file_actions_t* value;

        ~Actions() { ::posix_spawn_file_actions_destroy(value); }
    } guard{&actions};

    if (const int rc = ::posix_spawn_file_actions_adddup2(&actions, child_end.get(), 3); rc != 0)
        return std::unexpected(std::format("dup2: {}", std::strerror(rc)));
#ifdef __APPLE__
    for (int fd = 0; fd < 3; ++fd) {
        if (::fcntl(fd, F_GETFD) >= 0) {
            if (const int rc = ::posix_spawn_file_actions_addinherit_np(&actions, fd); rc != 0)
                return std::unexpected(std::format("inherit standard descriptor: {}", std::strerror(rc)));
        }
    }
#else
    if (const int rc = ::posix_spawn_file_actions_addclosefrom_np(&actions, 4); rc != 0)
        return std::unexpected(std::format("closefrom: {}", std::strerror(rc)));
#endif
    posix_spawnattr_t attributes;
    if (const int rc = ::posix_spawnattr_init(&attributes); rc != 0)
        return std::unexpected(std::format("spawn attributes: {}", std::strerror(rc)));
    struct Attributes {
        posix_spawnattr_t* value;
        ~Attributes() { ::posix_spawnattr_destroy(value); }
    } attributes_guard{&attributes};
#ifdef __APPLE__
    if (const int rc = ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT); rc != 0)
        return std::unexpected(std::format("spawn close-on-exec: {}", std::strerror(rc)));
#endif

    std::string path = worker_executable(exe).string();
    std::vector<std::string> owned;
    for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
        const std::string_view item{*entry};
        if (item.starts_with("MUNKICAST_CHANNEL_FD="))
            continue;
        owned.emplace_back(*entry);
    }
    owned.emplace_back("MUNKICAST_CHANNEL_FD=3");
    std::vector<char*> envp;
    envp.reserve(owned.size() + 1);
    for (std::string& item : owned)
        envp.push_back(item.data());
    envp.push_back(nullptr);
    char* argv[] = {path.data(), nullptr};

    pid_t pid = 0;
    const int rc = ::posix_spawn(&pid, path.c_str(), &actions, &attributes, argv, envp.data());
    if (rc != 0)
        return std::unexpected(std::format("could not start the renderer: {}", std::strerror(rc)));
    return pid;
}

#endif

} // namespace lcomp
