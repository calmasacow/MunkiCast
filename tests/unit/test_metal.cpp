// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ltest.hpp"
#include <lcomp/metal.hpp>
#include <lencode/encoder.hpp>
#include <CoreVideo/CoreVideo.h>
#undef nil
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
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
