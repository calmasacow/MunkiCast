// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ltest.hpp"

#include <QCoreApplication>
#include <array>
#include <cmath>
#include <lcomp/composite.hpp>
#include <lrhi/composite.hpp>

namespace {
munkicast::rhi::VkCtxPtr device;
}

LTEST_CASE(native_gpu_matches_shared_cpu_plan_and_preview) {
    std::string error;
    auto gpu = munkicast::rhi::GpuCompositor::create(*device, error);
    REQUIRE_MSG(gpu, "{}", error);
    auto project = ldoc::make_default_project("Windows GPU check");
    auto& canvas = project.canvases.front();
    canvas.width = 64;
    canvas.height = 32;
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.type = "source.v4l2";
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Pattern");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    node.layout.fit = ldoc::FitMode::Stretch;
    node.layout.size = {64, 32};
    project.scenes.front().roots.push_back(node);
    std::vector<std::uint8_t> pixels(64 * 32 * 4);
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i] = static_cast<std::uint8_t>((i / 4) % 256);
        pixels[i + 1] = static_cast<std::uint8_t>((i / 256) * 16);
        pixels[i + 2] = 127;
        pixels[i + 3] = i % 8 ? 128 : 255;
    }
    for (double opacity : {1.0, 0.5}) {
        project.scenes.front().roots.front().blend.opacity = opacity;
        const auto plan = lcomp::plan_canvas(project, canvas.id, [&](const auto&) {
            lcomp::CapturedPicture picture{64, 32, pixels.data(), pixels.size()};
            picture.bgra = false;
            return picture;
        });
        const auto expected = lcomp::execute_cpu(plan);
        lcomp::Picture full;
        const auto preview = gpu->render(plan, 16, error, &full);
        REQUIRE_MSG(preview, "{}", error);
        CHECK(preview->width == 16 && preview->height == 8);
        REQUIRE(full.pixels.size() == expected.pixels.size());
        int maximum = 0;
        for (std::size_t i = 0; i < full.pixels.size(); ++i)
            maximum = std::max(maximum, std::abs(int(full.pixels[i]) - int(expected.pixels[i])));
        CHECK_MSG(maximum <= 2, "GPU/CPU maximum channel error {}", maximum);
    }
}

LTEST_CASE(native_gpu_converts_encoder_nv12_without_changing_rgba_previews) {
    std::string error;
    auto gpu = munkicast::rhi::GpuCompositor::create(*device, error);
    REQUIRE_MSG(gpu, "{}", error);
    // Padded rows, buffer reuse at another size, then the odd-size RGBA fallback.
    for (const auto [width, height] : {std::pair{66, 34}, {64, 32}, {65, 33}}) {
        auto project = ldoc::make_default_project("NV12 output");
        auto& canvas = project.canvases.front();
        canvas.width = width;
        canvas.height = height;
        ldoc::Source source;
        source.id = ldoc::Id::generate();
        source.type = "source.v4l2";
        project.sources.push_back(source);
        auto node = ldoc::make_node(ldoc::NodeKind::Source, "Pattern");
        std::get<ldoc::SourceData>(node.data).source = source.id;
        node.layout.fit = ldoc::FitMode::Stretch;
        node.layout.size = {double(width), double(height)};
        project.scenes.front().roots.push_back(node);
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 4);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                const auto at = (static_cast<std::size_t>(y) * width + x) * 4;
                pixels[at] = static_cast<std::uint8_t>(x * 255 / (width - 1));
                pixels[at + 1] = static_cast<std::uint8_t>(y * 255 / (height - 1));
                pixels[at + 2] = static_cast<std::uint8_t>((x + y) % 2 ? 255 : 0);
                pixels[at + 3] = 255;
            }
        const auto plan = lcomp::plan_canvas(project, canvas.id, [&](const auto&) {
            lcomp::CapturedPicture picture{width, height, pixels.data(), pixels.size()};
            picture.bgra = false;
            return picture;
        });
        const auto expected = lcomp::execute_cpu(plan);
        lcomp::Picture full;
        const auto preview = gpu->render(plan, 16, error, &full, {}, false, true);
        REQUIRE_MSG(preview, "{}", error);
        CHECK(!preview->host_nv12 && !preview->nv12);
        CHECK(preview->width == 16 && preview->stride == 64);
        CHECK(preview->pixels.size() == preview->stride * preview->height);
        if (width % 2 || height % 2) {
            CHECK(!full.host_nv12);
            CHECK(full.stride == static_cast<std::uint32_t>(width * 4));
            continue;
        }
        REQUIRE(full.host_nv12 && !full.nv12);
        CHECK(full.stride == static_cast<std::uint32_t>((width + 3) & ~3));
        REQUIRE(full.pixels.size() == full.stride * height * 3 / 2);
        const auto rgb = [&](int x, int y, int channel) {
            return double(
                       expected.pixels[(static_cast<std::size_t>(y) * width + x) * 4 + channel]) /
                   255.0;
        };
        int maximum = 0;
        const auto check = [&](std::size_t at, double value) {
            maximum = std::max(maximum, std::abs(int(full.pixels[at]) - int(std::lround(value))));
        };
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                const double luma =
                    .2126 * rgb(x, y, 0) + .7152 * rgb(x, y, 1) + .0722 * rgb(x, y, 2);
                check(static_cast<std::size_t>(y) * full.stride + x, 16 + 219 * luma);
            }
        for (int y = 0; y < height; y += 2)
            for (int x = 0; x < width; x += 2) {
                std::array<double, 3> average{};
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx)
                        for (int c = 0; c < 3; ++c)
                            average[c] += rgb(x + dx, y + dy, c) / 4;
                const double luma = .2126 * average[0] + .7152 * average[1] + .0722 * average[2];
                const auto at = static_cast<std::size_t>(height + y / 2) * full.stride + x;
                check(at, 128 + 224 * (average[2] - luma) / (2 * (1 - .0722)));
                check(at + 1, 128 + 224 * (average[0] - luma) / (2 * (1 - .2126)));
            }
        CHECK_MSG(maximum <= 2, "GPU NV12/BT.709 maximum channel error {}", maximum);
    }
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    std::string error;
    device = munkicast::rhi::vk_init("", error);
    if (!device) {
        std::fprintf(stderr, "SKIP: %s\n", error.c_str());
        return 77;
    }
    std::fprintf(stderr, "GPU: %s\n", munkicast::rhi::vk_device_name(*device).c_str());
    return ltest::run_all("windows_gpu");
}
