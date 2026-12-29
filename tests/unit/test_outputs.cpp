// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Outputs through the real render process, on the real graphics card: what is written has to be
// the whole picture at the size asked for, whichever encoder made it.
#include "ltest.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <algorithm>
#include <lcomp/preview.hpp>
#include <lencode/hardware.hpp>
#include <ldoc/document.hpp>
#include <lipc/channel.hpp>
#include <optional>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace {


ldoc::Encode encode(const ldoc::Canvas& canvas, const char* implementation, const char* codec,
                    int width, int height) {
    ldoc::Encode e;
    e.id = ldoc::Id::generate();
    e.name = implementation;
    e.canvas = canvas.id;
    e.encoder.codec = codec;
    e.encoder.implementation = implementation;
    e.encoder.bitrate_kbps = 4000;
    if (width)
        e.rescale = ldoc::Vec2{double(width), double(height)};
    return e;
}

/// Red on the left half, blue on the right.
ldoc::Project halves(int w, int h) {
    auto project = ldoc::make_default_project("outputs");
    auto& canvas = project.canvases[0];
    canvas.width = w;
    canvas.height = h;
    canvas.fps = {60, 1};
    ldoc::Scene scene;
    scene.id = ldoc::Id::generate();
    scene.canvas = canvas.id;
    project.sources.clear();
    for (const bool right : {false, true}) {
        ldoc::Source s;
        s.id = ldoc::Id::generate();
        s.name = right ? "Blue" : "Red";
        s.type = "source.color";
        s.settings["color"] = right ? ldoc::Rgba::from_srgb8(0, 0, 255) : ldoc::Rgba::from_srgb8(255, 0, 0);
        s.settings["width"] = std::int64_t{w / 2};
        s.settings["height"] = std::int64_t{h};
        auto node = ldoc::make_node(ldoc::NodeKind::Source, s.name);
        std::get<ldoc::SourceData>(node.data).source = s.id;
        node.layout.fit = ldoc::FitMode::Stretch;
        node.layout.size = {0.5, 1.0};
        node.transform.position = {right ? 0.5 : 0.0, 0.0};
        project.sources.push_back(s);
        scene.roots.push_back(node);
    }
    project.decks[0].program_scene = scene.id;
    project.scenes = {scene};
    return project;
}

struct Written {
    int width = 0, height = 0, frames = 0;
    AVCodecID codec = AV_CODEC_ID_NONE;
    /// Red and blue chroma a tenth of the way in from the left and the right edge.
    int left_v = 0, left_u = 0, right_v = 0, right_u = 0;
};

Written read_back(const std::string& path) {
    Written w;
    AVFormatContext* file = nullptr;
    REQUIRE_MSG(avformat_open_input(&file, path.c_str(), nullptr, nullptr) >= 0, "{}", path);
    REQUIRE(avformat_find_stream_info(file, nullptr) >= 0);
    const int at = av_find_best_stream(file, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    REQUIRE(at >= 0);
    const auto* par = file->streams[at]->codecpar;
    auto* decoder = avcodec_alloc_context3(avcodec_find_decoder(par->codec_id));
    REQUIRE(avcodec_parameters_to_context(decoder, par) >= 0);
    REQUIRE(avcodec_open2(decoder, nullptr, nullptr) >= 0);
    w.codec = par->codec_id;
    auto* packet = av_packet_alloc();
    auto* frame = av_frame_alloc();
    const auto take = [&] {
        while (avcodec_receive_frame(decoder, frame) >= 0) {
            w.width = frame->width;
            w.height = frame->height;
            ++w.frames;
            const int y = frame->height / 4, l = frame->width / 20, r = frame->width / 2 - 1 - l;
            const bool nv12 = frame->format == AV_PIX_FMT_NV12;
            const auto chroma = [&](int x, bool v) {
                return nv12 ? int(frame->data[1][y * frame->linesize[1] + x * 2 + v])
                            : int(frame->data[1 + v][y * frame->linesize[1 + v] + x]);
            };
            w.left_u = chroma(l, false);
            w.left_v = chroma(l, true);
            w.right_u = chroma(r, false);
            w.right_v = chroma(r, true);
        }
    };
    while (av_read_frame(file, packet) >= 0) {
        if (packet->stream_index == at && avcodec_send_packet(decoder, packet) >= 0)
            take();
        av_packet_unref(packet);
    }
    avcodec_send_packet(decoder, nullptr);
    take();
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&decoder);
    avformat_close_input(&file);
    return w;
}

void whole_picture(const Written& w, int width, int height, const char* who) {
    CHECK_EQ(w.width, width);
    CHECK_EQ(w.height, height);
    CHECK_MSG(w.left_v > 200 && w.left_u < 130, "{}: left is not red (u {} v {})", who, w.left_u, w.left_v);
    CHECK_MSG(w.right_u > 200 && w.right_v < 130, "{}: right is not blue (u {} v {})", who, w.right_u, w.right_v);
}

struct Render {
    std::optional<pid_t> child;
    std::optional<lcomp::PreviewLink> link;

    Render() {
        auto ends = lipc::Channel::pair();
        REQUIRE(ends);
        auto spawned = lcomp::spawn_renderer(MUNKICAST_RENDER, std::move(ends->second).take_socket());
        REQUIRE(spawned);
        child = *spawned;
        link.emplace(std::move(ends->first));
        REQUIRE(link->take_hello(8000));
    }
    ~Render() {
        link->quit();
        link->close();
        for (int i = 0; i < 500; ++i) {
            if (::waitpid(*child, nullptr, WNOHANG) == *child)
                return;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ::kill(*child, SIGKILL);
        ::waitpid(*child, nullptr, 0);
    }
    /// The next answer to a request, or the latest counters.
    lcomp::RecordState wait(bool reply) {
        for (int i = 0; i < 400; ++i) {
            auto event = link->receive(5000);
            REQUIRE(event && *event);
            if ((**event).kind == lcomp::PreviewEvent::Kind::Record &&
                (**event).record.control_reply == reply)
                return (**event).record;
        }
        REQUIRE(false);
        return {};
    }
    lcomp::RecordState ask(const lcomp::RecordRequest& r) {
        REQUIRE(link->send_record(r));
        return wait(true);
    }
    void show(const ldoc::Project& p) {
        REQUIRE(link->send_project(p));
        for (int i = 0; i < 400; ++i) {
            auto event = link->receive(8000);
            REQUIRE(event && *event);
            if ((**event).kind == lcomp::PreviewEvent::Kind::Ack)
                return;
        }
        REQUIRE(false);
    }
};

std::string temporary(const char* name) {
    return (std::filesystem::temp_directory_path() /
            ("munkicast-" + ldoc::Id::generate().to_string() + "-" + name + ".mkv"))
        .string();
}
} // namespace

/// Whether there is a card that `implementation` is for, asked of the kernel and not of the code
/// being tested: a card that is there and does not encode is a failure, not a reason to skip.
static bool card_for(const std::string& implementation) {
    std::error_code none; // Not Linux, so no such card either.
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/drm", none)) {
        std::string vendor;
        std::ifstream(entry.path() / "device" / "vendor") >> vendor;
        if (implementation == "nvenc" ? vendor == "0x10de" : vendor == "0x8086" || vendor == "0x1002")
            return true;
    }
    return false;
}

/// A hardware encoder that is here, or the processor's: for tests that are about there being two.
static const char* fast() {
#ifdef __APPLE__
    return "videotoolbox";
#else
    return card_for("nvenc") ? "nvenc" : card_for("vaapi") ? "vaapi" : "x264";
#endif
}

static void check_output(const char* implementation, int width, int height) {
    auto project = halves(640, 360);
    const auto e = encode(project.canvases[0], implementation, "h264", width, height);
    project.encodes = {e};
    project.outputs.clear();
    Render render;
    render.show(project);
    const auto path = temporary(implementation);
    const auto state = render.ask({true, e.id, path});
    if (!state.running && implementation != std::string("x264") && !card_for(implementation)) {
        std::fprintf(stderr, "skipped, no graphics card here has %s\n", implementation);
        return;
    }
    REQUIRE_MSG(state.running, "{}: {}", implementation, state.error);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(render.ask({false, e.id, {}}).error.empty());
    whole_picture(read_back(path), width, height, implementation);
    std::filesystem::remove(path);
}

/// Start every encode, let them run together, stop the first, and look at every file.
static void check_together(ldoc::Project project, const std::vector<ldoc::Encode>& encodes) {
    project.encodes = encodes;
    project.outputs.clear();
    std::vector<std::string> paths;
    for (const auto& e : encodes) {
        ldoc::Output o;
        o.id = ldoc::Id::generate();
        o.name = e.name;
        o.encode = e.id;
        o.destination.kind = ldoc::DestinationKind::File;
        project.outputs.push_back(o);
        paths.push_back(temporary(e.name.c_str()));
    }
    Render render;
    render.show(project);
    for (std::size_t i = 0; i < encodes.size(); ++i) {
        const auto state = render.ask({true, encodes[i].id, paths[i], project.outputs[i].id});
        CHECK_MSG(state.error.empty(), "{}", state.error);
        CHECK_EQ(state.outputs.size(), i + 1);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    // One stops and the rest carry on.
    auto state = render.ask({false, encodes[0].id, {}, project.outputs[0].id});
    CHECK_MSG(state.error.empty(), "{}", state.error);
    CHECK_EQ(state.outputs.size(), encodes.size() - 1);
    CHECK(state.running && state.recording);
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    for (std::size_t i = 1; i < encodes.size(); ++i)
        CHECK(render.ask({false, encodes[i].id, {}, project.outputs[i].id}).error.empty());
    std::vector<int> frames;
    for (std::size_t i = 0; i < encodes.size(); ++i) {
        const auto w = read_back(paths[i]);
        const auto* canvas = project.canvas(encodes[i].canvas);
        whole_picture(w, encodes[i].rescale ? int(encodes[i].rescale->x) : int(canvas->width),
                      encodes[i].rescale ? int(encodes[i].rescale->y) : int(canvas->height),
                      encodes[i].name.c_str());
        // Not a benchmark: only that nobody was starved. The canvas's own rate sets the count.
        const double per_second = double(canvas->fps.num) / double(canvas->fps.den);
        CHECK_MSG(w.frames > per_second * (i ? 1.0 : 0.5), "{} holds only {} frames",
                  encodes[i].name, w.frames);
        frames.push_back(w.frames);
        std::filesystem::remove(paths[i]);
    }
    CHECK_MSG(frames[1] > frames[0], "the second went on after the first stopped");
}

LTEST_CASE(an_x264_output_holds_the_whole_picture) { check_output("x264", 640, 360); }
LTEST_CASE(a_smaller_x264_output_holds_the_whole_picture) { check_output("x264", 320, 180); }
#ifdef __APPLE__
LTEST_CASE(an_apple_output_holds_the_whole_picture) { check_output("videotoolbox", 640, 360); }
LTEST_CASE(a_smaller_apple_output_holds_the_whole_picture) { check_output("videotoolbox", 320, 180); }
#else
LTEST_CASE(an_nvenc_output_holds_the_whole_picture) { check_output("nvenc", 640, 360); }
LTEST_CASE(a_smaller_nvenc_output_holds_the_whole_picture) { check_output("nvenc", 320, 180); }
#endif
LTEST_CASE(a_vaapi_output_holds_the_whole_picture) { check_output("vaapi", 640, 360); }
LTEST_CASE(a_smaller_vaapi_output_holds_the_whole_picture) { check_output("vaapi", 320, 180); }

LTEST_CASE(two_graphics_cards_encode_one_canvas_together) {
    const auto found = munkicast::encode::available_encoders();
    for (const auto& e : found)
        std::fprintf(stderr, "       %s %s %s %s\n", e.codec.c_str(), e.implementation.c_str(),
                     e.device.c_str(), e.gpu.c_str());
    const auto has = [&](const char* i) {
        return std::ranges::any_of(found, [&](const auto& e) { return e.implementation == i; });
    };
    CHECK(has("x264"));
    CHECK_EQ(has("nvenc"), card_for("nvenc"));
    CHECK_EQ(has("vaapi"), card_for("vaapi"));
    if (!has("nvenc") || !has("vaapi")) {
        std::fprintf(stderr, "skipped, this needs two graphics cards that encode\n");
        return;
    }
    const auto project = halves(1920, 1080);
    const auto& canvas = project.canvases[0];
    check_together(project, {::encode(canvas, "nvenc", "h264", 0, 0),
                             ::encode(canvas, "vaapi", "hevc", 0, 0),
                             ::encode(canvas, "vaapi", "h264", 1280, 720)});
}

LTEST_CASE(two_encoders_of_one_canvas_record_together) {
    const auto project = halves(640, 360);
    const auto& canvas = project.canvases[0];
    check_together(project, {encode(canvas, "x264", "h264", 320, 180),
                             encode(canvas, fast(), "h264", 0, 0),
                             encode(canvas, fast(), std::string_view(fast()) == "x264" ? "h264" : "hevc", 480, 270)});
}

LTEST_CASE(two_canvases_record_together_at_their_own_rates) {
    auto project = halves(640, 360);
    auto tall = project.canvases[0];
    tall.id = ldoc::Id::generate();
    tall.name = "Vertical";
    tall.width = 360;
    tall.height = 640;
    tall.fps = {30, 1};
    auto scene = project.scenes[0];
    scene.id = ldoc::Id::generate();
    scene.canvas = tall.id;
    for (auto& node : scene.roots)
        node.id = ldoc::Id::generate();
    auto deck = project.decks[0];
    deck.id = ldoc::Id::generate();
    deck.canvas = tall.id;
    deck.program_scene = scene.id;
    project.canvases.push_back(tall);
    project.scenes.push_back(scene);
    project.decks.push_back(deck);
    check_together(project, {encode(tall, fast(), "h264", 0, 0),
                             encode(project.canvases[0], fast(), "h264", 0, 0)});
}

/// Destinations come and go on an encoder that is busy, which is when they can be mistaken for one
/// that has failed. Slow on purpose, so that a frame is nearly always in hand.
LTEST_CASE(a_recording_joins_a_running_replay_buffer_every_time) {
    auto project = halves(1920, 1080);
    auto e = encode(project.canvases[0], "x264", "h264", 0, 0);
    e.encoder.preset = "medium";
    e.encoder.extra["x264.tune"] = std::string("zerolatency"); // Or a short take is all look-ahead.
    project.encodes = {e};
    ldoc::Output replay, file;
    replay.id = ldoc::Id::generate();
    replay.encode = e.id;
    replay.enabled = true;
    replay.destination.kind = ldoc::DestinationKind::Replay;
    replay.destination.replay_seconds = 5;
    replay.destination.replay_memory_mb = 64;
    file.id = ldoc::Id::generate();
    file.encode = e.id;
    file.destination.kind = ldoc::DestinationKind::File;
    project.outputs = {replay, file};
    Render render;
    render.show(project);
    auto state = render.ask({true, e.id, {}, replay.id, lcomp::RecordOperation::ReplayStart});
    REQUIRE_MSG(state.replay, "{}", state.error);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    for (int i = 0; i < 12; ++i) {
        const auto path = temporary("join");
        state = render.ask({true, e.id, path, file.id});
        CHECK_MSG(state.recording && state.replay, "take {}: recording {} replay {} {}", i,
                  state.recording, state.replay, state.error);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        state = render.ask({false, e.id, {}, file.id});
        CHECK_MSG(state.error.empty() && !state.recording && state.replay, "take {}: {}", i,
                  state.error);
        CHECK(std::filesystem::exists(path) && std::filesystem::file_size(path) > 1000);
        std::filesystem::remove(path);
    }
}

/// Not a test: MUNKICAST_BENCH_OUTPUTS=1 says what a 1440p60 canvas costs with one and two cards.
static void bench(const char* name, const std::vector<std::pair<const char*, const char*>>& kinds) {
    auto project = halves(2560, 1440);
    std::vector<std::string> paths;
    project.encodes.clear();
    project.outputs.clear();
    for (const auto& [kind, codec] : kinds) {
        project.encodes.push_back(encode(project.canvases[0], kind, codec, 1920, 1080));
        ldoc::Output o;
        o.id = ldoc::Id::generate();
        o.encode = project.encodes.back().id;
        o.destination.kind = ldoc::DestinationKind::File;
        project.outputs.push_back(o);
        paths.push_back(temporary(kind));
    }
    Render render;
    render.show(project);
    for (std::size_t i = 0; i < kinds.size(); ++i)
        REQUIRE(render.ask({true, project.encodes[i].id, paths[i], project.outputs[i].id}).error.empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    const auto used = [&] {
        std::ifstream in("/proc/" + std::to_string(*render.child) + "/stat");
        std::string all((std::istreambuf_iterator<char>(in)), {});
        std::istringstream rest(all.substr(all.rfind(')') + 2));
        std::string word;
        long user = 0, kernel = 0;
        for (int n = 3; rest >> word; ++n) {
            if (n == 14) user = std::stol(word);
            if (n == 15) kernel = std::stol(word);
        }
        return double(user + kernel) / double(::sysconf(_SC_CLK_TCK));
    };
    const double before = used();
    std::this_thread::sleep_for(std::chrono::seconds(8));
    const double share = (used() - before) / 8 * 100;
    render.show(project);
    REQUIRE(render.link->send_project(project));
    const auto state = render.wait(false);
    std::fprintf(stderr, "BENCH %s: %.0f%% of one core", name, share);
    for (const auto& o : state.outputs)
        std::fprintf(stderr, " | %llu frames, %llu missed", static_cast<unsigned long long>(o.frames),
                     static_cast<unsigned long long>(o.missed));
    std::fprintf(stderr, "\n");
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        (void)render.ask({false, project.encodes[i].id, {}, project.outputs[i].id});
        std::filesystem::remove(paths[i]);
    }
}

int main() {
    if (!std::getenv("MUNKICAST_TEST_GPU"))
        return 77;
    if (std::getenv("MUNKICAST_BENCH_OUTPUTS")) {
        bench("nvenc h264", {{"nvenc", "h264"}});
        bench("vaapi h264", {{"vaapi", "h264"}});
        bench("nvenc h264 + vaapi hevc", {{"nvenc", "h264"}, {"vaapi", "hevc"}});
        bench("nvenc h264 + nvenc hevc", {{"nvenc", "h264"}, {"nvenc", "hevc"}});
        return 0;
    }
    return ltest::run_all("outputs");
}
