// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What a timeline looks and sounds like, checked against pictures and sounds whose every pixel
// and sample says which one it is.

#include "ltest.hpp"

#include <lcut/media.hpp>
#include <lcut/mix.hpp>
#include <lcut/render.hpp>

#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>

using namespace ldoc;
using lcut::Image;
using lcut::ImagePtr;

namespace {

const std::filesystem::path& folder() {
    static const std::filesystem::path dir = [] {
        const auto d = std::filesystem::temp_directory_path() /
                       ("munkicast-cut-" + std::to_string(std::random_device{}()));
        std::filesystem::create_directories(d);
        return d;
    }();
    return dir;
}

bool ffmpeg(const std::string& args) {
    return std::system((std::string{MUNKICAST_TEST_FFMPEG} + " -v error -y " + args).c_str()) == 0;
}

/// Sixty frames at 30 a second, each one a flat grey that says which it is.
const std::string& counted() {
    static const std::string path = [] {
        const std::string p = (folder() / "counted.mp4").string();
        const bool made = ffmpeg(
            "-f lavfi -i \"nullsrc=s=128x72:r=30:d=2,format=yuv420p,"
            "geq=lum='16+N*3.5':cb=128:cr=128\" -c:v libx264 -crf 1 -g 24 -bf 2 " + p);
        return made ? p : std::string{};
    }();
    return path;
}

/// Four seconds that climb from -1 to 1, so a sample's value is where it came from.
const std::string& ramp() {
    static const std::string path = [] {
        const std::string p = (folder() / "ramp.wav").string();
        const bool made = ffmpeg("-f lavfi -i \"aevalsrc=exprs='t/2-1|t/2-1':s=48000:d=4\" "
                                 "-c:a pcm_f32le " + p);
        return made ? p : std::string{};
    }();
    return path;
}

/// Which frame of `counted()` a picture is.
int frame_number(const Image& image) {
    const auto* px = image.row(image.height / 2) + (image.width / 2) * 4;
    return int(std::lround(px[0] * 219.0 / 255.0 / 3.5));
}

ImagePtr flat(int w, int h, std::array<std::uint8_t, 4> c) {
    auto image = std::make_shared<Image>(w, h);
    for (std::size_t i = 0; i < image->px.size(); ++i)
        image->px[i] = c[i % 4];
    image->opaque = c[3] == 255;
    return image;
}

std::array<int, 4> pixel(const Image& image, int x, int y) {
    const auto* p = image.row(y) + x * 4;
    return {p[0], p[1], p[2], p[3]};
}

Clip clip(const std::string& source, Frame start, Frame length, Frame in = 0) {
    Clip c;
    c.id = Id::generate();
    c.source = source;
    c.name = source;
    c.start = start;
    c.duration = length;
    c.source_in = in;
    return c;
}

Timeline timeline(std::vector<Clip> video, std::vector<Clip> over = {}) {
    Timeline t;
    t.id = Id::generate();
    t.width = 160;
    t.height = 90;
    for (auto* clips : {&video, &over}) {
        Track track;
        track.id = Id::generate();
        track.clips = std::move(*clips);
        t.tracks.push_back(std::move(track));
    }
    return t;
}

/// "red", "green" and so on are those colours; "half" is half see-through white.
lcut::Sources colours() {
    lcut::Sources s;
    s.media = [](const std::string& name, double, int w, int h) -> ImagePtr {
        if (name == "red")
            return flat(w, h, {255, 0, 0, 255});
        if (name == "green")
            return flat(w, h, {0, 255, 0, 255});
        if (name == "grey")
            return flat(w, h, {128, 128, 128, 255});
        if (name == "half")
            return flat(w, h, {128, 128, 128, 128});
        if (name == "square")
            return flat(std::min(w, h), std::min(w, h), {0, 0, 255, 255});
        return nullptr;
    };
    return s;
}

} // namespace

LTEST_CASE(a_frame_is_the_one_asked_for_whatever_order_they_are_asked_in) {
    REQUIRE(!counted().empty());
    lcut::MediaReader media;
    CHECK_NEAR(media.seconds(counted()), 2.0, 0.05);
    const auto check = [&](int n) {
        const auto image = media.frame(counted(), n / 30.0, 128, 72);
        REQUIRE_MSG(image != nullptr, "frame {}", n);
        CHECK_MSG(frame_number(*image) == n, "asked for {}, got {}", n, frame_number(*image));
    };
    for (int n = 0; n < 60; ++n)
        check(n);
    for (int n = 59; n >= 0; --n)
        check(n);
    std::mt19937 random{7};
    for (int i = 0; i < 60; ++i)
        check(int(random() % 60));
    // Every other one, both ways: shuttling at twice the speed.
    for (int n = 0; n < 60; n += 2)
        check(n);
    for (int n = 58; n >= 0; n -= 2)
        check(n);
}

LTEST_CASE(stepping_back_from_somewhere_new_gives_each_frame_in_turn) {
    REQUIRE(!counted().empty());
    // Nothing seen yet, so nothing kept from the way there.
    for (const int from : {59, 47, 23}) {
        lcut::MediaReader media;
        REQUIRE(media.frame(counted(), from / 30.0, 128, 72) != nullptr);
        for (int n = from - 1; n >= 0; --n) {
            const auto image = media.frame(counted(), n / 30.0, 128, 72);
            REQUIRE_MSG(image != nullptr, "frame {}", n);
            CHECK_MSG(frame_number(*image) == n, "back from {}: asked for {}, got {}", from, n,
                      frame_number(*image));
        }
    }
}

LTEST_CASE(a_still_picture_is_there_at_any_time) {
    for (const std::string name : {"still.png", "still.jpg", "still.bmp"}) {
        const std::string p = (folder() / name).string();
        REQUIRE(ffmpeg("-f lavfi -i color=red:s=64x36 -frames:v 1 -update 1 " + p));
        const auto red = [](const Image& i) {
            const auto* px = i.row(18) + 32 * 4;
            return i.width == 64 && px[0] > 235 && px[1] < 20 && px[2] < 20;
        };
        lcut::MediaReader media;
        for (const double at : {0.0, 7.0, 3.0}) {
            const auto image = media.frame(p, at, 64, 36);
            REQUIRE_MSG(image != nullptr, "{} at {}", name, at);
            CHECK_MSG(red(*image), "{} at {}", name, at);
        }
        const auto again = media.glance(p, 0.0, 64, 36);
        REQUIRE_MSG(again != nullptr, "{} at a glance", name);
        lcut::MediaReader other;
        const auto first = other.glance(p, 5.0, 64, 36);
        REQUIRE_MSG(first != nullptr, "{} at a first glance", name);
        CHECK_MSG(red(*again) && red(*first), "{} at a glance", name);
    }
}

LTEST_CASE(a_glance_is_a_picture_from_at_or_before_the_time) {
    lcut::MediaReader media;
    const auto start = media.frame(counted(), 0.0, 128, 72);
    const auto glance = media.glance(counted(), 0.0, 128, 72);
    REQUIRE(start != nullptr);
    REQUIRE(glance != nullptr);
    CHECK(glance->px == start->px);
    REQUIRE(media.glance(counted(), 1.0, 128, 72) != nullptr);
    // And it leaves the reader able to go anywhere exactly again.
    const auto again = media.frame(counted(), 0.0, 128, 72);
    REQUIRE(again != nullptr);
    CHECK(again->px == start->px);
    // Not even from the frames just after the one glanced at.
    for (const int n : {59, 40, 58, 33}) {
        lcut::MediaReader other;
        REQUIRE(other.frame(counted(), n / 30.0, 128, 72) != nullptr);
        REQUIRE(other.glance(counted(), 0.0, 128, 72) != nullptr);
        for (int k = 1; k < 8; ++k) {
            const auto image = other.frame(counted(), k / 30.0, 128, 72);
            REQUIRE(image != nullptr);
            CHECK_MSG(frame_number(*image) == k, "after a glance: asked for {}, got {}", k,
                      frame_number(*image));
        }
    }
    CHECK(media.glance("/no/such/file.mp4", 0.0, 128, 72) == nullptr);
}

LTEST_CASE(before_the_first_frame_and_after_the_last_are_those_frames) {
    lcut::MediaReader media;
    const auto after = media.frame(counted(), 9.0, 128, 72);
    REQUIRE(after != nullptr);
    CHECK_EQ(frame_number(*after), 59);
    const auto before = media.frame(counted(), -1.0, 128, 72);
    REQUIRE(before != nullptr);
    CHECK_EQ(frame_number(*before), 0);
    CHECK(media.frame("/no/such/file.mp4", 0.0, 128, 72) == nullptr);
}

LTEST_CASE(a_picture_is_fitted_to_the_box_and_keeps_its_shape) {
    lcut::MediaReader media;
    const auto image = media.frame(counted(), 0.0, 64, 64);
    REQUIRE(image != nullptr);
    CHECK_EQ(image->width, 64);
    CHECK_EQ(image->height, 36);
    CHECK(image->opaque);
}

LTEST_CASE(a_phones_picture_is_turned_the_right_way_up) {
    // Dark on the left, light on the right, and a note in the file to turn it a quarter.
    const std::string flat_file = (folder() / "side.mp4").string();
    const std::string turned = (folder() / "turned.mp4").string();
    REQUIRE(ffmpeg("-f lavfi -i \"color=black:s=128x64:d=0.2,drawbox=x=64:w=64:h=64:color=white:"
                   "t=fill\" -pix_fmt yuv420p " + flat_file));
    REQUIRE(ffmpeg("-display_rotation -90 -i " + flat_file + " -c copy " + turned));
    lcut::MediaReader media;
    const auto image = media.frame(turned, 0.0, 256, 256);
    REQUIRE(image != nullptr);
    CHECK_EQ(image->width, 64);
    CHECK_EQ(image->height, 128);
    // Turned clockwise, the left goes to the top.
    CHECK(pixel(*image, 32, 16)[0] < 40);
    CHECK(pixel(*image, 32, 112)[0] > 210);
}

LTEST_CASE(sound_comes_out_sample_for_sample) {
    REQUIRE(!ramp().empty());
    lcut::MediaReader media;
    std::array<float, 960> out{};
    for (const double at : {0.0, 1.5, 0.25, 3.0, 0.999}) {
        REQUIRE(media.sound(ramp(), at, 1.0 / 48000, out));
        for (std::size_t i = 0; i < 480; i += 53)
            CHECK_NEAR(out[i * 2], (at + double(i) / 48000) / 2 - 1, 1e-4);
    }
    // Twice as fast, half as fast, and backwards.
    for (const double speed : {2.0, 0.5, -1.0, -1.5}) {
        REQUIRE(media.sound(ramp(), 2.0, speed / 48000, out));
        for (std::size_t i = 0; i < 480; i += 53)
            CHECK_NEAR(out[i * 2 + 1], (2.0 + speed * double(i) / 48000) / 2 - 1, 1e-4);
    }
    // Past the end is silence, not the last sample for ever.
    CHECK(media.sound(ramp(), 6.0, 1.0 / 48000, out));
    CHECK_EQ(out[100], 0.0F);
    CHECK(!media.sound(counted(), 0.0, 1.0 / 48000, out));
}

LTEST_CASE(the_top_track_is_on_top_and_nothing_is_black) {
    const auto sources = colours();
    const Timeline t = timeline({clip("red", 0, 10), clip("red", 20, 10)}, {clip("green", 5, 10)});
    CHECK_EQ(pixel(*lcut::render(t, 2, 160, 90, sources), 80, 45), (std::array{255, 0, 0, 255}));
    CHECK_EQ(pixel(*lcut::render(t, 7, 160, 90, sources), 80, 45), (std::array{0, 255, 0, 255}));
    CHECK_EQ(pixel(*lcut::render(t, 17, 160, 90, sources), 80, 45), (std::array{0, 0, 0, 255}));
    // Another size is the same picture.
    CHECK_EQ(pixel(*lcut::render(t, 7, 80, 45, sources), 40, 20), (std::array{0, 255, 0, 255}));
}

LTEST_CASE(hidden_tracks_and_disabled_clips_are_not_drawn) {
    const auto sources = colours();
    Timeline t = timeline({clip("red", 0, 10)}, {clip("green", 0, 10)});
    t.tracks[1].enabled = false;
    CHECK_EQ(pixel(*lcut::render(t, 2, 160, 90, sources), 80, 45), (std::array{255, 0, 0, 255}));
    t.tracks[1].enabled = true;
    t.tracks[1].clips[0].enabled = false;
    CHECK_EQ(pixel(*lcut::render(t, 2, 160, 90, sources), 80, 45), (std::array{255, 0, 0, 255}));
}

LTEST_CASE(a_square_picture_has_bars_either_side) {
    const Timeline t = timeline({clip("square", 0, 10)});
    const auto image = lcut::render(t, 0, 160, 90, colours());
    CHECK_EQ(pixel(*image, 80, 45)[2], 255);
    CHECK_EQ(pixel(*image, 36, 45)[2], 255);
    CHECK_EQ(pixel(*image, 33, 45)[2], 0);
    CHECK_EQ(pixel(*image, 126, 45)[2], 0);
}

LTEST_CASE(position_zoom_crop_and_rotation_put_a_picture_where_they_say) {
    Timeline t = timeline({clip("red", 0, 10)});
    Clip& c = t.tracks[0].clips[0];
    const auto lit = [&](int x, int y) {
        return pixel(*lcut::render(t, 0, 160, 90, colours()), x, y)[0] > 128;
    };
    // Half the size, in the middle: 40..120 across and 22..67 down.
    c.params["zoom_x"].constant = 0.5;
    c.params["zoom_y"].constant = 0.5;
    CHECK(lit(80, 45) && lit(42, 25) && lit(117, 64));
    CHECK(!lit(37, 45) && !lit(123, 45) && !lit(80, 20) && !lit(80, 70));
    // Right by thirty and up by ten.
    c.params["pos_x"].constant = 30.0;
    c.params["pos_y"].constant = 10.0;
    CHECK(lit(148, 45) && lit(80, 14) && !lit(68, 45) && !lit(110, 60));
    // On its side, it is as tall as it was wide.
    c.params["pos_x"].constant = 0.0;
    c.params["pos_y"].constant = 0.0;
    c.params["rotation"].constant = 90.0;
    CHECK(lit(80, 8) && lit(80, 82) && !lit(50, 45) && !lit(110, 45));
    // Cropped by a quarter of the frame on the left.
    c.params.clear();
    c.params["crop_left"].constant = 40.0;
    CHECK(!lit(37, 45) && lit(43, 45));
    // Turned about its corner rather than its middle, the corner stays put.
    c.params.clear();
    c.params["zoom_x"].constant = 0.5;
    c.params["zoom_y"].constant = 0.5;
    c.params["anchor_x"].constant = -80.0;
    c.params["anchor_y"].constant = 45.0;
    CHECK(lit(2, 2) && lit(77, 42) && !lit(83, 20) && !lit(40, 48));
}

LTEST_CASE(a_flip_is_a_mirror) {
    lcut::Sources sources;
    sources.media = [](const std::string&, double, int w, int h) {
        auto image = std::make_shared<Image>(*flat(w, h, {0, 0, 0, 255}));
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w / 2; ++x)
                image->row(y)[x * 4] = 255;
        return ImagePtr{image};
    };
    Timeline t = timeline({clip("any", 0, 10)});
    CHECK_EQ(pixel(*lcut::render(t, 0, 160, 90, sources), 10, 45)[0], 255);
    t.tracks[0].clips[0].flip_x = true;
    CHECK_EQ(pixel(*lcut::render(t, 0, 160, 90, sources), 10, 45)[0], 0);
    CHECK_EQ(pixel(*lcut::render(t, 0, 160, 90, sources), 150, 45)[0], 255);
}

LTEST_CASE(opacity_fades_and_keyframes_mix_by_as_much_as_they_say) {
    Timeline t = timeline({clip("red", 0, 40)}, {clip("green", 0, 40)});
    Clip& top = t.tracks[1].clips[0];
    const auto green = [&](Frame at) {
        return pixel(*lcut::render(t, at, 160, 90, colours()), 80, 45)[1];
    };
    top.params["opacity"].constant = 50.0;
    CHECK_NEAR(green(5), 128, 2);
    top.params["opacity"].keys = {{0, 0.0, false}, {20, 100.0, false}};
    CHECK_NEAR(green(0), 0, 1);
    CHECK_NEAR(green(5), 64, 2);
    CHECK_NEAR(green(30), 255, 1);
    top.params.clear();
    top.fade_in = 10;
    top.fade_out = 10;
    CHECK(green(0) < 20);
    CHECK_NEAR(green(5), 140, 3);
    CHECK_EQ(green(20), 255);
    CHECK_NEAR(green(34), 140, 3);
    CHECK(green(39) < 20);
}

LTEST_CASE(blend_modes_do_their_sums) {
    Timeline t = timeline({clip("grey", 0, 10)}, {clip("grey", 0, 10)});
    const auto with = [&](BlendMode mode) {
        t.tracks[1].clips[0].blend = mode;
        return pixel(*lcut::render(t, 0, 160, 90, colours()), 80, 45)[0];
    };
    CHECK_NEAR(with(BlendMode::Multiply), 64, 1);
    CHECK_NEAR(with(BlendMode::Screen), 192, 1);
    CHECK_NEAR(with(BlendMode::LinearDodge), 255, 1);
    CHECK_NEAR(with(BlendMode::Subtract), 0, 1);
    CHECK_NEAR(with(BlendMode::Difference), 0, 1);
    CHECK_NEAR(with(BlendMode::Divide), 255, 1);
    CHECK_NEAR(with(BlendMode::Luminosity), 128, 1);
    // A picture that is half there is half mixed in.
    t.tracks[1].clips[0].source = "half";
    CHECK_NEAR(with(BlendMode::LinearDodge), 192, 2);
}

LTEST_CASE(every_transition_starts_with_one_shot_and_ends_with_the_other) {
    Timeline t = timeline({clip("red", 0, 60), clip("green", 60, 60)});
    Clip& in = t.tracks[0].clips[1];
    for (const TransitionKind kind : transition_kinds()) {
        if (kind == TransitionKind::Cut)
            continue;
        in.transition = {kind, 40, TransitionAlign::Centre};
        const auto at = [&](Frame f) {
            return pixel(*lcut::render(t, f, 160, 90, colours()), 60, 40);
        };
        CHECK_EQ(at(39), (std::array{255, 0, 0, 255}));
        CHECK_EQ(at(80), (std::array{0, 255, 0, 255}));
        CHECK_MSG(at(41)[1] < 40, "{} jumped straight in", to_string(kind));
        CHECK_MSG(at(78)[0] < 40, "{} never finished", to_string(kind));
        for (Frame f = 40; f < 80; ++f)
            CHECK_MSG(at(f)[3] == 255, "{} let the background through", to_string(kind));
    }
    in.transition = {TransitionKind::CrossDissolve, 40, TransitionAlign::Centre};
    const auto middle = pixel(*lcut::render(t, 60, 160, 90, colours()), 80, 45);
    CHECK_NEAR(middle[0], 126, 4);
    CHECK_NEAR(middle[1], 129, 4);
}

LTEST_CASE(a_compound_clip_shows_what_is_inside_it) {
    auto inner = std::make_shared<Timeline>(timeline({clip("red", 0, 10), clip("green", 10, 10)}));
    auto sources = colours();
    sources.nested = [inner](const std::string&) { return inner; };
    Timeline t = timeline({clip("inner", 5, 10, 5)});
    t.tracks[0].clips[0].generator = "timeline";
    CHECK_EQ(pixel(*lcut::render(t, 6, 160, 90, sources), 80, 45)[0], 255);
    CHECK_EQ(pixel(*lcut::render(t, 12, 160, 90, sources), 80, 45)[1], 255);
    // One that contains itself stops somewhere.
    inner->tracks[0].clips = {clip("inner", 0, 10)};
    inner->tracks[0].clips[0].generator = "timeline";
    CHECK(lcut::render(t, 6, 160, 90, sources) != nullptr);
}

LTEST_CASE(effects_and_adjustment_clips_change_the_picture) {
    Timeline t = timeline({clip("grey", 0, 10)}, {clip("", 5, 5)});
    Effect e;
    e.id = Id::generate();
    e.type = "filter.color-correction";
    e.params["brightness"] = 0.25;
    t.tracks[1].clips[0].generator = "adjustment";
    t.tracks[1].clips[0].effects = {e};
    const int plain = pixel(*lcut::render(t, 2, 160, 90, colours()), 80, 45)[0];
    const int lifted = pixel(*lcut::render(t, 7, 160, 90, colours()), 80, 45)[0];
    CHECK_EQ(plain, 128);
    CHECK(lifted > plain + 20);
    t.tracks[1].clips[0].params["opacity"].constant = 50.0;
    const int half = pixel(*lcut::render(t, 7, 160, 90, colours()), 80, 45)[0];
    CHECK_NEAR(half, (plain + lifted) / 2.0, 2);
    t.tracks[0].clips[0].effects = {e};
    CHECK_NEAR(pixel(*lcut::render(t, 2, 160, 90, colours()), 80, 45)[0], lifted, 1);
}

LTEST_CASE(two_shots_of_one_file_in_one_picture_are_each_the_right_frame) {
    // As in a dissolve between them: neither may be handed the other's place in the file.
    lcut::MediaReader both;
    lcut::MediaReader alone;
    for (int i = 0; i < 24; ++i) {
        both.next_picture();
        // The later one first, some of the time: whose turn it is must not matter.
        for (const double from : {i % 8 < 4 ? 0.0 : 1.0, i % 8 < 4 ? 1.0 : 0.0}) {
            // One small, as a picture in a picture is, and the other passing where it was.
            const int w = from > 0.0 ? 32 : 64;
            const auto a = both.frame(counted(), from / 3 + i / 30.0, w, w * 9 / 16);
            const auto b = alone.frame(counted(), from / 3 + i / 30.0, w, w * 9 / 16);
            CHECK(a && b && a->px == b->px);
        }
    }
}

LTEST_CASE(a_file_opened_ahead_of_time_gives_the_same_frames) {
    lcut::MediaReader ready;
    lcut::MediaReader plain;
    for (int i = 0; i < 40; ++i) {
        ready.next_picture();
        // Said again and again, as it is while the shot comes nearer, and wanted at the end.
        if (i < 20)
            ready.expect(counted(), 1.0);
        const double at = i < 20 ? i / 30.0 : 1.0 + (i - 20) / 30.0;
        const auto a = ready.frame(counted(), at, 64, 36);
        const auto b = plain.frame(counted(), at, 64, 36);
        CHECK(a && b && a->px == b->px);
    }
    // And one that is not there is no worse for having been said.
    ready.expect("no such file.mp4", 0.0);
    CHECK(!ready.frame("no such file.mp4", 0.0, 64, 36));
}

LTEST_CASE(a_shot_playing_past_where_another_starts_does_not_wait_for_it) {
    lcut::MediaReader media;
    lcut::MediaReader plain;
    // Playing up to and past 1.0, which is also where a later shot of the file is to start.
    for (int i = 0; i < 45; ++i) {
        media.next_picture();
        if (i > 20)
            media.expect(counted(), 1.0);
        const auto a = media.frame(counted(), i / 30.0, 64, 36);
        const auto b = plain.frame(counted(), i / 30.0, 64, 36);
        CHECK(a && b && a->px == b->px);
    }
    // And that shot, when it comes, beside the one still playing.
    for (int i = 0; i < 10; ++i) {
        media.next_picture();
        for (const double at : {1.5 + i / 30.0, 1.0 + i / 30.0}) {
            const auto a = media.frame(counted(), at, 64, 36);
            const auto b = plain.frame(counted(), at, 64, 36);
            CHECK(a && b && a->px == b->px);
        }
    }
}

LTEST_CASE(a_retimed_clip_shows_the_frames_its_speed_says) {
    lcut::MediaReader media;
    lcut::Sources sources;
    sources.media = [&](const std::string& path, double at, int w, int h) {
        return media.frame(path, at, w, h);
    };
    Timeline t = timeline({clip(counted(), 0, 20, 10)});
    t.width = 128;
    t.height = 72;
    Clip& c = t.tracks[0].clips[0];
    const auto shown = [&](Frame at) {
        return frame_number(*lcut::render(t, at, 128, 72, sources));
    };
    CHECK_EQ(shown(0), 10);
    CHECK_EQ(shown(7), 17);
    c.speed = 2.0;
    CHECK_EQ(shown(7), 24);
    c.speed = -1.0;
    c.source_in = 40;
    CHECK_EQ(shown(7), 33);
    c.speed = 0.0;
    CHECK_EQ(shown(19), 40);
    c.speed = 1.0;
    c.source_in = 10;
    c.ramp = {{10, 0.5}};
    CHECK_EQ(shown(16), 23);
}

LTEST_CASE(the_mix_adds_up_gains_pans_mutes_and_fades) {
    lcut::MediaReader media;
    lcut::Mixer mixer;
    const lcut::Sources sources;
    const std::string tone = (folder() / "half.wav").string();
    REQUIRE(ffmpeg("-f lavfi -i \"aevalsrc=exprs='0.5|0.5':s=48000:d=4\" -c:a pcm_f32le " + tone));
    Timeline t = timeline({clip(tone, 0, 60)}, {clip(tone, 30, 60)});
    for (Track& track : t.tracks)
        track.kind = TrackKind::Audio;
    std::array<float, 960> out{};
    std::vector<lcut::Level> levels;
    const auto at = [&](double frame) {
        mixer.mix(t, frame, 30.0 / 48000, out, media, sources, &levels);
        return out[200];
    };
    CHECK_NEAR(at(10), 0.5, 1e-3);
    CHECK_NEAR(at(40), 1.0, 1e-3);
    CHECK_NEAR(at(70), 0.5, 1e-3);
    CHECK_NEAR(at(95), 0.0, 1e-3);
    at(40);
    REQUIRE(levels.size() == 3U);
    CHECK_NEAR(levels[0].left, 0.5, 1e-3);
    CHECK_NEAR(levels[2].right, 1.0, 1e-3);
    // -6 dB is half.
    t.tracks[0].clips[0].gain_db = -6.0206;
    CHECK_NEAR(at(10), 0.25, 1e-3);
    t.tracks[0].gain_db = -6.0206;
    CHECK_NEAR(at(10), 0.125, 1e-3);
    t.tracks[1].muted = true;
    CHECK_NEAR(at(70), 0.0, 1e-3);
    t.tracks[1].muted = false;
    t.tracks[1].solo = true;
    CHECK_NEAR(at(10), 0.0, 1e-3);
    CHECK_NEAR(at(70), 0.5, 1e-3);
    t.tracks[1].solo = false;
    t.tracks[1].pan = -1.0;
    at(70);
    CHECK_NEAR(out[200], 0.5, 1e-3);
    CHECK_NEAR(out[201], 0.0, 1e-3);
    t.tracks[1].pan = 0.0;
    t.tracks[1].clips[0].fade_out = 20;
    CHECK_NEAR(at(80 - 0.0625), 0.25, 5e-3);
}

LTEST_CASE(a_cross_fade_between_like_and_like_cannot_be_heard) {
    lcut::MediaReader media;
    lcut::Mixer mixer;
    const lcut::Sources sources;
    const std::string tone = (folder() / "half.wav").string();
    Timeline t = timeline({clip(tone, 0, 45), clip(tone, 45, 45, 20)});
    t.tracks[0].kind = TrackKind::Audio;
    t.tracks[0].clips[1].transition = {TransitionKind::CrossDissolve, 20, TransitionAlign::Centre};
    std::array<float, 960> out{};
    for (double frame = 30; frame < 60; frame += 0.3) {
        mixer.mix(t, frame, 30.0 / 48000, out, media, sources);
        for (std::size_t i = 0; i < out.size(); i += 97)
            CHECK_NEAR(out[i], 0.5, 2e-3);
    }
}

LTEST_CASE(sound_follows_speed_and_a_clip_starts_on_its_sample) {
    lcut::MediaReader media;
    lcut::Mixer mixer;
    const lcut::Sources sources;
    Timeline t = timeline({clip(ramp(), 30, 60, 30)});
    t.tracks[0].kind = TrackKind::Audio;
    Clip& c = t.tracks[0].clips[0];
    std::array<float, 960> out{};
    const auto value = [&](double frame) {
        mixer.mix(t, frame, 30.0 / 48000, out, media, sources);
        return double(out[0]);
    };
    CHECK_NEAR(value(30), 1.0 / 2 - 1, 1e-3);
    CHECK_NEAR(value(60), 2.0 / 2 - 1, 1e-3);
    c.speed = 1.5;
    CHECK_NEAR(value(60), 2.5 / 2 - 1, 1e-3);
    c.speed = -1.0;
    c.source_in = 90;
    CHECK_NEAR(value(60), 2.0 / 2 - 1, 1e-3);
    // Half a block before it starts, half the block is silent.
    c.speed = 1.0;
    c.source_in = 30;
    mixer.mix(t, 30 - 240 * 30.0 / 48000, 30.0 / 48000, out, media, sources);
    CHECK_EQ(out[2 * 238], 0.0F);
    CHECK_NEAR(out[2 * 242], -0.5, 1e-2);
}

LTEST_MAIN("cut")
