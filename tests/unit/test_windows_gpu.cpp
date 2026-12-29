// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ltest.hpp"

#include <QCoreApplication>
#include <array>
#include <cmath>
#include <lcomp/composite.hpp>
#include <lrhi/composite.hpp>
#include <lcapture/d3d11.hpp>
#include <lcapture/graphics_win32.hpp>
#include <thread>

namespace {
munkicast::rhi::VkCtxPtr device;
bool require_shared = false;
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
    node.layout.size = {1, 1};
    project.scenes.front().roots.push_back(node);
    std::vector<std::uint8_t> pixels(64 * 32 * 4);
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i] = static_cast<std::uint8_t>((i / 4) % 256);
        pixels[i + 1] = static_cast<std::uint8_t>((i / 256) * 16);
        pixels[i + 2] = 127;
        pixels[i + 3] = i % 8 ? 128 : 255;
    }
    ldoc::Source background;
    background.id = ldoc::Id::generate();
    background.type = "source.color";
    background.settings["color"] = ldoc::Rgba::from_srgb8(75, 130, 200);
    background.settings["width"] = std::int64_t{64};
    background.settings["height"] = std::int64_t{32};
    project.sources.push_back(background);
    auto background_node = ldoc::make_node(ldoc::NodeKind::Source, "Background");
    std::get<ldoc::SourceData>(background_node.data).source = background.id;
    project.scenes.front().roots.push_back(background_node);
    for (const auto mode :
         {ldoc::BlendMode::Normal, ldoc::BlendMode::Darken, ldoc::BlendMode::Multiply,
          ldoc::BlendMode::Lighten, ldoc::BlendMode::Screen, ldoc::BlendMode::LinearDodge,
          ldoc::BlendMode::Subtract}) {
        project.scenes.front().roots.front().blend.mode = mode;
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
                maximum =
                    std::max(maximum, std::abs(int(full.pixels[i]) - int(expected.pixels[i])));
            CHECK_MSG(maximum <= 2, "GPU/CPU maximum channel error {}", maximum);
        }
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
        node.layout.size = {1, 1};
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
        full.encoder_inputs = {{lcomp::EncoderInput::Kind::Host, width, height}};
        const auto preview = gpu->render(plan, 16, error, &full);
        REQUIRE_MSG(preview, "{}", error);
        CHECK(preview->encoder_inputs.empty());
        const auto& made = full.encoder_inputs[0];
        CHECK(preview->width == 16 && preview->stride == 64);
        CHECK(preview->pixels.size() == preview->stride * preview->height);
        if (width % 2 || height % 2) {
            CHECK(!made.host);
            CHECK(full.stride == static_cast<std::uint32_t>(width * 4));
            continue;
        }
        REQUIRE(made.host && !made.device);
        CHECK(made.stride == static_cast<std::uint32_t>((width + 3) & ~3));
        REQUIRE(made.host->size() == made.stride * height * 3 / 2);
        const auto rgb = [&](int x, int y, int channel) {
            return double(
                       expected.pixels[(static_cast<std::size_t>(y) * width + x) * 4 + channel]) /
                   255.0;
        };
        int maximum = 0;
        const auto check = [&](std::size_t at, double value) {
            maximum = std::max(maximum, std::abs(int((*made.host)[at]) - int(std::lround(value))));
        };
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                const double luma =
                    .2126 * rgb(x, y, 0) + .7152 * rgb(x, y, 1) + .0722 * rgb(x, y, 2);
                check(static_cast<std::size_t>(y) * made.stride + x, 16 + 219 * luma);
            }
        for (int y = 0; y < height; y += 2)
            for (int x = 0; x < width; x += 2) {
                std::array<double, 3> average{};
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx)
                        for (int c = 0; c < 3; ++c)
                            average[c] += rgb(x + dx, y + dy, c) / 4;
                const double luma = .2126 * average[0] + .7152 * average[1] + .0722 * average[2];
                const auto at = static_cast<std::size_t>(height + y / 2) * made.stride + x;
                check(at, 128 + 224 * (average[2] - luma) / (2 * (1 - .0722)));
                check(at + 1, 128 + 224 * (average[0] - luma) / (2 * (1 - .2126)));
            }
        CHECK_MSG(maximum <= 2, "GPU NV12/BT.709 maximum channel error {}", maximum);
    }
}

LTEST_CASE(native_shared_textures_keep_gpu_pixels_and_frame_leases) {
    using namespace munkicast;
    auto* d3d = rhi::vk_d3d11_device(*device, true);
    if (!d3d) {
        CHECK_MSG(!require_shared, "Shared D3D11 BGRA/NV12 interop is required");
        return;
    }
    std::string error;
    auto gpu = rhi::GpuCompositor::create(*device, error);
    REQUIRE_MSG(gpu, "{}", error);
    auto project = ldoc::make_default_project("Shared GPU frames");
    auto& canvas = project.canvases.front();
    canvas.width = 66;
    canvas.height = 34;
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.type = "source.v4l2";
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Shared capture");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    project.scenes.front().roots.push_back(node);
    auto allocation = capture::D3d11Texture::create(d3d, 66, 34, DXGI_FORMAT_B8G8R8A8_UNORM);
    REQUIRE_MSG(allocation, "{}", allocation ? "" : allocation.error());
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    d3d->GetImmediateContext(&context);
    std::shared_ptr<const capture::D3d11Frame> retained;
    for (int channel = 0; channel < 3; ++channel) {
        std::vector<std::uint8_t> bgra(66 * 34 * 4, 0);
        for (std::size_t i = 0; i < bgra.size(); i += 4) {
            bgra[i + 2 - channel] = 255;
            bgra[i + 3] = 255;
        }
        REQUIRE((*allocation)->mutex->AcquireSync(0, 1000) == S_OK);
        context->UpdateSubresource((*allocation)->texture.Get(), 0, nullptr, bgra.data(), 66 * 4,
                                   0);
        REQUIRE(SUCCEEDED((*allocation)->mutex->ReleaseSync(1)));
        auto input = std::make_shared<capture::D3d11Frame>();
        input->allocation = *allocation;
        const auto plan = lcomp::plan_canvas(project, canvas.id, [&](const auto&) {
            lcomp::CapturedPicture frame;
            frame.width = 66;
            frame.height = 34;
            frame.device_image = input.get();
            frame.owner = input;
            return frame;
        });
        lcomp::Picture output;
        output.encoder_inputs = {{lcomp::EncoderInput::Kind::Device, 66, 34}};
        const auto preview = gpu->render(plan, 16, error, &output);
        REQUIRE_MSG(preview, "{}", error);
        REQUIRE(output.windows_frame);
        CHECK(output.pixels.empty() && output.stride == 0);
        REQUIRE(preview->pixels.size() >= 4);
        CHECK_MSG(preview->pixels[channel] >= 253, "channel={} preview={},{},{}", channel,
                  preview->pixels[0], preview->pixels[1], preview->pixels[2]);
        CHECK(preview->pixels[(channel + 1) % 3] <= 2);
        if (retained)
            CHECK(retained->allocation != output.windows_frame->allocation);
        retained = output.windows_frame;
        const auto& exported = output.windows_frame->allocation;
        REQUIRE(exported->mutex->AcquireSync(1, 1000) == S_OK);
        auto desc = exported->description;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = desc.MiscFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
        REQUIRE(SUCCEEDED(d3d->CreateTexture2D(&desc, nullptr, &staging)));
        context->CopyResource(staging.Get(), exported->texture.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        REQUIRE(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)));
        const auto* pixels = static_cast<const std::uint8_t*>(mapped.pData);
        for (unsigned row = 0; row < 34; ++row) {
            for (unsigned x = 0; x < 66; ++x) {
                const auto* rgba = pixels + std::size_t(row) * mapped.RowPitch + x * 4;
                CHECK(rgba[channel] >= 253);
                CHECK(rgba[(channel + 1) % 3] <= 2);
                CHECK(rgba[(channel + 2) % 3] <= 2);
                CHECK(rgba[3] == 255);
            }
        }
        context->Unmap(staging.Get(), 0);
        REQUIRE(SUCCEEDED(exported->mutex->ReleaseSync(0)));
    }
}

LTEST_CASE(native_gpu_converts_packed_camera_layouts_and_ranges) {
    std::string error;
    auto gpu = munkicast::rhi::GpuCompositor::create(*device, error);
    REQUIRE_MSG(gpu, "{}", error);
    auto project = ldoc::make_default_project("Packed camera colors");
    auto& canvas = project.canvases.front();
    canvas.width = 66;
    canvas.height = 34;
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.type = "source.v4l2";
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "YUV");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    node.layout.fit = ldoc::FitMode::Stretch;
    node.layout.size = {1, 1};
    project.scenes.front().roots.push_back(node);
    for (std::uint8_t layout : {1, 2, 3}) {
        for (std::uint8_t matrix : {0, 1, 2, 3}) {
            constexpr int count = 66 * 34;
            std::vector<std::uint8_t> bytes(count * (layout == 1 ? 4 : 3) / 2);
            for (int y = 0; y < 34; ++y) {
                for (int x = 0; x < 66; ++x) {
                    const auto value = static_cast<std::uint8_t>(x < 32 ? 70 : 180);
                    if (layout == 1) {
                        const auto at = (y * 66 + (x & ~1)) * 2;
                        bytes[at + (x & 1) * 2] = value;
                        bytes[at + 1] = 90;
                        bytes[at + 3] = 180;
                    } else {
                        bytes[y * 66 + x] = value;
                        const int chroma = (y / 2) * 33 + x / 2;
                        if (layout == 2) {
                            bytes[count + chroma] = 90;
                            bytes[count + count / 4 + chroma] = 180;
                        } else {
                            bytes[count + chroma * 2] = 90;
                            bytes[count + chroma * 2 + 1] = 180;
                        }
                    }
                }
            }
            const auto plan = lcomp::plan_canvas(project, canvas.id, [&](const auto&) {
                lcomp::CapturedPicture picture;
                picture.width = 66;
                picture.height = 34;
                picture.pixels = bytes.data();
                picture.size = bytes.size();
                picture.yuv = layout;
                picture.yuv_matrix = matrix;
                return picture;
            });
            const auto output = gpu->render(plan, 66, error);
            REQUIRE_MSG(output, "{}", error);
            for (int x : {8, 56}) {
                const bool full = (matrix & 2) != 0, bt709 = (matrix & 1) != 0;
                const double Y =
                    full ? (x < 32 ? 70. : 180.) / 255 : ((x < 32 ? 70. : 180.) - 16) / 219;
                const double U = (90. - 128) / (full ? 255 : 224);
                const double V = (180. - 128) / (full ? 255 : 224);
                const std::array<double, 3> expected{Y + (bt709 ? 1.5748 : 1.402) * V,
                                                     Y - (bt709 ? .1873 : .344136) * U -
                                                         (bt709 ? .4681 : .714136) * V,
                                                     Y + (bt709 ? 1.8556 : 1.772) * U};
                for (int channel = 0; channel < 3; ++channel) {
                    const auto value = output->pixels[(16 * 66 + x) * 4 + channel];
                    CHECK_MSG(std::abs(value - std::clamp(expected[channel], 0., 1.) * 255) <= 2,
                              "layout={} matrix={} channel={} actual={}", layout, matrix, channel,
                              value);
                }
            }
        }
    }
}

LTEST_CASE(deferred_native_previews_keep_capture_leases_and_current_encoder_frames) {
    using namespace munkicast;
    if (!rhi::vk_d3d11_device(*device, true)) {
        CHECK(!require_shared);
        return;
    }
    std::string error;
    auto gpu = rhi::GpuCompositor::create(*device, error);
    REQUIRE_MSG(gpu, "{}", error);
    auto project = ldoc::make_default_project("Deferred previews");
    auto& canvas = project.canvases.front();
    canvas.width = 66;
    canvas.height = 34;
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.type = "source.v4l2";
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Changing camera");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    project.scenes.front().roots.push_back(node);
    std::weak_ptr<const void> previous;
    std::optional<lcomp::Picture> held_preview;
    for (int channel = 0; channel < 3; ++channel) {
        auto pixels = std::make_shared<std::vector<std::uint8_t>>(66 * 34 * 4, 0);
        for (std::size_t i = 0; i < pixels->size(); i += 4) {
            (*pixels)[i + channel] = 255;
            (*pixels)[i + 3] = 255;
        }
        auto plan = lcomp::plan_canvas(project, canvas.id, [&](const auto&) {
            lcomp::CapturedPicture picture{66, 34, pixels->data(), pixels->size()};
            picture.bgra = false;
            picture.owner = pixels;
            return picture;
        });
        lcomp::Picture output;
        output.encoder_inputs = {{lcomp::EncoderInput::Kind::Device, 66, 34}};
        auto preview = gpu->render(plan, 16, error, &output, {}, true);
        REQUIRE_MSG(preview, "{}", error);
        REQUIRE(output.windows_frame);
        REQUIRE(preview->read_from());
        CHECK(preview->owner && !preview->seal_transport);
        const auto expected = channel ? channel - 1 : 0;
        CHECK(preview->read_from()[expected] >= 253);
        CHECK(preview->read_from()[(expected + 1) % 3] <= 2);
        if (!held_preview)
            held_preview = *preview;
        CHECK(held_preview->read_from()[0] >= 253);
        CHECK(held_preview->read_from()[1] <= 2);
        CHECK(previous.expired());
        previous = pixels;
        plan.ops.clear();
        pixels.reset();
        if (channel)
            CHECK(!previous.expired());
        // Encoder surfaces carry the CURRENT frame even while preview shows the previous one.
        const auto& allocation = output.windows_frame->allocation;
        REQUIRE(allocation->mutex->AcquireSync(1, 1000) == S_OK);
        auto desc = allocation->description;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = desc.MiscFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
        auto* d3d = rhi::vk_d3d11_device(*device, true);
        REQUIRE(SUCCEEDED(d3d->CreateTexture2D(&desc, nullptr, &staging)));
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
        d3d->GetImmediateContext(&context);
        context->CopyResource(staging.Get(), allocation->texture.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        REQUIRE(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)));
        const auto* rgba = static_cast<const std::uint8_t*>(mapped.pData);
        CHECK(rgba[channel] >= 253 && rgba[(channel + 1) % 3] <= 2);
        context->Unmap(staging.Get(), 0);
        REQUIRE(SUCCEEDED(allocation->mutex->ReleaseSync(0)));
    }
    // Synchronous callers still receive current pixels after switching away from native output.
    auto black = lcomp::plan_canvas(project, canvas.id);
    const auto preview = gpu->render(black, 32, error);
    REQUIRE_MSG(preview, "{}", error);
    CHECK(previous.expired());
    CHECK(preview->width == 32 && preview->pixels[0] == 0);
}

LTEST_CASE(native_window_capture_delivers_shared_pixels_and_resize) {
    if (!require_shared)
        return;
    using namespace munkicast;
    const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    REQUIRE(SUCCEEDED(com));

    struct Com {
        ~Com() { CoUninitialize(); }
    } com_lifetime;

    auto* d3d = rhi::vk_d3d11_device(*device);
    REQUIRE(d3d);
    const auto brush = CreateSolidBrush(RGB(240, 16, 8));
    WNDCLASSW type{};
    type.lpfnWndProc = DefWindowProcW;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"MunkiCastNativeCaptureCheck";
    type.hbrBackground = brush;
    REQUIRE(RegisterClassW(&type));
    const auto window = CreateWindowExW(0, type.lpszClassName, L"MunkiCast capture check",
                                        WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 320, 240, nullptr,
                                        nullptr, type.hInstance, nullptr);

    struct Cleanup {
        HWND window;
        WNDCLASSW& type;
        HBRUSH brush;

        ~Cleanup() {
            if (window)
                DestroyWindow(window);
            UnregisterClassW(type.lpszClassName, type.hInstance);
            DeleteObject(brush);
        }
    } cleanup{window, type, brush};

    REQUIRE(window);
    UpdateWindow(window);
    const auto identity = std::to_string(reinterpret_cast<std::uintptr_t>(window)) + ":" +
                          std::to_string(GetCurrentProcessId());
    auto capture = capture::GraphicsCapture::open(d3d, identity, true, false);
    REQUIRE_MSG(capture, "{}", capture ? "" : capture.error());
    auto project = ldoc::make_default_project("Native capture");
    auto& canvas = project.canvases.front();
    canvas.width = 64;
    canvas.height = 64;
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.type = "source.window";
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Window");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    node.layout.fit = ldoc::FitMode::Stretch;
    node.layout.size = {1, 1};
    project.scenes.front().roots.push_back(node);
    std::string error;
    auto gpu = rhi::GpuCompositor::create(*device, error);
    REQUIRE_MSG(gpu, "{}", error);
    int old_width = 0;
    for (int resize = 0; resize < 2; ++resize) {
        if (resize) {
            REQUIRE(SetWindowPos(window, nullptr, 40, 40, 480, 320, SWP_NOZORDER));
            InvalidateRect(window, nullptr, TRUE);
            UpdateWindow(window);
        }
        bool matched = false;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (!matched && std::chrono::steady_clock::now() < until) {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            auto frame = (*capture)->frame(error);
            REQUIRE_MSG(error.empty(), "{}", error);
            if (frame && (!resize || int(frame->allocation->description.Width) != old_width)) {
                old_width = int(frame->allocation->description.Width);
                const auto plan = lcomp::plan_canvas(project, canvas.id, [&](const auto&) {
                    lcomp::CapturedPicture picture;
                    picture.width = frame->allocation->description.Width;
                    picture.height = frame->allocation->description.Height;
                    picture.device_image = frame.get();
                    picture.owner = frame;
                    return picture;
                });
                // Re-read a retained lease: the second submit must acquire key 0, not key 1.
                for (int read = 0; read < 2; ++read) {
                    const auto picture = gpu->render(plan, 64, error);
                    REQUIRE_MSG(picture, "{}", error);
                    const auto at = (32 * picture->width + 32) * 4;
                    matched = picture->pixels[at] > 220 && picture->pixels[at + 1] < 30 &&
                              picture->pixels[at + 2] < 20;
                }
            }
            if (!matched)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE_MSG(matched, "Native window capture did not deliver red pixels after resize {}",
                    resize);
    }
    capture->reset();
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    require_shared = argc == 2 && std::string_view(argv[1]) == "--shared";
    std::string error;
    device = munkicast::rhi::vk_init("", error);
    if (!device) {
        std::fprintf(stderr, "SKIP: %s\n", error.c_str());
        return 77;
    }
    std::fprintf(stderr, "GPU: %s\n", munkicast::rhi::vk_device_name(*device).c_str());
    return ltest::run_all("windows_gpu");
}
