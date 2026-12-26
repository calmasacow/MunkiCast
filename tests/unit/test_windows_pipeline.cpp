// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcomp/preview.hpp"
#include "ltest.hpp"

#include <QCoreApplication>
#include <algorithm>
#include <array>
#include <charconv>
#include <thread>
#include <windows.h>

namespace {
std::filesystem::path self;

DWORD handles() {
    DWORD value = 0;
    ::GetProcessHandleCount(::GetCurrentProcess(), &value);
    return value;
}
} // namespace

LTEST_CASE(native_messages_and_mappings_release_queued_resources) {
    // Warm up the CRT's random provider and native I/O before counting repeated ownership.
    DWORD before = 0;
    for (int run = -1; run < 32; ++run) {
        if (run == 0)
            before = handles();
        auto pair = lipc::Channel::pair();
        REQUIRE_MSG(pair.has_value(), "{}", pair ? "" : pair.error());
        auto memory = lipc::make_shared_memory("test", 4096);
        REQUIRE(memory);
        auto view = lipc::map_memory(*memory, 4096, true);
        REQUIRE(view);
        *static_cast<unsigned char*>(*view) = 42;
        lipc::unmap_memory(*view, 4096);
        REQUIRE(lipc::seal_memory(*memory));
        CHECK(!lipc::map_memory(*memory, 4096, true));
        const auto resource = memory->get();
        const std::byte bytes[]{std::byte{7}};
        REQUIRE(pair->first.send(bytes, {&resource, 1}));
        if (run % 2 == 0) {
            REQUIRE(pair->second.wait(1000).value_or(false));
            auto message = pair->second.receive();
            REQUIRE(message);
            REQUIRE(message->fds.size() == 1);
            auto read = lipc::map_memory(message->fds.front(), 4096, false, true);
            REQUIRE(read);
            CHECK_EQ(*static_cast<unsigned char*>(*read), 42);
            lipc::unmap_memory(*read, 4096);
        }
    }
    CHECK_EQ(handles(), before);
}

LTEST_CASE(zero_timeout_poll_observes_an_already_pending_read) {
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    REQUIRE(!pair->first.wait(0).value_or(true));
    const std::byte data[]{std::byte{42}};
    REQUIRE(pair->second.send(data));
    bool ready = false;
    for (int attempt = 0; attempt < 100 && !ready; ++attempt) {
        ready = pair->first.wait(0).value_or(false);
        if (!ready)
            ::Sleep(1);
    }
    REQUIRE(ready);
    const auto message = pair->first.receive();
    REQUIRE(message);
    CHECK(message->payload == std::vector<std::byte>(std::begin(data), std::end(data)));
}

LTEST_CASE(a_supervised_native_renderer_returns_real_scene_pixels) {
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    auto child = lcomp::spawn_renderer(self, pair->second.take_socket());
    REQUIRE_MSG(child.has_value(), "{}", child ? "" : child.error());
    pair->first.set_peer_process(child->id);
    lcomp::PreviewLink link{std::move(pair->first)};
    const auto hello = link.take_hello(5000);
    REQUIRE_MSG(hello.has_value(), "{}", hello ? "" : hello.error());
    auto project = ldoc::make_default_project("Windows process test");
    project.canvases.front().width = project.canvases.front().height = 32;
    project.decks.front().program_scene = project.scenes.front().id;
    ldoc::Source colour;
    colour.id = ldoc::Id::generate();
    colour.type = "source.color";
    colour.name = "Red";
    colour.settings["color"] = ldoc::Rgba::from_srgb8(255, 0, 0);
    colour.settings["width"] = std::int64_t{32};
    colour.settings["height"] = std::int64_t{32};
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Red");
    std::get<ldoc::SourceData>(node.data).source = colour.id;
    project.sources.push_back(colour);
    project.scenes.front().roots.push_back(node);
    for (int channel = 0; channel < 3; ++channel) {
        // Change pixels in the same mutable slot, then resize it; both mappings must stay valid.
        const int edge = channel == 2 ? 64 : 32;
        project.canvases.front().width = project.canvases.front().height = edge;
        project.sources.front().settings["width"] = std::int64_t{edge};
        project.sources.front().settings["height"] = std::int64_t{edge};
        project.sources.front().settings["color"] = ldoc::Rgba::from_srgb8(
            channel == 0 ? 255 : 0, channel == 1 ? 255 : 0, channel == 2 ? 255 : 0);
        REQUIRE(link.send_project(project));
        bool saw_pixels = false, ack = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!ack && std::chrono::steady_clock::now() < deadline) {
            auto event = link.receive(100);
            REQUIRE(event);
            if (!*event)
                continue;
            REQUIRE((**event).kind != lcomp::PreviewEvent::Kind::PeerGone);
            if ((**event).kind == lcomp::PreviewEvent::Kind::Frame) {
                const auto pixels = (**event).frame.bytes();
                REQUIRE(pixels.size() == static_cast<std::size_t>(edge * edge * 4));
                saw_pixels = pixels[channel] == 255 && pixels[(channel + 1) % 3] == 0 &&
                             pixels[(channel + 2) % 3] == 0;
            }
            ack = (**event).kind == lcomp::PreviewEvent::Kind::Ack;
        }
        CHECK(saw_pixels);
        CHECK(ack);
    }
    link.quit();
    CHECK(child->wait(2000));
    link.close();
}

LTEST_CASE(native_frame_deadlines_wait_without_losing_pipe_messages) {
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
    const auto quiet = pair->first.wait_until(deadline);
    REQUIRE(quiet);
    CHECK(!*quiet);
    CHECK(std::chrono::steady_clock::now() >= deadline - std::chrono::microseconds(100));
    std::jthread writer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const std::byte byte{42};
        CHECK(pair->second.send({&byte, 1}));
    });
    REQUIRE(pair->first.wait_until(std::chrono::steady_clock::now() + std::chrono::seconds(2))
                .value_or(false));
    auto message = pair->first.receive();
    REQUIRE(message);
    CHECK(message->payload == std::vector<std::byte>{std::byte{42}});
}

LTEST_CASE(native_preview_reallocates_when_pixel_format_or_stride_changes) {
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    std::expected<void, std::string> served;
    std::jthread server([&, channel = std::move(pair->second)]() mutable {
        served = lcomp::serve_preview(
            std::move(channel), {}, {}, {},
            [](const auto& project, const auto&, auto, auto*, bool, auto) {
                const auto mode = std::get<std::int64_t>(project.settings.extra.at("testFormat"));
                lcomp::Picture picture;
                picture.width = picture.height = 2;
                picture.status = lcomp::PictureStatus::Complete;
                picture.format =
                    mode && mode < 3 ? lcomp::PixelFormat::Rgba16 : lcomp::PixelFormat::Rgba8;
                picture.yuv = (mode >= 3 && mode <= 5) ? static_cast<std::uint8_t>(mode - 2) : 0;
                picture.yuv_matrix = picture.yuv ? 3 : 0;
                picture.stride = (mode >= 3 && mode <= 5) ? (mode == 3 ? 4 : 2)
                                 : mode == 2 ? 20
                                             : 2 * lcomp::bytes_per_pixel(picture.format);
                picture.pixels.assign(picture.stride * (picture.yuv >= 2 ? 3 : 2),
                                      static_cast<std::uint8_t>(20 + mode));
                if (mode == 6) {
                    auto lease =
                        std::make_shared<std::vector<std::uint8_t>>(std::move(picture.pixels));
                    picture.borrowed = lease->data();
                    picture.owner = lease;
                    picture.seal_transport = false;
                }
                return picture;
            });
    });
    lcomp::PreviewLink link{std::move(pair->first), true};
    REQUIRE(link.take_hello(5000));
    auto project = ldoc::make_default_project("Pixel formats");
    for (const std::int64_t mode : {0, 6, 1, 2, 3, 4, 5, 0, 6}) {
        project.settings.extra["testFormat"] = mode;
        REQUIRE(link.send_project(project));
        bool frame = false, ack = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!ack && std::chrono::steady_clock::now() < deadline) {
            const auto event = link.receive(100);
            REQUIRE(event);
            if (!*event)
                continue;
            if ((**event).kind == lcomp::PreviewEvent::Kind::Frame) {
                const auto& pixels = (**event).frame;
                const auto expected =
                    mode && mode < 3 ? lcomp::PixelFormat::Rgba16 : lcomp::PixelFormat::Rgba8;
                CHECK(pixels.format == expected);
                if (mode == 6)
                    CHECK(!pixels.storage);
                CHECK(pixels.yuv == ((mode >= 3 && mode <= 5) ? mode - 2 : 0));
                CHECK(pixels.yuv_matrix == ((mode >= 3 && mode <= 5) ? 3 : 0));
                CHECK(pixels.stride == ((mode >= 3 && mode <= 5) ? (mode == 3 ? 4u : 2u)
                                        : mode == 2 ? 20
                                                    : 2 * lcomp::bytes_per_pixel(expected)));
                REQUIRE(pixels.bytes().size() == pixels.stride * (pixels.yuv >= 2 ? 3 : 2));
                CHECK(std::ranges::all_of(pixels.bytes(),
                                          [mode](auto byte) { return byte == 20 + mode; }));
                frame = true;
            }
            ack = (**event).kind == lcomp::PreviewEvent::Kind::Ack;
        }
        CHECK(frame && ack);
    }
    link.quit();
    server.join();
    CHECK_MSG(served, "{}", served ? "" : served.error());
}

LTEST_CASE(native_transport_rejects_bad_inputs_and_recovers_from_backpressure) {
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    CHECK(!pair->first.send({}));
    std::vector<std::byte> oversized(lipc::Channel::kMaxPayload + 1);
    CHECK(!pair->first.send(oversized));
    auto memory = lipc::make_shared_memory("bounded", 4096);
    REQUIRE(memory);
    CHECK(!lipc::map_memory(*memory, 8192, false));
    const auto handle = memory->get();
    const std::byte payload[]{std::byte{42}};
    const lipc::NativeResource invalid = nullptr;
    CHECK(!pair->first.send(payload, {&invalid, 1}));
    for (int index = 0; index < 64; ++index)
        REQUIRE(pair->first.send(payload, {&handle, 1}));
    const auto blocked = pair->first.send(payload, {&handle, 1});
    REQUIRE(!blocked);
    CHECK(lcomp::send_would_block(blocked.error()));
    for (int index = 0; index < 64; ++index) {
        REQUIRE(pair->second.wait(1000).value_or(false));
        auto received = pair->second.receive();
        REQUIRE(received);
        CHECK_EQ(received->fds.size(), 1u);
    }
    // ACKs release retained handles even when there is no application message to return.
    auto acknowledgements = pair->first.receive();
    CHECK(!acknowledgements && acknowledgements.error() == lipc::Empty::WouldBlock);
    REQUIRE(pair->first.send(payload, {&handle, 1}));
    pair->first.close();
    REQUIRE(pair->second.wait(1000).value_or(false));
    // A previously queued message may precede disconnect.
    for (int index = 0; index < 4; ++index) {
        auto received = pair->second.receive();
        if (!received && received.error() == lipc::Empty::PeerGone)
            return;
        CHECK(pair->second.wait(100).has_value());
    }
    REQUIRE_MSG(false, "Peer death was not reported");
}

LTEST_CASE(native_transport_rejects_malformed_wire_packets) {
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    std::array<std::byte, 3> truncated{};
    lipc::Resource event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    OVERLAPPED operation{};
    operation.hEvent = event.get();
    DWORD written = 0;
    const auto sent = WriteFile(pair->first.poll_fd(), truncated.data(),
                                static_cast<DWORD>(truncated.size()), &written, &operation);
    REQUIRE(sent || GetLastError() == ERROR_IO_PENDING);
    REQUIRE(GetOverlappedResult(pair->first.poll_fd(), &operation, &written, TRUE));
    REQUIRE(pair->second.wait(1000).value_or(false));
    auto received = pair->second.receive();
    CHECK(!received && received.error() == lipc::Empty::PeerGone);
}

LTEST_CASE(native_supervision_terminates_an_unresponsive_child) {
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    auto child = lcomp::spawn_renderer(self, pair->second.take_socket());
    REQUIRE(child);
    CHECK(!child->wait(20));
    child->terminate();
    REQUIRE(child->wait(2000));
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    self = QCoreApplication::applicationFilePath().toStdWString();
    if (argc == 2 && std::string_view(argv[1]).starts_with("--channel-handle=")) {
        std::uintptr_t value = 0;
        const auto spec = std::string_view(argv[1]).substr(17);
        const auto parsed = std::from_chars(spec.data(), spec.data() + spec.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != spec.data() + spec.size() || !value)
            return 2;
        lipc::Channel channel{lipc::Resource{reinterpret_cast<void*>(value)}};
        const auto result = lcomp::serve_preview(std::move(channel));
        return result ? 0 : 3;
    }
    return ltest::run_all("windows_pipeline");
}
