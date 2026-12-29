// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The graphics card's timeline pictures against the processor's, which test_cut.cpp checks.
// Explicit hardware check: MUNKICAST_TEST_GPU=1.

#include "ltest.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <lcut/gpu.hpp>
#include <lcut/media.hpp>
#include <lcut/render.hpp>
#include <random>
#include <string>

using namespace ldoc;
using lcut::Image;
using lcut::ImagePtr;

namespace {

std::shared_ptr<lcut::Gpu> card() {
    static const auto gpu = lcut::Gpu::open();
    return gpu;
}

/// Ramps and edges in every channel, and see-through in places when asked.
ImagePtr pattern(int w, int h, int seed, bool clear) {
    auto image = std::make_shared<Image>(w, h);
    image->opaque = !clear;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            auto* p = image->row(y) + x * 4;
            const int a = clear ? std::min(255, (x * 3 + y * 5 + seed) % 320) : 255;
            const int c[3] = {(x * 255 / w + seed) % 256, y * 255 / h,
                              ((x / 16 + y / 16 + seed) % 2) * 200 + 20};
            for (int k = 0; k < 3; ++k)
                p[k] = std::uint8_t((c[k] * a + 127) / 255);
            p[3] = std::uint8_t(a);
        }
    return image;
}

lcut::Sources sources() {
    static const ImagePtr a = pattern(320, 180, 0, false);
    static const ImagePtr b = pattern(320, 180, 90, false);
    static const ImagePtr c = pattern(200, 180, 40, true);
    lcut::Sources s;
    s.media = [](const std::string& name, double, int, int) {
        return name == "a" ? a : name == "b" ? b : c;
    };
    return s;
}

Clip clip(const std::string& source, Frame start, Frame length) {
    Clip c;
    c.id = Id::generate();
    c.source = source;
    c.start = start;
    c.duration = length;
    return c;
}

Timeline timeline(std::vector<Clip> video, std::vector<Clip> over = {}) {
    Timeline t;
    t.id = Id::generate();
    t.width = 320;
    t.height = 180;
    for (auto* clips : {&video, &over}) {
        Track track;
        track.id = Id::generate();
        track.clips = std::move(*clips);
        t.tracks.push_back(std::move(track));
    }
    return t;
}

struct Apart {
    double mean = 0.0;
    /// Share of samples more than a few steps out.
    double far = 0.0;
};

Apart apart(const Image& a, const Image& b) {
    Apart out;
    if (a.px.size() != b.px.size() || a.px.empty())
        return {999.0, 1.0};
    for (std::size_t i = 0; i < a.px.size(); ++i) {
        const int d = std::abs(int(a.px[i]) - int(b.px[i]));
        out.mean += d;
        out.far += d > 4;
    }
    out.mean /= double(a.px.size());
    out.far /= double(a.px.size());
    return out;
}

void same(const Timeline& t, Frame at, const std::string& what, double far = 0.002) {
    const auto left = lcut::render(t, at, 320, 180, sources());
    const auto right =
        lcut::render(t, at, 320, 180, sources(), {.gpu = card().get(), .to_memory = true});
    REQUIRE_MSG(left && right, "{}: nothing came back", what);
    const Apart d = apart(*left, *right);
    CHECK_MSG(d.mean < 0.6 && d.far <= far, "{}: {:.3f} apart, {:.2f}% far", what, d.mean,
              d.far * 100.0);
}

std::filesystem::path made(const std::string& name, const std::string& args) {
    static const auto dir = std::filesystem::temp_directory_path() /
                            ("munkicast-cut-gpu-" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir);
    const auto path = dir / name;
    std::string command = std::string("\"") + MUNKICAST_TEST_FFMPEG +
                          "\" -v error -y -f lavfi -i " + args + " \"" + path.string() + "\"";
#ifdef _WIN32
    // cmd /c otherwise strips the first and last quotes from this command.
    command = "\"" + command + "\"";
#endif
    if (std::system(command.c_str()) != 0)
        return {};
    return path;
}

} // namespace

LTEST_CASE(every_blend_mode_is_the_same_picture) {
    Timeline t = timeline({clip("a", 0, 10)}, {clip("clear", 0, 10)});
    for (int mode = 0; mode <= int(BlendMode::Luminosity); ++mode) {
        t.tracks[1].clips[0].blend = BlendMode(mode);
        // All or nothing at a line through the picture, and rounding decides which side.
        same(t, 2, "blend " + std::to_string(mode), mode == int(BlendMode::HardMix) ? 0.03 : 0.01);
        t.tracks[1].clips[0].params["opacity"].constant = 40.0;
        same(t, 2, "blend at 40% " + std::to_string(mode),
             mode == int(BlendMode::HardMix) ? 0.03 : 0.01);
        t.tracks[1].clips[0].params.erase("opacity");
    }
}

LTEST_CASE(every_transition_is_the_same_picture) {
    Timeline t = timeline({clip("a", 0, 30), clip("b", 30, 30)});
    for (const TransitionKind kind : transition_kinds()) {
        if (kind == TransitionKind::Cut)
            continue;
        t.tracks[0].clips[1].transition = {kind, 20, TransitionAlign::Centre};
        for (const Frame at : {20, 24, 30, 35, 39})
            same(t, at, std::string(to_string(kind)) + " at " + std::to_string(at));
    }
}

LTEST_CASE(pictures_are_put_in_the_same_place) {
    Timeline t = timeline({clip("a", 0, 10)}, {clip("clear", 0, 10)});
    auto& p = t.tracks[1].clips[0].params;
    const auto with = [&](std::initializer_list<std::pair<const char*, double>> set,
                          const char* what) {
        p.clear();
        for (const auto& [name, value] : set)
            p[name].constant = value;
        same(t, 2, what, 0.01);
    };
    with({}, "as it is");
    with({{"zoom_x", 0.4}, {"zoom_y", 0.4}, {"pos_x", 60.0}, {"pos_y", 30.0}}, "small and moved");
    with({{"zoom_x", 2.3}, {"zoom_y", 1.7}}, "large");
    with({{"rotation", 27.0}, {"anchor_x", 20.0}, {"anchor_y", -12.0}}, "turned");
    with({{"crop_left", 31.0}, {"crop_top", 12.0}, {"crop_right", 40.0}, {"crop_soft", 14.0}},
         "cropped");
    with({{"zoom_x", 0.7},
          {"zoom_y", 0.9},
          {"rotation", -80.0},
          {"crop_bottom", 25.0},
          {"opacity", 60.0}},
         "all of it");
    p.clear();
    t.tracks[1].clips[0].flip_x = t.tracks[1].clips[0].flip_y = true;
    same(t, 2, "both ways round", 0.01);

    const auto opaque = pattern(64, 36, 17, false);
    lcut::Placement whole;
    whole.right = 64;
    whole.bottom = 36;
    auto canvas = card()->canvas(64, 36);
    card()->place(canvas, *opaque, whole);
    REQUIRE(card()->finish(canvas, true));
    CHECK(canvas.px == opaque->px);
    card()->place(canvas, canvas, whole);
    REQUIRE(card()->finish(canvas, true));
    CHECK(canvas.px == opaque->px);
}

LTEST_CASE(effects_are_the_same_picture) {
    const std::vector<std::pair<std::string, std::map<std::string, ParamValue>>> all{
        {"filter.color-correction",
         {{"brightness", 0.1},
          {"contrast", 0.3},
          {"saturation", 0.8},
          {"hue_shift", 40.0},
          {"gamma", 0.4}}},
        {"filter.color-key", {}},
        {"filter.chroma-key", {}},
        {"filter.luma-key", {{"luma_min", 0.3}, {"luma_min_smooth", 0.2}}},
        {"filter.sharpen", {{"sharpness", 0.3}}},
        {"filter.hdr-tonemap", {}},
        {"filter.sdr-white", {}},
        {"filter.crop", {}},
        {"filter.scroll", {}},
        {"filter.video-delay", {}}};
    for (const auto& [type, params] : all) {
        Effect e;
        e.id = Id::generate();
        e.type = type;
        for (const auto& [name, value] : params)
            e.params[name] = value;
        Timeline on = timeline({clip("a", 0, 10)}, {clip("clear", 0, 10)});
        on.tracks[1].clips[0].effects = {e};
        same(on, 2, type, 0.01);
        Timeline over = timeline({clip("b", 0, 10)}, {clip("", 0, 10)});
        over.tracks[1].clips[0].generator = "adjustment";
        over.tracks[1].clips[0].effects = {e};
        same(over, 2, type + " over everything", 0.01);
    }
}

LTEST_CASE(files_of_every_layout_are_the_same_picture) {
    const std::string source = "testsrc2=s=640x360:r=30:d=1";

    struct File {
        const char* name;
        std::string args;
        int turns = 0;
    };

    const std::vector<File> files{
        {"h264.mp4", source + " -c:v libx264 -pix_fmt yuv420p -g 15 -bf 2"},
        {"h264-full.mp4", source + " -vf scale=out_range=pc -color_range pc -c:v libx264 "
                                   "-pix_fmt yuv420p"},
        {"h264-odd.mp4", "testsrc2=s=642x358:r=30:d=1 -c:v libx264 -pix_fmt yuv420p"},
        {"h264-422.mp4", source + " -c:v libx264 -pix_fmt yuv422p"},
        {"h264-444.mp4", source + " -c:v libx264 -pix_fmt yuv444p"},
        {"h265.mp4", source + " -c:v libx265 -x265-params log-level=error -pix_fmt yuv420p"},
        {"h265-ten.mp4",
         source + " -c:v libx265 -x265-params log-level=error -pix_fmt yuv420p10le"},
        {"h265-422.mp4",
         source + " -c:v libx265 -x265-params log-level=error -pix_fmt yuv422p10le"},
        {"h264-hd.mp4", "testsrc2=s=1920x1080:r=30:d=1 -c:v libx264 -pix_fmt yuv420p"},
        {"vp9.webm", source + " -c:v libvpx-vp9 -deadline realtime -cpu-used 8"},
        {"prores.mov", source + " -c:v prores_ks -pix_fmt yuv422p10le"},
        {"mjpeg.mov", source + " -c:v mjpeg -q:v 3 -pix_fmt yuvj420p"},
        {"tall.mp4", source + " -vf setsar=4/3 -c:v libx264 -pix_fmt yuv420p"},
        {"clear.mov", source + " -vf format=rgba,colorchannelmixer=aa=0.5 -c:v qtrle"},
        {"still.png", "testsrc2=s=300x200 -frames:v 1"}};
    for (const File& f : files) {
        const auto path = made(f.name, f.args);
        if (path.empty()) {
            std::fprintf(stderr, "       %s could not be made here\n", f.name);
            continue;
        }
        lcut::MediaReader here;
        lcut::MediaReader there(card());
        for (const auto& [w, h] : {std::pair{640, 360}, {240, 135}}) {
            // On, back, and somewhere else: seeking is where decoders differ.
            for (const double at : {0.0, 0.1, 0.6, 0.3}) {
                const auto a = here.frame(path.string(), at, w, h);
                const auto b = there.frame(path.string(), at, w, h);
                REQUIRE_MSG(a && b, "{} at {}: no picture", f.name, at);
                Image back = *b;
                REQUIRE(card()->finish(back, true));
                const Apart d = apart(*a, back);
                CHECK_MSG(d.mean < 1.0 && d.far < 0.03,
                          "{} at {}, {} wide: {:.3f} apart, {:.2f}% far", f.name, at, w, d.mean,
                          d.far * 100.0);
            }
        }
    }
}

int main() {
    if (!std::getenv("MUNKICAST_TEST_GPU"))
        return 77;
    if (!card()) {
        std::fprintf(stderr, "no card that can\n");
        return 1;
    }
    return ltest::run_all("cut on the GPU");
}
