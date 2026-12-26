// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk_ctx_internal.hpp"

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <format>
#include <lrhi/vulkan.hpp>
#include <stdexcept>
#include <windows.h>

namespace munkicast::rhi {
namespace {
void checked(VkResult result, const char* action) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::format("{}: Vulkan {}", action, static_cast<int>(result)));
}

VKAPI_ATTR VkBool32 VKAPI_CALL validation_message(VkDebugUtilsMessageSeverityFlagBitsEXT,
                                                  VkDebugUtilsMessageTypeFlagsEXT,
                                                  const VkDebugUtilsMessengerCallbackDataEXT* data,
                                                  void*) {
    std::fprintf(stderr, "Vulkan validation: %s\n", data->pMessage);
    return VK_FALSE;
}

bool importable(VkPhysicalDevice device, VkFormat format, VkImageUsageFlags usage) {
    VkPhysicalDeviceExternalImageFormatInfo external{};
    external.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
    external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    VkPhysicalDeviceImageFormatInfo2 info{};
    info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
    info.pNext = &external;
    info.format = format;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    VkExternalImageFormatProperties memory{};
    memory.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
    VkImageFormatProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
    properties.pNext = &memory;
    return vkGetPhysicalDeviceImageFormatProperties2(device, &info, &properties) == VK_SUCCESS &&
           (memory.externalMemoryProperties.externalMemoryFeatures &
            VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);
}

void open_d3d11(VkCtx& ctx) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    auto result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(result))
        result = factory->EnumAdapterByLuid(ctx.adapter_luid, IID_PPV_ARGS(&adapter));
    ComPtr<ID3D11DeviceContext> immediate;
    if (SUCCEEDED(result))
        result =
            D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                              D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                              nullptr, 0, D3D11_SDK_VERSION, &ctx.d3d11, nullptr, &immediate);
    ComPtr<ID3D11Multithread> threads;
    if (SUCCEEDED(result))
        result = immediate.As(&threads);
    if (FAILED(result)) {
        ctx.d3d11.Reset();
        return;
    }
    threads->SetMultithreadProtected(TRUE);
}
} // namespace

VkCtxPtr vk_init(const std::string& selector, std::string& error) {
    VkCtxPtr ctx(new VkCtx());
    try {
        // Keep the optional system loader for process lifetime; delay imports allow CPU-only PCs.
        static const HMODULE loader =
            LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!loader)
            throw std::runtime_error(
                "Vulkan loader unavailable; install a supporting graphics driver");
        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = "MunkiCast";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo instance{};
        instance.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instance.pApplicationInfo = &app;
        const bool validation = std::getenv("MUNKICAST_VULKAN_VALIDATION") != nullptr;
        const char* surfaces[] = {VK_KHR_SURFACE_EXTENSION_NAME,
                                  VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
                                  VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
        const char* layer = "VK_LAYER_KHRONOS_validation";
        VkDebugUtilsMessengerCreateInfoEXT debug{};
        debug.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        debug.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        debug.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        debug.pfnUserCallback = validation_message;
        if (validation) {
            instance.pNext = &debug;
            instance.enabledLayerCount = 1;
            instance.ppEnabledLayerNames = &layer;
        }
        instance.enabledExtensionCount = validation ? 3 : 2;
        instance.ppEnabledExtensionNames = surfaces;
        checked(vkCreateInstance(&instance, nullptr, &ctx->instance), "create Vulkan instance");
        if (validation) {
            const auto create_debug = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(ctx->instance, "vkCreateDebugUtilsMessengerEXT"));
            if (create_debug)
                checked(create_debug(ctx->instance, &debug, nullptr, &ctx->debug_messenger),
                        "create Vulkan validation messenger");
        }
        std::uint32_t count = 0;
        checked(vkEnumeratePhysicalDevices(ctx->instance, &count, nullptr), "enumerate GPUs");
        std::vector<VkPhysicalDevice> devices(count);
        checked(vkEnumeratePhysicalDevices(ctx->instance, &count, devices.data()), "read GPUs");
        int best = -1;
        for (auto device : devices) {
            VkPhysicalDeviceIDProperties id{};
            id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
            VkPhysicalDeviceProperties2 properties{};
            properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            properties.pNext = &id;
            vkGetPhysicalDeviceProperties2(device, &properties);
            if (properties.properties.apiVersion < VK_API_VERSION_1_3)
                continue;
            std::string uuid;
            for (auto byte : id.deviceUUID)
                uuid += std::format("{:02x}", byte);
            if (!selector.empty() && selector != uuid &&
                selector != properties.properties.deviceName)
                continue;
            const int score =
                properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 2
                : properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1
                                                                                             : 0;
            std::uint32_t families = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(device, &families, nullptr);
            std::vector<VkQueueFamilyProperties> queues(families);
            vkGetPhysicalDeviceQueueFamilyProperties(device, &families, queues.data());
            for (std::uint32_t i = 0; i < families; ++i) {
                constexpr auto required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
                if ((queues[i].queueFlags & required) != required || score <= best)
                    continue;
                best = score;
                ctx->phys = device;
                ctx->queue_family = i;
                ctx->device_name = properties.properties.deviceName;
                std::copy(std::begin(id.deviceUUID), std::end(id.deviceUUID), ctx->uuid.begin());
                if (id.deviceLUIDValid)
                    std::memcpy(&ctx->adapter_luid, id.deviceLUID, sizeof(ctx->adapter_luid));
            }
        }
        if (!ctx->phys)
            throw std::runtime_error("No matching Vulkan 1.3 graphics/compute device");
        VkPhysicalDeviceFeatures available{}, enabled{};
        vkGetPhysicalDeviceFeatures(ctx->phys, &available);
        enabled.shaderInt64 = available.shaderInt64;
        enabled.shaderStorageImageExtendedFormats = available.shaderStorageImageExtendedFormats;
        const float priority = 1;
        VkDeviceQueueCreateInfo queue{};
        queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queue.queueFamilyIndex = ctx->queue_family;
        queue.queueCount = 1;
        queue.pQueuePriorities = &priority;
        VkDeviceCreateInfo device{};
        device.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        device.queueCreateInfoCount = 1;
        device.pQueueCreateInfos = &queue;
        device.pEnabledFeatures = &enabled;
        std::uint32_t extension_count = 0;
        checked(vkEnumerateDeviceExtensionProperties(ctx->phys, nullptr, &extension_count, nullptr),
                "enumerate device extensions");
        std::vector<VkExtensionProperties> available_extensions(extension_count);
        checked(vkEnumerateDeviceExtensionProperties(ctx->phys, nullptr, &extension_count,
                                                     available_extensions.data()),
                "read device extensions");
        const auto supports = [&](const char* name) {
            return std::ranges::any_of(available_extensions, [&](const auto& item) {
                return std::strcmp(item.extensionName, name) == 0;
            });
        };
        std::vector<const char*> extensions{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        if (supports(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) &&
            supports(VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME) &&
            importable(ctx->phys, VK_FORMAT_B8G8R8A8_UNORM,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
            open_d3d11(*ctx);
            if (ctx->d3d11) {
                extensions.push_back(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
                extensions.push_back(VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME);
                ctx->d3d11_encode =
                    importable(ctx->phys, VK_FORMAT_R8G8B8A8_UNORM,
                               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
            }
        }
        device.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
        device.ppEnabledExtensionNames = extensions.data();
        checked(vkCreateDevice(ctx->phys, &device, nullptr, &ctx->device), "create Vulkan device");
        vkGetDeviceQueue(ctx->device, ctx->queue_family, 0, &ctx->queue);
        if (ctx->d3d11) {
            ctx->get_win32_memory_properties =
                reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
                    vkGetDeviceProcAddr(ctx->device, "vkGetMemoryWin32HandlePropertiesKHR"));
            if (!ctx->get_win32_memory_properties) {
                ctx->d3d11.Reset();
                ctx->d3d11_encode = false;
            }
        }
        VkCommandPoolCreateInfo pool{};
        pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool.queueFamilyIndex = ctx->queue_family;
        checked(vkCreateCommandPool(ctx->device, &pool, nullptr, &ctx->pool),
                "create command pool");
        return ctx;
    } catch (const std::exception& failure) {
        error = failure.what();
        return nullptr;
    }
}

void vk_destroy(VkCtx* ctx) {
    if (!ctx)
        return;
    if (ctx->device) {
        vkDeviceWaitIdle(ctx->device);
        if (ctx->on_destroy)
            ctx->on_destroy(*ctx);
        if (ctx->pool)
            vkDestroyCommandPool(ctx->device, ctx->pool, nullptr);
        vkDestroyDevice(ctx->device, nullptr);
    }
    if (ctx->debug_messenger) {
        const auto destroy_debug = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(ctx->instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (destroy_debug)
            destroy_debug(ctx->instance, ctx->debug_messenger, nullptr);
    }
    if (ctx->instance)
        vkDestroyInstance(ctx->instance, nullptr);
    delete ctx;
}

std::string vk_device_name(VkCtx& ctx) {
    return ctx.device_name;
}

std::array<std::uint8_t, 16> vk_device_uuid(VkCtx& ctx) {
    return ctx.uuid;
}

ID3D11Device* vk_d3d11_device(VkCtx& ctx, bool encoder) {
    return encoder && !ctx.d3d11_encode ? nullptr : ctx.d3d11.Get();
}
} // namespace munkicast::rhi
