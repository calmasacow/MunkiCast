// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "projectors_win32.hpp"

#include "vk_ctx_internal.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <format>
#include <mutex>
#include <thread>
#include "lcapture/d3d11.hpp"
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

// Window messages, swapchain allocation and presentation never run on the output thread.
class ProjectorBackend {
  public:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit ProjectorBackend(munkicast::rhi::VkCtx*);
    ~ProjectorBackend();
    std::string control(const std::string&, const ldoc::Project&);
    std::optional<std::chrono::nanoseconds> pump(const ldoc::Project&);
    bool wants(const ldoc::Id&) const;
    std::vector<munkicast::rhi::PresentationTarget> acquire(const ldoc::Id&);
    void present(const ldoc::Id&);
};

struct ProjectorBackend::Impl {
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
            if (window.acquired)
                (void)vkWaitForFences(device->device, 1, &window.fence, VK_TRUE, 2'000'000'000ULL);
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
        if (window.acquired)
            checked(vkWaitForFences(device->device, 1, &window.fence, VK_TRUE, 2'000'000'000ULL),
                    "Wait for acquired display image");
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

ProjectorBackend::ProjectorBackend(munkicast::rhi::VkCtx* device)
    : impl_(std::make_unique<Impl>()) {
    impl_->device = device;
}

ProjectorBackend::~ProjectorBackend() {
    for (auto& window : impl_->windows)
        impl_->close(*window);
}

std::string ProjectorBackend::control(const std::string& json, const ldoc::Project& project) {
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

std::optional<std::chrono::nanoseconds> ProjectorBackend::pump(const ldoc::Project& project) {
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

bool ProjectorBackend::wants(const ldoc::Id& canvas) const {
    return std::ranges::any_of(impl_->windows,
                               [&](const auto& window) { return window->canvas == canvas; });
}

std::vector<munkicast::rhi::PresentationTarget> ProjectorBackend::acquire(const ldoc::Id& canvas) {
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

void ProjectorBackend::present(const ldoc::Id& canvas) {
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

struct WindowsProjectors::Impl {
    struct Snapshot {
        std::string json = R"({"windows":[],"error":"","presentationFeedback":false})";
        std::vector<ldoc::Id> canvases;
    };

    struct Command {
        std::string json;
        ldoc::Project project;
    };

    std::string selector;
    bool supported = false;
    std::atomic<unsigned> pending{0};
    std::atomic<bool> failed{false};
    std::atomic<std::shared_ptr<const Snapshot>> state{std::make_shared<Snapshot>()};
    std::atomic<std::shared_ptr<const std::vector<ldoc::Canvas>>> canvases{
        std::make_shared<const std::vector<ldoc::Canvas>>()};
    std::mutex mutex;
    std::condition_variable_any ready;
    std::deque<Command> commands;

    struct Frame {
        ldoc::Id canvas;
        std::shared_ptr<const munkicast::capture::D3d11Frame> image;
    };

    std::vector<Frame> incoming;
    // Declared last: joins before queued frame leases and shared state are destroyed.
    std::jthread thread;

    explicit Impl(munkicast::rhi::VkCtx* original) {
        if (!original || !munkicast::rhi::vk_d3d11_device(*original, true))
            return;
        for (const auto byte : munkicast::rhi::vk_device_uuid(*original))
            selector += std::format("{:02x}", byte);
        supported = true;
        thread = std::jthread([this](std::stop_token stop) { run(stop); });
    }

    std::string status() const {
        auto json = QJsonDocument::fromJson(QByteArray::fromStdString(state.load()->json)).object();
        json["pending"] = pending.load() != 0;
        return QJsonDocument(json).toJson(QJsonDocument::Compact).toStdString();
    }

    void snapshot(const std::string& json) {
        auto next = std::make_shared<Snapshot>();
        next->json = json;
        const auto rows =
            QJsonDocument::fromJson(QByteArray::fromStdString(json)).object()["windows"].toArray();
        for (const auto& row : rows)
            if (auto canvas = ldoc::Id::parse(row.toObject()["canvas"].toString().toStdString()))
                next->canvases.push_back(*canvas);
        state.store(std::move(next));
    }

    void run(std::stop_token stop) {
        const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try {
            if (FAILED(initialized))
                throw std::runtime_error("Cannot initialize display COM thread");
            // Dedicated logical device/queue: display WaitIdle/Present cannot serialize encoding.
            std::string setup_error;
            auto device = munkicast::rhi::vk_init(selector, setup_error);
            if (!device)
                throw std::runtime_error(setup_error);
            auto compositor = munkicast::rhi::GpuCompositor::create(*device, setup_error);
            if (!compositor)
                throw std::runtime_error(setup_error);
            auto backend = std::make_unique<ProjectorBackend>(device.get());
            std::vector<Frame> frames;
            ldoc::Project project;
            while (!stop.stop_requested()) {
                std::deque<Command> work;
                {
                    std::unique_lock lock(mutex);
                    const auto work_ready = [&] { return !commands.empty() || !incoming.empty(); };
                    if (state.load()->canvases.empty())
                        ready.wait(lock, stop, work_ready);
                    else
                        ready.wait_for(lock, stop, std::chrono::milliseconds(4), work_ready);
                    if (stop.stop_requested())
                        break;
                    work.swap(commands);
                    for (auto& frame : incoming) {
                        const auto found = std::ranges::find(frames, frame.canvas, &Frame::canvas);
                        if (found == frames.end())
                            frames.push_back(std::move(frame));
                        else
                            *found = std::move(frame);
                    }
                    incoming.clear();
                }
                project.canvases = *canvases.load();
                for (auto& command : work) {
                    snapshot(backend->control(command.json, command.project));
                    pending.fetch_sub(1);
                }
                backend->pump(project);
                std::erase_if(frames,
                              [&](const auto& frame) { return !backend->wants(frame.canvas); });
                for (const auto& frame : frames) {
                    const auto targets = backend->acquire(frame.canvas);
                    if (targets.empty())
                        continue;
                    const auto& desc = frame.image->allocation->description;
                    lcomp::DrawPlan plan;
                    plan.width = static_cast<int>(desc.Width);
                    plan.height = static_cast<int>(desc.Height);
                    plan.status = lcomp::PictureStatus::Complete;
                    lcomp::DrawOp image;
                    image.rect = {0, 0, plan.width, plan.height};
                    image.image.width = plan.width;
                    image.image.height = plan.height;
                    image.device_image = frame.image.get();
                    image.frame_owner = frame.image;
                    plan.ops.push_back(std::move(image));
                    std::string error;
                    if (!compositor->render(plan, 1, error, nullptr, targets))
                        throw std::runtime_error(error);
                    backend->present(frame.canvas);
                }
                snapshot(backend->impl_->state());
            }
        } catch (const std::exception& e) {
            failed.store(true);
            pending.store(0);
            snapshot(QJsonDocument(QJsonObject{{"windows", QJsonArray{}},
                                               {"error", QString::fromUtf8(e.what())}})
                         .toJson(QJsonDocument::Compact)
                         .toStdString());
        }
        if (SUCCEEDED(initialized))
            CoUninitialize();
    }
};

WindowsProjectors::WindowsProjectors(munkicast::rhi::VkCtx* device)
    : impl_(std::make_unique<Impl>(device)) {}

WindowsProjectors::~WindowsProjectors() = default;

std::string WindowsProjectors::control(const std::string& json, const ldoc::Project& project) {
    const auto failure = [](const char* message) {
        return QJsonDocument(
                   QJsonObject{{"windows", QJsonArray{}}, {"error", QString::fromUtf8(message)}})
            .toJson(QJsonDocument::Compact)
            .toStdString();
    };
    QJsonParseError error;
    const auto parsed = QJsonDocument::fromJson(QByteArray::fromStdString(json), &error);
    if (json.size() > 4096 || error.error != QJsonParseError::NoError || !parsed.isObject())
        return failure("Invalid projector JSON");
    if (parsed.object().value("status").toBool() || impl_->failed.load())
        return impl_->status();
    if (!impl_->supported)
        return failure("Projectors require GPU texture sharing");
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || impl_->commands.size() >= 16)
        return failure("Projector control queue is busy");
    ldoc::Project selected;
    selected.canvases = project.canvases;
    impl_->commands.push_back({json, std::move(selected)});
    impl_->pending.fetch_add(1);
    impl_->ready.notify_one();
    return impl_->status();
}

std::optional<std::chrono::nanoseconds> WindowsProjectors::pump(const ldoc::Project& project) {
    auto current = impl_->canvases.load();
    if (*current != project.canvases)
        impl_->canvases.store(std::make_shared<const std::vector<ldoc::Canvas>>(project.canvases));
    return impl_->state.load()->canvases.empty()
               ? std::nullopt
               : std::optional{std::chrono::nanoseconds(16'666'667)};
}

bool WindowsProjectors::wants(const ldoc::Id& canvas) const {
    const auto state = impl_->state.load();
    return std::ranges::find(state->canvases, canvas) != state->canvases.end();
}

void WindowsProjectors::publish(const ldoc::Id& canvas,
                                std::shared_ptr<const munkicast::capture::D3d11Frame> frame) {
    if (!frame)
        return;
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock)
        return; // A slow window drops its update, never an output frame.
    const auto found = std::ranges::find(impl_->incoming, canvas, &Impl::Frame::canvas);
    if (found != impl_->incoming.end())
        found->image = std::move(frame);
    else if (impl_->incoming.size() < 4)
        impl_->incoming.push_back({canvas, std::move(frame)});
    impl_->ready.notify_one();
}
