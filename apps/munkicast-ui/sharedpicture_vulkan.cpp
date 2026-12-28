// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// First: Qt's own way of including it leaves the functions out.
// clang-format off
#include <vulkan/vulkan.h>
// clang-format on

#include "sharedpicture.hpp"

#include <QQuickGraphicsConfiguration>
#include <QQuickWindow>
#include <QSGTexture>
#include <algorithm>
#include <unistd.h>

namespace munkicast::ui {
namespace {

struct VulkanPicture : NativePicture {
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;

    ~VulkanPicture() override {
        vkDestroyImage(device, image, nullptr);
        vkFreeMemory(device, memory, nullptr);
    }

    QSGTexture* texture(QQuickWindow* window, const QSize& size) override {
        return QNativeInterface::QSGVulkanTexture::fromNative(
            image, VK_IMAGE_LAYOUT_GENERAL, window, size, QQuickWindow::TextureIsOpaque);
    }

    void settle() override { vkDeviceWaitIdle(device); }
};

} // namespace

void allow_shared_pictures(QQuickWindow* window) {
    if (!window || window->isSceneGraphInitialized())
        return;
    QQuickGraphicsConfiguration config = window->graphicsConfiguration();
    config.setDeviceExtensions(config.deviceExtensions()
                               << QByteArrayLiteral(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME));
    window->setGraphicsConfiguration(config);
}

std::unique_ptr<NativePicture> native_picture(QQuickWindow* window, const lcut::Gpu::Shared& from) {
    const auto* api = window->rendererInterface();
    if (!api || api->graphicsApi() != QSGRendererInterface::Vulkan)
        return nullptr;
    const auto* phys = static_cast<const VkPhysicalDevice*>(
        api->getResource(window, QSGRendererInterface::PhysicalDeviceResource));
    const auto* device = static_cast<const VkDevice*>(
        api->getResource(window, QSGRendererInterface::DeviceResource));
    // The extension's own function is there only if the device was made with it.
    if (!phys || !device || !vkGetDeviceProcAddr(*device, "vkGetMemoryFdKHR"))
        return nullptr;
    VkPhysicalDeviceIDProperties id{};
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 props{};
    props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props.pNext = &id;
    vkGetPhysicalDeviceProperties2(*phys, &props);
    if (!std::equal(from.card.begin(), from.card.end(), id.deviceUUID))
        return nullptr;

    auto made = std::make_unique<VulkanPicture>();
    made->device = *device;
    VkExternalMemoryImageCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.pNext = &external;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {std::uint32_t(from.width), std::uint32_t(from.height), 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = from.usage;
    if (vkCreateImage(*device, &ci, nullptr, &made->image) != VK_SUCCESS)
        return nullptr;
    VkMemoryDedicatedAllocateInfo own{};
    own.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    own.image = made->image;
    VkImportMemoryFdInfoKHR in{};
    in.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    in.pNext = &own;
    in.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    in.fd = ::dup(from.fd);
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = &in;
    ai.allocationSize = from.size;
    ai.memoryTypeIndex = from.memory_type;
    // Taking it in takes the descriptor too, unless it fails.
    if (in.fd < 0 || vkAllocateMemory(*device, &ai, nullptr, &made->memory) != VK_SUCCESS) {
        if (in.fd >= 0)
            ::close(in.fd);
        return nullptr;
    }
    if (vkBindImageMemory(*device, made->image, made->memory, 0) != VK_SUCCESS)
        return nullptr;
    return made;
}

} // namespace munkicast::ui
