// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ltest.hpp"

#include <QCoreApplication>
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
