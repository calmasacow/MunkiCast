// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ltest.hpp"
#include <lcomp/metal.hpp>
#include <algorithm>
#include <chrono>
#include <cstdlib>

namespace {
lcomp::DrawPlan plan(int w = 40, int h = 30) {
    lcomp::DrawPlan p;
    p.width = w; p.height = h;
    p.status = lcomp::PictureStatus::Complete;
    return p;
}
lcomp::DrawOp colour(lcomp::DrawRect rect, ldoc::Rgba value) {
    lcomp::DrawOp op;
    op.rect = rect; op.colour = value;
    return op;
}
lcomp::DrawOp image() {
    lcomp::DrawOp op;
    op.rect = {-3, 2, 39, 28};
    op.image.width = 17; op.image.height = 11; op.image.stride = 17 * 4;
    op.image.pixels.resize(17 * 11 * 4);
    for (int y = 0; y < 11; ++y)
        for (int x = 0; x < 17; ++x) {
            auto* pixel = op.image.pixels.data() + (y * 17 + x) * 4;
            pixel[0] = static_cast<std::uint8_t>(x * 15);
            pixel[1] = static_cast<std::uint8_t>(y * 23);
            pixel[2] = 97;
            pixel[3] = static_cast<std::uint8_t>((x % 3) * 127);
        }
    return op;
}
void compare(const lcomp::Picture& gpu, const lcomp::Picture& cpu) {
    REQUIRE(gpu.width == cpu.width && gpu.height == cpu.height && gpu.stride == cpu.stride);
    REQUIRE(gpu.status == cpu.status && gpu.gaps.size() == cpu.gaps.size());
    REQUIRE(gpu.pixels.size() == cpu.pixels.size());
    int difference = 0;
    for (std::size_t i = 0; i < cpu.pixels.size(); ++i)
        difference = std::max(difference, std::abs(int(gpu.pixels[i]) - int(cpu.pixels[i])));
    CHECK_MSG(difference <= 3, "Metal/CPU pixel difference is {}", difference);
}
}

LTEST_CASE(metal_matches_cpu_for_blends_crops_rotations_bgra_and_isolated_scenes) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    for (auto blend : {ldoc::BlendMode::Normal, ldoc::BlendMode::LinearDodge,
                       ldoc::BlendMode::Subtract, ldoc::BlendMode::Screen,
                       ldoc::BlendMode::Multiply, ldoc::BlendMode::Lighten,
                       ldoc::BlendMode::Darken}) {
        for (int quarter = 0; quarter < 4; ++quarter) {
            for (int flips = 0; flips < 4; ++flips) {
                auto p = plan();
                p.ops.push_back(colour({0, 0, 40, 30}, ldoc::Rgba::from_srgb8(36, 108, 190)));
                auto nested = plan(40, 30);
                nested.ops.push_back(colour({3, 6, 32, 29}, {0.3, 0.1, 0.5, .4}));
                auto pixels = image();
                pixels.quarter = quarter;
                pixels.flip_x = (flips & 1) != 0; pixels.flip_y = (flips & 2) != 0;
                pixels.bgra = (flips & 1) != 0;
                pixels.crop = {1, 2, 3, 1};
                pixels.opacity = .65;
                pixels.blend = blend;
                nested.ops.push_back(pixels);
                lcomp::DrawOp group;
                group.rect = {-2, 1, 36, 32};
                group.opacity = .8;
                group.nested = std::make_shared<lcomp::DrawPlan>(nested);
                p.ops.push_back(group);
                p.gaps.push_back({ldoc::Id::generate(), "Missing", lcomp::GapReason::NoFrame});
                p.status = lcomp::PictureStatus::Partial;
                lcomp::Picture full;
                auto out = gpu->render(p, 19, error, &full);
                REQUIRE_MSG(out, "{}", error);
                compare(full, lcomp::execute_cpu(p));
                compare(*out, lcomp::preview_size(lcomp::execute_cpu(p), 19));
            }
        }
    }
}

LTEST_CASE(metal_keeps_empty_canvas_black_and_rejects_invalid_inputs_and_cpu_filters) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    auto p = plan();
    p.status = lcomp::PictureStatus::NoProgram;
    auto out = gpu->render(p, 0, error);
    REQUIRE_MSG(out, "{}", error);
    compare(*out, lcomp::execute_cpu(p));
    p.ops.push_back(image());
    p.ops[0].image.pixels.resize(3);
    CHECK(!gpu->render(p, 0, error));
    CHECK(!error.empty());
    p = plan(); p.width = 0;
    CHECK(!gpu->render(p, 0, error));
    p = plan();
    p.filters.push_back({});
    CHECK(!lcomp::MetalCompositor::supports(p));
    CHECK(!gpu->render(p, 0, error));
    p = plan();
    p.status = lcomp::PictureStatus::Unsupported;
    out = gpu->render(p, 0, error);
    REQUIRE(out);
    CHECK(out->pixels.empty());
    // Failed submissions must not poison reusable textures on the next frame.
    p = plan(65, 49);
    out = gpu->render(p, 17, error);
    REQUIRE_MSG(out, "{}", error);
    compare(*out, lcomp::preview_size(lcomp::execute_cpu(p), 17));
}

LTEST_CASE(metal_composes_1080p_with_reusable_textures) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    auto p = plan(1920, 1080);
    p.ops.push_back(colour({0, 0, 1920, 1080}, {0.1, 0.3, 0.5, 1}));
    auto pixels = image(); pixels.rect = {0, 0, 1920, 1080};
    pixels.image.width = 1920; pixels.image.height = 1080; pixels.image.stride = 1920 * 4;
    pixels.image.pixels.assign(1920 * 1080 * 4, 255);
    pixels.bgra = true;
    for (std::size_t i = 0; i < pixels.image.pixels.size(); i += 4) {
        pixels.image.pixels[i] = 70;
        pixels.image.pixels[i + 1] = 125;
    }
    p.ops.push_back(std::move(pixels));
    p.ops.push_back(colour({20, 20, 600, 120}, {0.7, 0.1, 0.1, .75}));
    std::vector<double> times;
    for (int i = 0; i < 65; ++i) {
        p.ops[1].image.pixels[0] = static_cast<std::uint8_t>(i);
        const auto start = std::chrono::steady_clock::now();
        lcomp::Picture full;
        auto out = gpu->render(p, 960, error, &full);
        REQUIRE_MSG(out, "{}", error);
        CHECK(out->width == 960 && out->height == 540);
        CHECK(full.width == 1920 && full.height == 1080);
        CHECK(std::abs(int(full.pixels[2]) - i) <= 1);
        if (i == 0) compare(full, lcomp::execute_cpu(p));
        if (i >= 5) times.push_back(std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count());
    }
    std::ranges::sort(times);
    std::fprintf(stderr, "       Metal 1080p compose + preview/full readback: median %.2f ms, p95 %.2f ms\n",
                 times[times.size() / 2], times[times.size() * 95 / 100]);
}

LTEST_MAIN("metal")
