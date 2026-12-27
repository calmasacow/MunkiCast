// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// First: Qt's own way of including it leaves the functions out.
#ifdef MUNKICAST_SHARED_PICTURES
#include <vulkan/vulkan.h>
#endif

#include "sharedpicture.hpp"

#include <QImage>
#include <QQuickGraphicsConfiguration>
#include <QQuickWindow>
#include <QSGImageNode>
#include <lcut/gpu.hpp>

#ifdef MUNKICAST_SHARED_PICTURES
#include <algorithm>
#include <cstring>
#include <unistd.h>
#endif

namespace munkicast::ui {

void allow_shared_pictures(QQuickWindow* window) {
#ifdef MUNKICAST_SHARED_PICTURES
    if (!window || window->isSceneGraphInitialized())
        return;
    QQuickGraphicsConfiguration config = window->graphicsConfiguration();
    config.setDeviceExtensions(config.deviceExtensions()
                               << QByteArrayLiteral(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME));
    window->setGraphicsConfiguration(config);
#else
    Q_UNUSED(window)
#endif
}

#ifdef MUNKICAST_SHARED_PICTURES
struct PictureNode::Import {
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::uint64_t used = 0;

    ~Import() {
        vkDestroyImage(device, image, nullptr);
        vkFreeMemory(device, memory, nullptr);
    }
};

PictureNode::Import* PictureNode::import(const lcut::Image& picture) {
    const lcut::Gpu::Shared* from = lcut::Gpu::shared(picture);
    if (!from)
        return nullptr;
    if (const auto it = imports_.find(from->id); it != imports_.end())
        return it->second.get();
    const auto* api = window_->rendererInterface();
    if (!api || api->graphicsApi() != QSGRendererInterface::Vulkan)
        return nullptr;
    const auto* phys = static_cast<const VkPhysicalDevice*>(
        api->getResource(window_, QSGRendererInterface::PhysicalDeviceResource));
    const auto* device = static_cast<const VkDevice*>(
        api->getResource(window_, QSGRendererInterface::DeviceResource));
    // The extension's own function is there only if the device was made with it.
    if (!phys || !device || !vkGetDeviceProcAddr(*device, "vkGetMemoryFdKHR"))
        return nullptr;
    VkPhysicalDeviceIDProperties id{};
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 props{};
    props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props.pNext = &id;
    vkGetPhysicalDeviceProperties2(*phys, &props);
    if (!std::equal(from->card.begin(), from->card.end(), id.deviceUUID))
        return nullptr;

    auto made = std::make_unique<Import>();
    made->device = *device;
    VkExternalMemoryImageCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.pNext = &external;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {std::uint32_t(from->width), std::uint32_t(from->height), 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = from->usage;
    if (vkCreateImage(*device, &ci, nullptr, &made->image) != VK_SUCCESS)
        return nullptr;
    VkMemoryDedicatedAllocateInfo own{};
    own.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    own.image = made->image;
    VkImportMemoryFdInfoKHR in{};
    in.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    in.pNext = &own;
    in.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    in.fd = ::dup(from->fd);
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = &in;
    ai.allocationSize = from->size;
    ai.memoryTypeIndex = from->memory_type;
    // Taking it in takes the descriptor too, unless it fails.
    if (in.fd < 0 || vkAllocateMemory(*device, &ai, nullptr, &made->memory) != VK_SUCCESS) {
        if (in.fd >= 0)
            ::close(in.fd);
        return nullptr;
    }
    if (vkBindImageMemory(*device, made->image, made->memory, 0) != VK_SUCCESS)
        return nullptr;
    return imports_.emplace(from->id, std::move(made)).first->second.get();
}
#else
struct PictureNode::Import {};

PictureNode::Import* PictureNode::import(const lcut::Image&) {
    return nullptr;
}
#endif

PictureNode::PictureNode(QQuickWindow* window) : window_(window) {}

PictureNode::~PictureNode() {
#ifdef MUNKICAST_SHARED_PICTURES
    // Nothing may be reading them when they go, and this is not a time anyone is watching.
    if (!imports_.empty())
        vkDeviceWaitIdle(imports_.begin()->second->device);
#endif
}

void PictureNode::put(QSGTexture* texture, const QSize& size) {
    if (!image_) {
        image_ = window_->createImageNode();
        image_->setOwnsTexture(true);
        image_->setFiltering(QSGTexture::Linear);
        image_->setTexture(texture);
        appendChildNode(image_);
    } else {
        image_->setTexture(texture);
    }
    image_->setSourceRect(QRectF(QPointF(0, 0), QSizeF(size)));
}

bool PictureNode::show(const lcut::ImagePtr& picture) {
#ifdef MUNKICAST_SHARED_PICTURES
    if (!held_.empty() && held_.back() == picture)
        return true;
    Import* const in = import(*picture);
    if (!in)
        return false;
    QSGTexture* const texture = QNativeInterface::QSGVulkanTexture::fromNative(
        in->image, VK_IMAGE_LAYOUT_GENERAL, window_, QSize(picture->width, picture->height),
        QQuickWindow::TextureIsOpaque);
    if (!texture)
        return false;
    in->used = ++shown_;
    put(texture, QSize(picture->width, picture->height));
    // Three screenfuls can be on their way at once. After that it may be drawn over.
    held_.push_back(picture);
    if (held_.size() > 5)
        held_.pop_front();
    // Another size of viewer is another set of pictures; the last set goes once it is unused.
    if (imports_.size() > 40)
        std::erase_if(imports_, [&](const auto& i) { return i.second->used + 20 < shown_; });
    return true;
#else
    Q_UNUSED(picture)
    return false;
#endif
}

void PictureNode::show(const QImage& picture) {
    held_.clear();
    put(window_->createTextureFromImage(picture, QQuickWindow::TextureIsOpaque), picture.size());
}

void PictureNode::place(const QRectF& where) {
    if (image_)
        image_->setRect(where);
}

} // namespace munkicast::ui
