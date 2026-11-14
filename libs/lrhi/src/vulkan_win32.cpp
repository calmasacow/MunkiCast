// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk_ctx_internal.hpp"

#include <algorithm>
#include <cstring>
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
        const char* surfaces[] = {VK_KHR_SURFACE_EXTENSION_NAME,
                                  VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
        instance.enabledExtensionCount = 2;
        instance.ppEnabledExtensionNames = surfaces;
        checked(vkCreateInstance(&instance, nullptr, &ctx->instance), "create Vulkan instance");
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
        const char* extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        device.enabledExtensionCount = 1;
        device.ppEnabledExtensionNames = extensions;
        checked(vkCreateDevice(ctx->phys, &device, nullptr, &ctx->device), "create Vulkan device");
        vkGetDeviceQueue(ctx->device, ctx->queue_family, 0, &ctx->queue);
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
} // namespace munkicast::rhi
