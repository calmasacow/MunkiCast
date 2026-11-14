// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "projectors_win32.hpp"

#include "vk_ctx_internal.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>
#include <stdexcept>

namespace {
void checked(VkResult result, const char* action) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(action) + ": Vulkan " + std::to_string(result));
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM key, LPARAM data) {
    if (message == WM_KEYDOWN && key == VK_ESCAPE) {
        DestroyWindow(window);
        return 0;
    }
    return DefWindowProcW(window, message, key, data);
}
} // namespace

struct WindowsProjectors::Impl {
    munkicast::rhi::VkCtx* device;

    struct Window {
        int id = 0;
        ldoc::Id canvas;
        QString screen;
        bool fullscreen = false, preview = false;
        HWND handle = nullptr;
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        std::vector<VkImage> images;
        munkicast::capture::DmabufImage target;
        std::uint32_t index = 0;
        bool acquired = false, rendering = false;
        std::uint64_t submitted = 0, dropped = 0;
    };

    std::vector<std::unique_ptr<Window>> windows;
    std::string error;

    void close(Window& window) {
        if (device) {
            vkDeviceWaitIdle(device->device);
            if (window.fence)
                vkDestroyFence(device->device, window.fence, nullptr);
            if (window.swapchain)
                vkDestroySwapchainKHR(device->device, window.swapchain, nullptr);
            if (window.surface)
                vkDestroySurfaceKHR(device->instance, window.surface, nullptr);
        }
        if (IsWindow(window.handle))
            DestroyWindow(window.handle);
    }

    void resize(Window& window, std::uint32_t width, std::uint32_t height) {
        vkDeviceWaitIdle(device->device);
        if (window.swapchain)
            vkDestroySwapchainKHR(device->device, window.swapchain, nullptr);
        window.swapchain = VK_NULL_HANDLE;
        window.acquired = window.rendering = false;
        VkSurfaceCapabilitiesKHR limits{};
        checked(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(device->phys, window.surface, &limits),
                "Read display capabilities");
        if (!(limits.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            throw std::runtime_error("Display cannot receive GPU blits");
        std::uint32_t count = 0;
        checked(vkGetPhysicalDeviceSurfaceFormatsKHR(device->phys, window.surface, &count, nullptr),
                "Read display formats");
        std::vector<VkSurfaceFormatKHR> formats(count);
        checked(vkGetPhysicalDeviceSurfaceFormatsKHR(device->phys, window.surface, &count,
                                                     formats.data()),
                "Read display formats");
        const auto selected = std::ranges::find_if(formats, [](const auto& format) {
            return format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
                   (format.format == VK_FORMAT_B8G8R8A8_UNORM ||
                    format.format == VK_FORMAT_R8G8B8A8_UNORM);
        });
        if (selected == formats.end())
            throw std::runtime_error("Display has no SDR presentation format");
        VkFormatProperties support{};
        vkGetPhysicalDeviceFormatProperties(device->phys, selected->format, &support);
        if (!(support.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
            throw std::runtime_error("Display format cannot receive GPU blits");
        VkSwapchainCreateInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        info.surface = window.surface;
        info.minImageCount = std::max(2u, limits.minImageCount);
        if (limits.maxImageCount)
            info.minImageCount = std::min(info.minImageCount, limits.maxImageCount);
        info.imageFormat = selected->format;
        info.imageColorSpace = selected->colorSpace;
        info.imageExtent = limits.currentExtent.width != UINT32_MAX
                               ? limits.currentExtent
                               : VkExtent2D{std::clamp(width, limits.minImageExtent.width,
                                                       limits.maxImageExtent.width),
                                            std::clamp(height, limits.minImageExtent.height,
                                                       limits.maxImageExtent.height)};
        if (!info.imageExtent.width || !info.imageExtent.height)
            return;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = limits.currentTransform;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        if (!(limits.supportedCompositeAlpha & info.compositeAlpha))
            throw std::runtime_error("Display has no opaque presentation mode");
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        info.clipped = VK_TRUE;
        checked(vkCreateSwapchainKHR(device->device, &info, nullptr, &window.swapchain),
                "Create display swapchain");
        checked(vkGetSwapchainImagesKHR(device->device, window.swapchain, &count, nullptr),
                "Read display images");
        window.images.resize(count);
        checked(
            vkGetSwapchainImagesKHR(device->device, window.swapchain, &count, window.images.data()),
            "Read display images");
        window.target.width = info.imageExtent.width;
        window.target.height = info.imageExtent.height;
    }

    std::string state() const {
        QJsonArray rows;
        for (const auto& window : windows)
            rows.append(QJsonObject{{"id", window->id},
                                    {"canvas", QString::fromStdString(window->canvas.to_string())},
                                    {"screen", window->screen},
                                    {"fullscreen", window->fullscreen},
                                    {"requestedFullscreen", window->fullscreen},
                                    {"preview", window->preview},
                                    {"active", bool(IsWindow(window->handle))},
                                    {"ready", window->submitted > 0},
                                    {"submitted", double(window->submitted)},
                                    {"dropped", double(window->dropped)},
                                    {"width", int(window->target.width)},
                                    {"height", int(window->target.height)},
                                    {"error", ""}});
        return QJsonDocument(QJsonObject{{"windows", rows},
                                         {"error", QString::fromStdString(error)},
                                         {"presentationFeedback", false}})
            .toJson(QJsonDocument::Compact)
            .toStdString();
    }
};

WindowsProjectors::WindowsProjectors(munkicast::rhi::VkCtx* device)
    : impl_(std::make_unique<Impl>()) {
    impl_->device = device;
}

WindowsProjectors::~WindowsProjectors() {
    for (auto& window : impl_->windows)
        impl_->close(*window);
}

std::string WindowsProjectors::control(const std::string& json, const ldoc::Project& project) {
    auto& state = *impl_;
    try {
        QJsonParseError error;
        const auto parsed = QJsonDocument::fromJson(QByteArray::fromStdString(json), &error);
        if (json.size() > 16384 || error.error != QJsonParseError::NoError || !parsed.isObject())
            throw std::runtime_error("Invalid projector JSON");
        const auto request = parsed.object();
        const int close = request.value("close").toInt(-1);
        if (request.value("closeAll").toBool() || close > 0) {
            std::erase_if(state.windows, [&](auto& window) {
                if (close > 0 && close != window->id)
                    return false;
                state.close(*window);
                return true;
            });
        } else if (request.contains("id")) {
            const auto canvas = ldoc::Id::parse(request.value("canvas").toString().toStdString());
            const int id = request.value("id").toInt();
            if (!state.device)
                throw std::runtime_error("Projectors require the GPU compositor");
            if (!canvas || !project.canvas(*canvas) || id <= 0 ||
                request.value("id").toDouble() != id || !request.value("fullscreen").isBool() ||
                !request.value("screen").isString() ||
                request.value("screen").toString().size() > 256 ||
                (request.contains("preview") && !request.value("preview").isBool()) ||
                state.windows.size() >= 4 ||
                std::ranges::any_of(state.windows, [&](const auto& w) { return w->id == id; }))
                throw std::runtime_error("Invalid projector canvas, ID, screen or window limit");
            auto window = std::make_unique<Impl::Window>();
            window->id = id;
            window->canvas = *canvas;
            window->screen = request.value("screen").toString();
            window->fullscreen = request.value("fullscreen").toBool();
            window->preview = request.value("preview").toBool();
            try {
                RECT bounds{100, 100, 1060, 640};
                if (!window->screen.isEmpty()) {
                    struct Search {
                        QString name;
                        HMONITOR monitor = nullptr;
                    } search{window->screen};

                    EnumDisplayMonitors(
                        nullptr, nullptr,
                        [](HMONITOR monitor, HDC, LPRECT, LPARAM opaque) -> BOOL {
                            auto& found = *reinterpret_cast<Search*>(opaque);
                            MONITORINFOEXW info{};
                            info.cbSize = sizeof(info);
                            if (GetMonitorInfoW(monitor, &info) &&
                                found.name == QString::fromWCharArray(info.szDevice))
                                found.monitor = monitor;
                            return TRUE;
                        },
                        reinterpret_cast<LPARAM>(&search));
                    if (!search.monitor)
                        throw std::runtime_error("Selected monitor is disconnected");
                    MONITORINFO info{sizeof(info)};
                    if (!GetMonitorInfoW(search.monitor, &info))
                        throw std::runtime_error("Cannot read monitor bounds");
                    bounds = info.rcMonitor;
                } else if (window->fullscreen) {
                    MONITORINFO info{sizeof(info)};
                    if (!GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &info))
                        throw std::runtime_error("Cannot read primary monitor");
                    bounds = info.rcMonitor;
                }
                WNDCLASSW cls{};
                cls.lpfnWndProc = window_proc;
                cls.hInstance = GetModuleHandleW(nullptr);
                cls.lpszClassName = L"MunkiCastProjector";
                cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
                if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
                    throw std::runtime_error("Cannot register projector window");
                window->handle = CreateWindowExW(
                    0, cls.lpszClassName, L"MunkiCast Projector",
                    window->fullscreen ? WS_POPUP : WS_OVERLAPPEDWINDOW, bounds.left, bounds.top,
                    window->fullscreen ? bounds.right - bounds.left : 960,
                    window->fullscreen ? bounds.bottom - bounds.top : 540, nullptr, nullptr,
                    cls.hInstance, nullptr);
                if (!window->handle)
                    throw std::runtime_error("Cannot create projector window");
                VkWin32SurfaceCreateInfoKHR surface{};
                surface.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
                surface.hinstance = cls.hInstance;
                surface.hwnd = window->handle;
                checked(vkCreateWin32SurfaceKHR(state.device->instance, &surface, nullptr,
                                                &window->surface),
                        "Create display surface");
                VkBool32 supported = false;
                checked(vkGetPhysicalDeviceSurfaceSupportKHR(state.device->phys,
                                                             state.device->queue_family,
                                                             window->surface, &supported),
                        "Check display GPU");
                if (!supported)
                    throw std::runtime_error("Selected GPU cannot present to this display");
                VkFenceCreateInfo fence{};
                fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
                checked(vkCreateFence(state.device->device, &fence, nullptr, &window->fence),
                        "Create display fence");
                RECT client{};
                GetClientRect(window->handle, &client);
                state.resize(*window, client.right, client.bottom);
                ShowWindow(window->handle, SW_SHOW);
                SetWindowPos(window->handle, HWND_TOP, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
                UpdateWindow(window->handle);
                state.windows.push_back(std::move(window));
            } catch (...) {
                if (window)
                    state.close(*window);
                throw;
            }
        } else if (!request.value("status").toBool())
            throw std::runtime_error("Unknown projector operation");
        if (!request.value("status").toBool())
            state.error.clear();
    } catch (const std::exception& error) {
        state.error = error.what();
    }
    return state.state();
}

std::optional<std::chrono::nanoseconds> WindowsProjectors::pump(const ldoc::Project& project) {
    MSG message;
    for (int i = 0; i < 32 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++i) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    std::erase_if(impl_->windows, [&](auto& window) {
        if (IsWindow(window->handle) && project.canvas(window->canvas))
            return false;
        impl_->close(*window);
        return true;
    });
    return impl_->windows.empty() ? std::nullopt
                                  : std::optional{std::chrono::nanoseconds(16'666'667)};
}

bool WindowsProjectors::wants(const ldoc::Id& canvas) const {
    return std::ranges::any_of(impl_->windows,
                               [&](const auto& window) { return window->canvas == canvas; });
}

std::vector<munkicast::rhi::PresentationTarget> WindowsProjectors::acquire(const ldoc::Id& canvas) {
    std::vector<munkicast::rhi::PresentationTarget> targets;
    for (auto& window : impl_->windows) {
        if (window->canvas != canvas || !IsWindow(window->handle) || IsIconic(window->handle))
            continue;
        try {
            RECT client{};
            GetClientRect(window->handle, &client);
            if (client.right <= 0 || client.bottom <= 0)
                continue;
            if (window->target.width != std::uint32_t(client.right) ||
                window->target.height != std::uint32_t(client.bottom) || !window->swapchain)
                impl_->resize(*window, client.right, client.bottom);
            if (!window->acquired) {
                checked(vkResetFences(impl_->device->device, 1, &window->fence),
                        "Reset display fence");
                const auto result =
                    vkAcquireNextImageKHR(impl_->device->device, window->swapchain, 0,
                                          VK_NULL_HANDLE, window->fence, &window->index);
                if (result == VK_NOT_READY || result == VK_TIMEOUT) {
                    ++window->dropped;
                    continue;
                }
                if (result == VK_ERROR_OUT_OF_DATE_KHR) {
                    impl_->resize(*window, client.right, client.bottom);
                    continue;
                }
                if (result != VK_SUBOPTIMAL_KHR)
                    checked(result, "Acquire display image");
                window->acquired = true;
            }
            if (vkGetFenceStatus(impl_->device->device, window->fence) != VK_SUCCESS) {
                ++window->dropped;
                continue;
            }
            window->target.image = window->images[window->index];
            window->rendering = true;
            targets.push_back({&window->target, false, true});
        } catch (const std::exception& error) {
            impl_->error = error.what();
        }
    }
    return targets;
}

void WindowsProjectors::present(const ldoc::Id& canvas) {
    for (auto& window : impl_->windows) {
        if (window->canvas != canvas || !window->rendering)
            continue;
        VkPresentInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        info.swapchainCount = 1;
        info.pSwapchains = &window->swapchain;
        info.pImageIndices = &window->index;
        const auto result = vkQueuePresentKHR(impl_->device->queue, &info);
        if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
            ++window->submitted;
        else
            impl_->error = "Display presentation failed: Vulkan " + std::to_string(result);
        window->acquired = window->rendering = false;
        if (result == VK_ERROR_OUT_OF_DATE_KHR) {
            vkDeviceWaitIdle(impl_->device->device);
            vkDestroySwapchainKHR(impl_->device->device, window->swapchain, nullptr);
            window->swapchain = VK_NULL_HANDLE;
        }
    }
}
