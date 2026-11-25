// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ltest.hpp"
#include <lcomp/filters.hpp>
#include <lcomp/metal.hpp>
#include <lencode/encoder.hpp>
#include <CoreVideo/CoreVideo.h>
#undef nil
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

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

LTEST_CASE(metal_keeps_empty_canvas_black_and_rejects_invalid_inputs_and_device_images) {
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
    p.ops.push_back(image());
    p.ops[0].device_image = &p;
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

namespace {
ldoc::Project show(int width = 16, int height = 16) {
    auto p = ldoc::make_default_project("Metal filter check");
    p.canvases[0].width = width;
    p.canvases[0].height = height;
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.type = "source.screen";
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "screen");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    node.layout.fit = ldoc::FitMode::Stretch;
    node.layout.size = {1.0, 1.0}; // The whole canvas, whatever its size (ADR-0070).
    ldoc::Scene scene;
    scene.id = ldoc::Id::generate();
    scene.canvas = p.canvases[0].id;
    scene.roots = {node};
    p.sources = {source};
    p.scenes = {scene};
    p.decks[0].program_scene = scene.id;
    return p;
}
std::vector<std::uint8_t> gradient() {
    std::vector<std::uint8_t> pixels(16 * 16 * 4);
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i] = static_cast<std::uint8_t>(i % 251);
        pixels[i + 1] = 100;
        pixels[i + 2] = 180;
        pixels[i + 3] = 255;
    }
    return pixels;
}
} // namespace

LTEST_CASE(metal_runs_every_stock_video_filter_like_the_cpu) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    const auto pixels = gradient();
    const lcomp::FrameSource frames = [&](const auto&) {
        return lcomp::CapturedPicture{16, 16, pixels.data(), pixels.size()};
    };
    for (const auto& info : lcomp::filter_catalog()) {
        if (info.audio) continue;
        auto p = show();
        ldoc::Effect effect;
        effect.id = ldoc::Id::generate();
        effect.type = info.type;
        for (const auto& f : info.fields) effect.params[f.key] = f.value;
        if (info.type == "filter.mask")
            effect.params["path"] = std::string(MUNKICAST_IMAGE_FIXTURES) + "/two.png";
        if (info.type == "filter.lut")
            effect.params["path"] = std::string(MUNKICAST_IMAGE_FIXTURES) + "/identity.cube";
        if (info.type == "filter.scale") {
            effect.params["width"] = std::int64_t{8};
            effect.params["height"] = std::int64_t{12};
        }
        if (info.type == "filter.crop") {
            effect.params["left"] = std::int64_t{2};
            effect.params["top"] = std::int64_t{-2};
        }
        if (info.type == "filter.color-correction") effect.params["brightness"] = 0.125;
        for (int owner = 0; owner < 3; ++owner) {
            p.sources[0].effects.clear();
            p.scenes[0].effects.clear();
            p.scenes[0].roots[0].effects.clear();
            if (owner == 0) p.sources[0].effects = {effect};
            else if (owner == 1) p.scenes[0].effects = {effect};
            else p.scenes[0].roots[0].effects = {effect};
            const auto plan = lcomp::plan_canvas(p, p.canvases[0].id, frames);
            REQUIRE(plan.gaps.empty());
            REQUIRE(lcomp::MetalCompositor::supports(plan));
            const auto image = gpu->render(plan, 0, error);
            REQUIRE_MSG(image, "{}: {}", info.type, error);
            compare(*image, lcomp::execute_cpu(plan));
        }
    }
}

LTEST_CASE(metal_sampling_modes_and_key_adjustments_match_cpu) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    const auto pixels = gradient();
    const lcomp::FrameSource frames = [&](const auto&) {
        return lcomp::CapturedPicture{16, 16, pixels.data(), pixels.size()};
    };
    for (const auto* sampling : {"point", "bilinear", "bicubic", "lanczos", "area"})
        for (const auto size : {8, 23}) {
            auto p = show(size, size);
            ldoc::Effect effect;
            effect.id = ldoc::Id::generate();
            effect.type = "filter.scale";
            effect.params["width"] = std::int64_t{size};
            effect.params["height"] = std::int64_t{size};
            effect.params["sampling"] = std::string(sampling);
            p.sources[0].effects = {effect};
            const auto plan = lcomp::plan_canvas(p, p.canvases[0].id, frames);
            const auto image = gpu->render(plan, 0, error);
            REQUIRE_MSG(image, "{}", error);
            compare(*image, lcomp::execute_cpu(plan));
        }
    for (const auto* type : {"filter.color-key", "filter.chroma-key"}) {
        auto p = show();
        ldoc::Effect effect;
        effect.id = ldoc::Id::generate();
        effect.type = type;
        effect.params["opacity"] = 0.8;
        effect.params["contrast"] = -0.2;
        effect.params["brightness"] = 0.1;
        effect.params["gamma"] = 0.3;
        p.sources[0].effects = {effect};
        const auto plan = lcomp::plan_canvas(p, p.canvases[0].id, frames);
        const auto image = gpu->render(plan, 0, error);
        REQUIRE_MSG(image, "{}", error);
        compare(*image, lcomp::execute_cpu(plan));
    }
}

LTEST_CASE(metal_video_delay_uses_prior_frames_and_scroll_advances) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    auto p = show(4, 4);
    std::vector<std::uint8_t> pixels(4 * 4 * 4, 0);
    for (std::size_t i = 0; i < pixels.size(); i += 4) { pixels[i + 2] = 255; pixels[i + 3] = 255; }
    const lcomp::FrameSource frames = [&](const auto&) {
        return lcomp::CapturedPicture{4, 4, pixels.data(), pixels.size()};
    };
    ldoc::Effect delay;
    delay.id = ldoc::Id::generate();
    delay.type = "filter.render-delay";
    delay.params["delay_ms"] = std::int64_t{100};
    p.sources[0].effects = {delay};
    auto first = lcomp::plan_canvas(p, p.canvases[0].id, frames);
    first.time_ns = 1000000000;
    const auto initial = gpu->render(first, 0, error);
    REQUIRE_MSG(initial, "{}", error);
    compare(*initial, lcomp::execute_cpu(first));
    CHECK(!initial->gaps.empty());
    for (std::size_t i = 0; i < pixels.size(); i += 4) { pixels[i] = 255; pixels[i + 2] = 0; }
    auto next = lcomp::plan_canvas(p, p.canvases[0].id, frames);
    next.time_ns = 1100000000;
    const auto second = gpu->render(next, 0, error);
    REQUIRE_MSG(second, "{}", error);
    compare(*second, lcomp::execute_cpu(next));
    CHECK(second->gaps.empty());
    CHECK(second->pixels[0] > 240 && second->pixels[2] < 10);
    ldoc::Effect scroll;
    scroll.id = ldoc::Id::generate();
    scroll.type = "filter.scroll";
    scroll.params["speed_x"] = 1.0;
    scroll.params["loop"] = false;
    p.sources[0].effects = {scroll};
    first = lcomp::plan_canvas(p, p.canvases[0].id, frames);
    first.time_ns = 2000000000;
    const auto start = gpu->render(first, 0, error);
    REQUIRE_MSG(start, "{}", error);
    compare(*start, lcomp::execute_cpu(first));
    next = lcomp::plan_canvas(p, p.canvases[0].id, frames);
    next.time_ns = 3000000000;
    const auto moved = gpu->render(next, 0, error);
    REQUIRE_MSG(moved, "{}", error);
    compare(*moved, lcomp::execute_cpu(next));
    CHECK_EQ(moved->pixels[2], 0);
    CHECK(moved->pixels[6] > 240);
}

LTEST_CASE(metal_keeps_immutable_uploads_and_follows_new_owners) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    auto p = plan(17, 11);
    auto op = image();
    op.rect = {0, 0, 17, 11};
    auto owned = std::make_shared<std::vector<std::uint8_t>>(op.image.pixels);
    op.image.borrowed = owned->data();
    op.image.owner = owned;
    p.ops.push_back(op);
    auto out = gpu->render(p, 0, error);
    REQUIRE_MSG(out, "{}", error);
    const auto expected = lcomp::execute_cpu(p);
    compare(*out, expected);
    // Same owner: immutable pixels are not re-read, even if the borrowed buffer is scribbled.
    std::ranges::fill(*owned, 0);
    out = gpu->render(p, 0, error);
    REQUIRE_MSG(out, "{}", error);
    compare(*out, expected);
    // A new owner is a new picture and uploads.
    auto replaced = std::make_shared<std::vector<std::uint8_t>>(owned->size(), 255);
    p.ops[0].image.borrowed = replaced->data();
    p.ops[0].image.owner = replaced;
    out = gpu->render(p, 0, error);
    REQUIRE_MSG(out, "{}", error);
    compare(*out, lcomp::execute_cpu(p));
}

LTEST_CASE(metal_converts_camera_yuv_like_swscale) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    constexpr int w = 16, h = 8;
    auto p = show(w, h);
    constexpr std::size_t n = w * h;
    std::vector<std::uint8_t> luma(n), u(n / 4), v(n / 4);
    for (std::size_t i = 0; i < n; ++i) luma[i] = static_cast<std::uint8_t>(16 + i * 219 / n);
    for (std::size_t i = 0; i < n / 4; ++i) {
        u[i] = static_cast<std::uint8_t>(40 + i * 5);
        v[i] = static_cast<std::uint8_t>(200 - i * 4);
    }
    for (const auto layout : {AV_PIX_FMT_YUYV422, AV_PIX_FMT_YUV420P, AV_PIX_FMT_NV12})
        for (const int matrix : {0, 1, 2, 3}) {
            std::vector<std::uint8_t> planes;
            if (layout == AV_PIX_FMT_YUYV422)
                for (std::size_t y = 0; y < h; ++y)
                    for (std::size_t x = 0; x < w; x += 2) {
                        const std::size_t c = (y / 2) * (w / 2) + x / 2;
                        planes.insert(planes.end(), {luma[y * w + x], u[c], luma[y * w + x + 1], v[c]});
                    }
            else {
                planes = luma;
                if (layout == AV_PIX_FMT_YUV420P) {
                    planes.insert(planes.end(), u.begin(), u.end());
                    planes.insert(planes.end(), v.begin(), v.end());
                } else
                    for (std::size_t i = 0; i < u.size(); ++i) planes.insert(planes.end(), {u[i], v[i]});
            }
            // swscale's NV12 chroma interpolation differs from its I420 path; compare to I420.
            const auto reference = layout == AV_PIX_FMT_NV12 ? AV_PIX_FMT_YUV420P : layout;
            std::vector<std::uint8_t> bgra(n * 4);
            auto* sws = sws_getContext(w, h, reference, w, h, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr,
                                       nullptr, nullptr);
            REQUIRE(sws);
            const auto* coefficients = sws_getCoefficients(matrix & 1 ? SWS_CS_ITU709 : SWS_CS_ITU601);
            REQUIRE(sws_setColorspaceDetails(sws, coefficients, matrix >> 1, coefficients, 1, 0,
                                             1 << 16, 1 << 16) >= 0);
            const std::uint8_t* src[4] = {planes.data(), nullptr, nullptr, nullptr};
            int stride[4] = {layout == AV_PIX_FMT_YUYV422 ? w * 2 : w, 0, 0, 0};
            if (layout == AV_PIX_FMT_YUV420P) {
                src[1] = planes.data() + n;
                src[2] = src[1] + n / 4;
                stride[1] = stride[2] = w / 2;
            } else if (layout == AV_PIX_FMT_NV12) {
                src[0] = luma.data(); src[1] = u.data(); src[2] = v.data();
                stride[1] = stride[2] = w / 2;
            }
            std::uint8_t* dst[4] = {bgra.data(), nullptr, nullptr, nullptr};
            int dst_stride[4] = {w * 4, 0, 0, 0};
            REQUIRE(sws_scale(sws, src, stride, 0, h, dst, dst_stride) == h);
            sws_freeContext(sws);
            const auto cpu_plan = lcomp::plan_canvas(p, p.canvases[0].id, [&](const auto&) {
                return lcomp::CapturedPicture{w, h, bgra.data(), bgra.size(), nullptr};
            });
            const auto gpu_plan = lcomp::plan_canvas(p, p.canvases[0].id, [&](const auto&) {
                lcomp::CapturedPicture picture{w, h, planes.data(), planes.size(), nullptr};
                picture.yuv = layout == AV_PIX_FMT_YUYV422 ? 1 : layout == AV_PIX_FMT_YUV420P ? 2 : 3;
                picture.yuv_matrix = static_cast<std::uint8_t>(matrix);
                return picture;
            });
            REQUIRE(lcomp::MetalCompositor::supports(gpu_plan));
            const auto result = gpu->render(gpu_plan, 0, error);
            REQUIRE_MSG(result, "{}", error);
            // Bilinear vs nearest chroma upsampling agree to rounding within flat chroma blocks.
            const auto cpu = lcomp::execute_cpu(cpu_plan);
            REQUIRE(cpu.pixels.size() == result->pixels.size());
            int maximum = 0;
            for (std::size_t i = 0; i < cpu.pixels.size(); ++i)
                maximum = std::max(maximum, std::abs(int(cpu.pixels[i]) - int(result->pixels[i])));
            CHECK_MSG(maximum <= 24, "layout {} matrix {}: max channel error {}", int(layout), matrix, maximum);
        }
    // A filtered, letterboxed YUV source converts before the filter.
    std::vector<std::uint8_t> planes(n * 3 / 2, 128);
    for (std::size_t i = 0; i < n; ++i) planes[i] = static_cast<std::uint8_t>(16 + i * 219 / n);
    ldoc::Effect scale;
    scale.id = ldoc::Id::generate();
    scale.type = "filter.scale";
    scale.params["width"] = std::int64_t{8};
    scale.params["height"] = std::int64_t{8};
    scale.params["sampling"] = std::string("bilinear");
    p.sources[0].effects = {scale};
    const auto plan = lcomp::plan_canvas(p, p.canvases[0].id, [&](const auto&) {
        lcomp::CapturedPicture picture{w, h, planes.data(), planes.size(), nullptr};
        picture.yuv = 3;
        picture.yuv_matrix = 1;
        return picture;
    });
    const auto result = gpu->render(plan, 0, error);
    REQUIRE_MSG(result, "{}", error);
    // Neutral chroma: grey levels rise left to right.
    CHECK(result->pixels[0] == result->pixels[1] || std::abs(int(result->pixels[0]) - int(result->pixels[1])) <= 2);
    CHECK(result->pixels[(w - 1) * 4] > result->pixels[0]);
}

LTEST_CASE(metal_maps_oversized_rects_like_the_cpu) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    // A source zoomed far past the canvas: dest * src exceeds 32 bits, so the 64-bit path runs.
    for (const int scale : {1, 3000, 900000}) {
        auto p = plan(40, 30);
        auto op = image();
        op.rect = {-17 * scale + 5, -11 * scale + 3, 17 * scale + 5, 11 * scale + 3};
        op.quarter = scale == 3000 ? 1 : 0;
        op.flip_x = scale == 900000;
        p.ops.push_back(std::move(op));
        const auto out = gpu->render(p, 0, error);
        REQUIRE_MSG(out, "{}", error);
        compare(*out, lcomp::execute_cpu(p));
    }
}

LTEST_CASE(metal_samples_capture_iosurfaces_like_copied_planes) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    constexpr int w = 64, h = 36;
    std::vector<std::uint8_t> planes(w * h * 3 / 2);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) planes[y * w + x] = static_cast<std::uint8_t>(16 + (x * 3 + y * 2) % 220);
    for (int i = 0; i < w * h / 2; i += 2) {
        planes[w * h + i] = static_cast<std::uint8_t>(60 + i % 120);
        planes[w * h + i + 1] = static_cast<std::uint8_t>(200 - i % 140);
    }
    for (const auto type : {kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            kCVPixelFormatType_420YpCbCr8BiPlanarFullRange}) {
        CVPixelBufferRef buffer = nullptr;
        const void* keys[] = {kCVPixelBufferIOSurfacePropertiesKey, kCVPixelBufferMetalCompatibilityKey};
        auto empty = CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                        &kCFTypeDictionaryValueCallBacks);
        const void* values[] = {empty, kCFBooleanTrue};
        auto attributes = CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);
        REQUIRE(CVPixelBufferCreate(nullptr, w, h, type, attributes, &buffer) == kCVReturnSuccess);
        CFRelease(attributes); CFRelease(empty);
        struct Release { CVPixelBufferRef b; ~Release() { CVPixelBufferRelease(b); } } release{buffer};
        // Padded rows, as AVFoundation delivers them.
        REQUIRE(CVPixelBufferLockBaseAddress(buffer, 0) == kCVReturnSuccess);
        for (std::size_t plane = 0; plane < 2; ++plane) {
            auto* to = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(buffer, plane));
            const auto stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
            const auto rows = CVPixelBufferGetHeightOfPlane(buffer, plane);
            for (std::size_t y = 0; y < rows; ++y)
                std::memcpy(to + y * stride, planes.data() + (plane ? w * h : 0) + y * w, w);
        }
        CVPixelBufferUnlockBaseAddress(buffer, 0);
        const std::uint8_t matrix = type == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ? 3 : 1;
        auto p = show(w, h);
        for (const bool filtered : {false, true}) {
            p.sources[0].effects.clear();
            if (filtered) {
                ldoc::Effect correction;
                correction.id = ldoc::Id::generate();
                correction.type = "filter.color-correction";
                correction.params["saturation"] = 0.3;
                p.sources[0].effects = {correction};
            }
            const auto copied = lcomp::plan_canvas(p, p.canvases[0].id, [&](const auto&) {
                lcomp::CapturedPicture picture{w, h, planes.data(), planes.size(), nullptr};
                picture.yuv = 3; picture.yuv_matrix = matrix;
                return picture;
            });
            const auto surface = lcomp::plan_canvas(p, p.canvases[0].id, [&](const auto&) {
                lcomp::CapturedPicture picture{w, h, nullptr, 0, buffer};
                picture.yuv = 3; picture.yuv_matrix = matrix;
                return picture;
            });
            REQUIRE(lcomp::MetalCompositor::supports(surface));
            const auto expected = gpu->render(copied, 0, error);
            REQUIRE_MSG(expected, "{}", error);
            const auto actual = gpu->render(surface, 0, error);
            REQUIRE_MSG(actual, "{}", error);
            CHECK(actual->pixels == expected->pixels);
        }
    }
    // A device image that is not a supported surface is an error, never a silent black frame.
    auto p = show(w, h);
    const auto plan = lcomp::plan_canvas(p, p.canvases[0].id, [&](const auto&) {
        CVPixelBufferRef bgra = nullptr;
        REQUIRE(CVPixelBufferCreate(nullptr, w, h, kCVPixelFormatType_32BGRA, nullptr, &bgra) == kCVReturnSuccess);
        static std::shared_ptr<__CVBuffer> keep;
        keep.reset(bgra, [](__CVBuffer* b) { CVPixelBufferRelease(b); });
        lcomp::CapturedPicture picture{w, h, nullptr, 0, bgra};
        picture.yuv = 3;
        return picture;
    });
    CHECK(!gpu->render(plan, 0, error));
    CHECK(!error.empty());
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
    times.clear();
    for (int i = 0; i < 65; ++i) {
        const auto start = std::chrono::steady_clock::now();
        lcomp::Picture full;
        REQUIRE_MSG(gpu->render(p, 960, error, &full, {1280, 720}), "{}", error);
        REQUIRE(full.apple_nv12);
        if (i >= 5) times.push_back(std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count());
    }
    std::ranges::sort(times);
    std::fprintf(stderr, "       Metal 1080p compose + 720p native NV12 + preview: median %.2f ms, p95 %.2f ms\n",
                 times[times.size() / 2], times[times.size() * 95 / 100]);
}

LTEST_CASE(metal_nv12_preserves_colour_leases_and_recovers_after_pool_pressure) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    auto p = plan(256, 144);
    p.ops.push_back(colour({0, 0, 256, 144}, {1, 0, 0, 1}));
    std::vector<lcomp::Picture> held;
    for (int i = 0; i < 8; ++i) {
        lcomp::Picture full;
        REQUIRE_MSG(gpu->render(p, 64, error, &full, {256, 144}), "{}", error);
        REQUIRE(full.apple_nv12);
        CHECK(full.pixels.empty());
        held.push_back(std::move(full));
    }
    const auto sample = [&](CVPixelBufferRef buffer, int plane, int component) {
        REQUIRE(CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
        const auto value = static_cast<const std::uint8_t*>(
            CVPixelBufferGetBaseAddressOfPlane(buffer, static_cast<std::size_t>(plane)))[component];
        CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
        return int(value);
    };
    CHECK(std::abs(sample(held[0].apple_nv12.get(), 0, 0) - 63) <= 1);
    CHECK(std::abs(sample(held[0].apple_nv12.get(), 1, 0) - 102) <= 1);
    CHECK(std::abs(sample(held[0].apple_nv12.get(), 1, 1) - 240) <= 1);
    p.ops[0].colour = ldoc::Rgba{0, 0, 1, 1};
    lcomp::Picture full;
    REQUIRE(gpu->render(p, 64, error, &full, {256, 144}));
    CHECK(!full.apple_nv12 && !full.pixels.empty());
    CHECK(std::abs(sample(held[0].apple_nv12.get(), 0, 0) - 63) <= 1);
    held.clear();
    REQUIRE(gpu->render(p, 64, error, &full, {256, 144}));
    REQUIRE(full.apple_nv12);
    CHECK(std::abs(sample(full.apple_nv12.get(), 0, 0) - 32) <= 1);
    auto block = plan(2, 2);
    auto rgba = image();
    rgba.rect = {0, 0, 2, 2};
    rgba.image.width = rgba.image.height = 2; rgba.image.stride = 8;
    rgba.image.pixels = {255, 0, 0, 255, 0, 255, 0, 255,
                        0, 0, 255, 255, 255, 255, 255, 255};
    block.ops = {rgba};
    lcomp::Picture converted;
    REQUIRE(gpu->render(block, 1, error, &converted,
        {static_cast<std::uint32_t>(block.width), static_cast<std::uint32_t>(block.height)}));
    REQUIRE(converted.apple_nv12);
    CHECK(std::abs(sample(converted.apple_nv12.get(), 1, 0) - 128) <= 1);
    CHECK(std::abs(sample(converted.apple_nv12.get(), 1, 1) - 128) <= 1);
    block = plan(3, 3);
    REQUIRE(gpu->render(block, 1, error, &converted,
        {static_cast<std::uint32_t>(block.width), static_cast<std::uint32_t>(block.height)}));
    CHECK(!converted.apple_nv12 && !converted.pixels.empty());
    gpu.reset();
    CHECK(std::abs(sample(full.apple_nv12.get(), 0, 0) - 32) <= 1);
}

LTEST_CASE(metal_nv12_resizing_filters_in_srgb_and_preserves_canvas_preview) {
    if (!std::getenv("MUNKICAST_TEST_METAL")) return;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    auto p = plan(16, 16);
    auto pixels = image();
    pixels.rect = {0, 0, 16, 16};
    pixels.image.width = pixels.image.height = 16; pixels.image.stride = 64;
    pixels.image.pixels.assign(16 * 16 * 4, 255);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x)
            for (int c = 0; c < 3; ++c)
                pixels.image.pixels[static_cast<std::size_t>((y * 16 + x) * 4 + c)] = (x + y) % 2 ? 255 : 0;
    p.ops = {pixels};
    lcomp::Picture full;
    const auto sample = [](CVPixelBufferRef buffer, int x, int y) {
        REQUIRE(CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
        const auto stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, 0);
        const int value = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(buffer, 0))[
            static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x)];
        CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
        return value;
    };
    auto preview = gpu->render(p, 16, error, &full, {8, 8});
    REQUIRE_MSG(preview && full.apple_nv12, "{}", error);
    compare(*preview, lcomp::execute_cpu(p));
    CHECK(full.width == 16 && full.height == 16); // Recorder still validates canvas dimensions.
    for (int y = 1; y < 7; ++y)
        for (int x = 1; x < 7; ++x)
            CHECK(std::abs(sample(full.apple_nv12.get(), x, y) - 126) <= 1);
    // Upscaling blends across the red/blue edge in encoded RGB, rather than linear light.
    p = plan(4, 4);
    p.ops = {colour({0, 0, 2, 4}, {1, 0, 0, 1}), colour({2, 0, 4, 4}, {0, 0, 1, 1})};
    REQUIRE(gpu->render(p, 4, error, &full, {8, 8}));
    REQUIRE(full.apple_nv12);
    CHECK(std::abs(sample(full.apple_nv12.get(), 3, 3) - 55) <= 1);
    CHECK(std::abs(sample(full.apple_nv12.get(), 4, 3) - 40) <= 1);
    REQUIRE(gpu->render(p, 4, error, &full, {8194, 8}));
    CHECK(!full.apple_nv12 && !full.pixels.empty());
}

LTEST_CASE(metal_nv12_encodes_moving_frames_without_host_conversion_or_reused_surfaces) {
    if (!std::getenv("MUNKICAST_TEST_METAL") || !std::getenv("MUNKICAST_TEST_VIDEOTOOLBOX")) return;
    using namespace munkicast::encode;
    std::string error;
    auto gpu = lcomp::MetalCompositor::create(error);
    REQUIRE_MSG(gpu, "{}", error);
    const auto path = std::filesystem::temp_directory_path() /
        ("munkicast-metal-" + ldoc::Id::generate().to_string() + ".mkv");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
    } cleanup{path};
    for (const auto* codec : {"h264", "hevc"}) {
        for (const auto size : {std::array{256, 144}, std::array{128, 72}, std::array{512, 288}}) {
            ldoc::Encode video;
            video.encoder.implementation = "videotoolbox"; video.encoder.codec = codec;
            video.encoder.extra["rescale_filter"] = std::string{"bilinear"};
            video.rescale = ldoc::Vec2{double(size[0]), double(size[1])};
            ldoc::Canvas canvas;
            canvas.width = 256; canvas.height = 144; canvas.fps = {60000, 1001};
            auto cfg = runtime_config(video, {}, canvas, path.string());
            cfg.audio_channels = 0;
            auto encoder = encoder_open(cfg, error);
            REQUIRE_MSG(encoder, "{}", error);
            REQUIRE(encoder_takes_device_frames(*encoder));
            CHECK(!encoder_video_apple(*encoder, nullptr, {}, 0, error));
            error.clear();
            auto p = plan(256, 144);
            p.ops.push_back(colour({0, 0, 256, 144}, {0, 0, 0, 1}));
            for (int i = 0; i < 64; ++i) {
                p.ops[0].colour = ldoc::Rgba::from_srgb8(static_cast<std::uint8_t>(40 + i * 3), 60, 120);
                lcomp::Picture full;
                REQUIRE_MSG(gpu->render(p, 64, error, &full, {cfg.width, cfg.height}), "{}", error);
                REQUIRE(full.apple_nv12);
                CHECK_EQ(CVPixelBufferGetWidth(full.apple_nv12.get()), cfg.width);
                CHECK_EQ(CVPixelBufferGetHeight(full.apple_nv12.get()), cfg.height);
                REQUIRE_MSG(encoder_video_apple(*encoder, full.apple_nv12.get(), full.apple_nv12,
                    std::int64_t{i} * 1000000000 * 1001 / 60000, error), "{}", error);
            }
            REQUIRE_MSG(encoder_finish(*encoder, error), "{}", error);
            CHECK_EQ(encoder_stats(*encoder).video_frames, std::uint64_t{64});
            CHECK_EQ(encoder_stats(*encoder).convert_ms.size(), std::size_t{64});
            CHECK(std::ranges::all_of(encoder_stats(*encoder).convert_ms, [](double ms) { return ms == 0; }));
            encoder.reset();
            AVFormatContext* file = nullptr;
            REQUIRE(avformat_open_input(&file, path.c_str(), nullptr, nullptr) >= 0);
            struct File { AVFormatContext** p; ~File() { avformat_close_input(p); } } file_guard{&file};
            REQUIRE(avformat_find_stream_info(file, nullptr) >= 0);
            const int stream = av_find_best_stream(file, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            REQUIRE(stream >= 0);
            auto* decoder = avcodec_alloc_context3(nullptr);
            REQUIRE(decoder);
            struct Decoder { AVCodecContext** p; ~Decoder() { avcodec_free_context(p); } } decoder_guard{&decoder};
            REQUIRE(avcodec_parameters_to_context(decoder, file->streams[stream]->codecpar) >= 0);
            REQUIRE(avcodec_open2(decoder, avcodec_find_decoder(decoder->codec_id), nullptr) >= 0);
            AVPacket* packet = av_packet_alloc();
            AVFrame* decoded = av_frame_alloc();
            REQUIRE(packet && decoded);
            struct Frames {
                AVPacket** p; AVFrame** f;
                ~Frames() { av_packet_free(p); av_frame_free(f); }
            } frames{&packet, &decoded};
            int count = 0;
            const auto drain = [&] {
                int result;
                while ((result = avcodec_receive_frame(decoder, decoded)) >= 0) {
                    CHECK_EQ(decoded->width, size[0]);
                    CHECK_EQ(decoded->height, size[1]);
                    const double expected = 16 + 219 * (.2126 * (40 + count * 3) + .7152 * 60 + .0722 * 120) / 255;
                    CHECK_MSG(std::abs(decoded->data[0][0] - expected) <= 4,
                        "{} frame {} luma {} expected {:.1f}", codec, count, decoded->data[0][0], expected);
                    ++count;
                    av_frame_unref(decoded);
                }
                CHECK(result == AVERROR(EAGAIN) || result == AVERROR_EOF);
            };
            while (av_read_frame(file, packet) >= 0) {
                if (packet->stream_index == stream) {
                    REQUIRE(avcodec_send_packet(decoder, packet) >= 0);
                    drain();
                }
                av_packet_unref(packet);
            }
            REQUIRE(avcodec_send_packet(decoder, nullptr) >= 0);
            drain();
            CHECK_EQ(count, 64);
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }
    // A rescaled output still uses the same hardware encoder, uploading its CPU-converted frame.
    RuntimeConfig resized;
    resized.path = path.string(); resized.force_tier = "h264_videotoolbox";
    resized.width = 128; resized.height = 72;
    resized.source_width = 256; resized.source_height = 144;
    resized.audio_channels = 0; resized.rescale_filter = "bicubic";
    auto encoder = encoder_open(resized, error);
    REQUIRE_MSG(encoder, "{}", error);
    CHECK(!encoder_takes_device_frames(*encoder));
    const std::vector<std::uint8_t> pixels(256 * 144 * 4, 255);
    REQUIRE_MSG(encoder_video(*encoder, pixels.data(), 256 * 4, 0, error), "{}", error);
    REQUIRE_MSG(encoder_finish(*encoder, error), "{}", error);
}

LTEST_MAIN("metal")
