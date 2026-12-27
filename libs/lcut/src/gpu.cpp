// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lcut/gpu.hpp"

#ifndef MUNKICAST_CUT_GPU

namespace lcut {
struct Gpu::Impl {};

Gpu::Gpu(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Gpu::~Gpu() = default;

std::shared_ptr<Gpu> Gpu::open() {
    return nullptr;
}

Image Gpu::canvas(int, int, bool) {
    return {};
}

void Gpu::place(Image&, const Image&, const Placement&) {}

Image Gpu::transition(ldoc::TransitionKind, const Image&, const Image&, double) {
    return {};
}

Image Gpu::filtered(const Image&, const lcomp::VideoFilter&) {
    return {};
}

ImagePtr Gpu::decoded(const AVFrame&, int, int, int) {
    return nullptr;
}

bool Gpu::finish(Image&, bool) {
    return false;
}

std::span<const std::uint8_t> Gpu::wire(const Image&, Wire) {
    return {};
}

bool Gpu::failed() const {
    return true;
}

AVBufferRef* Gpu::device() const {
    return nullptr;
}

const Gpu::Shared* Gpu::shared(const Image&) {
    return nullptr;
}
} // namespace lcut

#else

#include "shaders/cut_place_spv.h"
#include "shaders/cut_transition_spv.h"
#include "shaders/cut_wire_spv.h"
#include "shaders/cut_yuv_spv.h"
#include "shaders/filter_spv.h"

#include <lcomp/composite.hpp>
#include <lcomp/filters.hpp>
#include <lcore/log.hpp>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <list>
#include <map>
#include <mutex>
#include <stdexcept>
#include <unistd.h>
#include <vector>
#include <vulkan/vulkan.h>

namespace lcut {
namespace {

using K = ldoc::TransitionKind;
using M = ldoc::BlendMode;
// The shaders are written against these.
static_assert(int(M::Darken) == 2 && int(M::Luminosity) == 24);
static_assert(int(K::DipToBlack) == 2 && int(K::DipToWhite) == 5 && int(K::WipeRight) == 6 &&
              int(K::Iris) == 10 && int(K::ClockWipe) == 11);

constexpr VkFormat kColour = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat kWorked = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT;
/// Pictures kept for the next of their size. Asking for new memory takes milliseconds.
constexpr VkDeviceSize kSpare = 192ULL * 1024 * 1024;
constexpr std::uint32_t kSets = 256;

void check(VkResult result, const char* what) {
    if (result < 0)
        throw std::runtime_error(std::format("{} ({})", what, int(result)));
}

int bytes_of(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8_UNORM:
        return 1;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R16_UNORM:
        return 2;
    case kWorked:
        return 8;
    default:
        return 4;
    }
}

struct Surface {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkDeviceSize size = 0;
    Gpu::Shared shared;
};

using SurfacePtr = std::shared_ptr<Surface>;

/// The card, FFmpeg's device on it, and the pictures there are to use again.
struct Card : std::enable_shared_from_this<Card> {
    AVBufferRef* ref = nullptr;
    AVHWDeviceContext* context = nullptr;
    AVVulkanDeviceContext* hw = nullptr;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    std::uint32_t family = 0;
    std::uint32_t queue_index = 0;
    VkPhysicalDeviceMemoryProperties memory{};
    std::array<std::uint8_t, 16> uuid{};
    PFN_vkGetMemoryFdKHR memory_fd = nullptr;

    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline yuv = VK_NULL_HANDLE;
    VkPipeline place = VK_NULL_HANDLE;
    VkPipeline mix = VK_NULL_HANDLE;
    VkPipeline wire = VK_NULL_HANDLE;
    VkPipeline filter = VK_NULL_HANDLE;

    std::mutex mutex;
    std::list<std::unique_ptr<Surface>> spare;
    VkDeviceSize spare_bytes = 0;
    std::uint64_t ids = 0;

    static std::shared_ptr<Card> open() {
        static std::mutex one;
        static std::weak_ptr<Card> known;
        const std::scoped_lock lock(one);
        if (auto card = known.lock())
            return card;
        auto card = std::make_shared<Card>();
        card->init();
        known = card;
        return card;
    }

    void init() {
        check(VkResult(av_hwdevice_ctx_create(&ref, AV_HWDEVICE_TYPE_VULKAN, nullptr, nullptr, 0)),
              "no Vulkan device for video");
        context = reinterpret_cast<AVHWDeviceContext*>(ref->data);
        hw = static_cast<AVVulkanDeviceContext*>(context->hwctx);
        device = hw->act_dev;
        VkPhysicalDeviceIDProperties id{};
        id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 props{};
        props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props.pNext = &id;
        vkGetPhysicalDeviceProperties2(hw->phys_dev, &props);
        if (props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
            throw std::runtime_error("the only Vulkan device is this processor");
        std::copy_n(id.deviceUUID, uuid.size(), uuid.begin());
        vkGetPhysicalDeviceMemoryProperties(hw->phys_dev, &memory);

        // One that only computes, if there is one: those that draw have the desktop to see to.
        const AVVulkanDeviceQueueFamily* chosen = nullptr;
        for (int i = 0; i < hw->nb_qf; ++i) {
            const auto& f = hw->qf[i];
            if (f.num > 0 && (f.flags & VK_QUEUE_COMPUTE_BIT) &&
                (!chosen || !(f.flags & VK_QUEUE_GRAPHICS_BIT)))
                chosen = &f;
        }
        if (!chosen)
            throw std::runtime_error("no compute queue");
        family = std::uint32_t(chosen->idx);
        queue_index = std::uint32_t(chosen->num - 1);
        VkDeviceQueueInfo2 qi{};
        qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2;
        qi.flags = hw->queue_flags;
        qi.queueFamilyIndex = family;
        qi.queueIndex = queue_index;
        vkGetDeviceQueue2(device, &qi, &queue);
        if (!queue)
            throw std::runtime_error("the compute queue could not be had");
        for (int i = 0; i < hw->nb_enabled_dev_extensions; ++i)
            if (std::strcmp(hw->enabled_dev_extensions[i],
                            VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) == 0)
                memory_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
                    vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));

        VkSamplerCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        check(vkCreateSampler(device, &si, nullptr, &sampler), "sampler");
        std::array<VkDescriptorSetLayoutBinding, 5> bindings{};
        for (std::uint32_t i = 0; i < bindings.size(); ++i)
            bindings[i] = {i,
                           i == 0   ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                           : i == 4 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                    : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                           1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo li{};
        li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        li.bindingCount = std::uint32_t(bindings.size());
        li.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(device, &li, nullptr, &set_layout), "set layout");
        const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 128};
        VkPipelineLayoutCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pi.setLayoutCount = 1;
        pi.pSetLayouts = &set_layout;
        pi.pushConstantRangeCount = 1;
        pi.pPushConstantRanges = &push;
        check(vkCreatePipelineLayout(device, &pi, nullptr, &layout), "pipeline layout");
        yuv = pipeline(kCutYuvSpv, sizeof kCutYuvSpv);
        place = pipeline(kCutPlaceSpv, sizeof kCutPlaceSpv);
        mix = pipeline(kCutTransitionSpv, sizeof kCutTransitionSpv);
        wire = pipeline(kCutWireSpv, sizeof kCutWireSpv);
        filter = pipeline(kFilterSpv, sizeof kFilterSpv, true);
        lc::info("Timeline pictures: {}", props.properties.deviceName);
    }

    ~Card() {
        if (device) {
            vkDeviceWaitIdle(device);
            for (auto& s : spare)
                destroy(*s);
            for (const VkPipeline p : {yuv, place, mix, wire, filter})
                vkDestroyPipeline(device, p, nullptr);
            vkDestroyPipelineLayout(device, layout, nullptr);
            vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
            vkDestroySampler(device, sampler, nullptr);
        }
        av_buffer_unref(&ref);
    }

    /// `gamma` is for the effects, which are otherwise worked out in linear light.
    VkPipeline pipeline(const std::uint32_t* code, std::size_t size, bool gamma = false) {
        VkShaderModuleCreateInfo mi{};
        mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        mi.codeSize = size;
        mi.pCode = code;
        VkShaderModule module = VK_NULL_HANDLE;
        check(vkCreateShaderModule(device, &mi, nullptr, &module), "shader");
        const VkBool32 yes = VK_TRUE;
        const VkSpecializationMapEntry entry{0, 0, sizeof yes};
        const VkSpecializationInfo constants{1, &entry, sizeof yes, &yes};
        VkComputePipelineCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.stage.pSpecializationInfo = gamma ? &constants : nullptr;
        ci.layout = layout;
        VkPipeline made = VK_NULL_HANDLE;
        const VkResult result =
            vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &made);
        vkDestroyShaderModule(device, module, nullptr);
        check(result, "pipeline");
        return made;
    }

    std::uint32_t memory_type(std::uint32_t bits, VkMemoryPropertyFlags flags) const {
        for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i)
            if ((bits & (1U << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags)
                return i;
        throw std::runtime_error("no such memory on the card");
    }

    void destroy(const Surface& s) const {
        if (s.shared.fd >= 0)
            ::close(s.shared.fd);
        vkDestroyImageView(device, s.view, nullptr);
        vkDestroyImage(device, s.image, nullptr);
        vkFreeMemory(device, s.memory, nullptr);
    }

    std::unique_ptr<Surface> make(int w, int h, VkFormat format) {
        const bool shared = memory_fd && format == kColour;
        auto s = std::make_unique<Surface>();
        s->format = format;
        VkExternalMemoryImageCreateInfo out{};
        out.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        out.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.pNext = shared ? &out : nullptr;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = format;
        ci.extent = {std::uint32_t(w), std::uint32_t(h), 1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        // Planes are only ever sent and read.
        ci.usage = format == kColour || format == kWorked
                       ? kUsage
                       : VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        try {
            check(vkCreateImage(device, &ci, nullptr, &s->image), "picture");
            VkMemoryRequirements need{};
            vkGetImageMemoryRequirements(device, s->image, &need);
            VkMemoryDedicatedAllocateInfo own{};
            own.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
            own.image = s->image;
            VkExportMemoryAllocateInfo ei{};
            ei.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
            ei.pNext = &own;
            ei.handleTypes = out.handleTypes;
            VkMemoryAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            ai.pNext = shared ? static_cast<void*>(&ei) : &own;
            ai.allocationSize = need.size;
            ai.memoryTypeIndex =
                memory_type(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            check(vkAllocateMemory(device, &ai, nullptr, &s->memory), "memory on the card");
            check(vkBindImageMemory(device, s->image, s->memory, 0), "picture memory");
            s->size = need.size;
            VkImageViewCreateInfo vi{};
            vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            vi.image = s->image;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = format;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            check(vkCreateImageView(device, &vi, nullptr, &s->view), "picture view");
            s->shared = {0, -1, w, h, ci.usage, ai.memoryTypeIndex, need.size, uuid};
            if (shared) {
                VkMemoryGetFdInfoKHR gi{};
                gi.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
                gi.memory = s->memory;
                gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
                if (memory_fd(device, &gi, &s->shared.fd) != VK_SUCCESS)
                    s->shared.fd = -1;
            }
        } catch (...) {
            destroy(*s);
            throw;
        }
        return s;
    }

    SurfacePtr take(int w, int h, VkFormat format) {
        std::unique_ptr<Surface> s;
        {
            const std::scoped_lock lock(mutex);
            const auto it = std::ranges::find_if(spare, [&](const auto& x) {
                return x->format == format && x->shared.width == w && x->shared.height == h;
            });
            if (it != spare.end()) {
                s = std::move(*it);
                spare.erase(it);
                spare_bytes -= s->size;
            }
        }
        if (!s) {
            s = make(w, h, format);
            const std::scoped_lock lock(mutex);
            s->shared.id = ++ids;
        }
        return {s.release(), [card = shared_from_this()](Surface* p) { card->give(p); }};
    }

    void let_go() {
        std::list<std::unique_ptr<Surface>> gone;
        {
            const std::scoped_lock lock(mutex);
            gone.swap(spare);
            spare_bytes = 0;
        }
        for (const auto& s : gone)
            destroy(*s);
    }

    void give(Surface* p) {
        std::list<std::unique_ptr<Surface>> gone;
        {
            const std::scoped_lock lock(mutex);
            spare_bytes += p->size;
            spare.emplace_front(p);
            while (spare_bytes > kSpare && spare.size() > 1) {
                spare_bytes -= spare.back()->size;
                gone.splice(gone.end(), spare, std::prev(spare.end()));
            }
        }
        for (const auto& s : gone)
            destroy(*s);
    }
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::uint8_t* mapped = nullptr;
    VkDeviceSize size = 0;
    VkDeviceSize used = 0;
};

} // namespace

struct Gpu::Impl {
    std::shared_ptr<Card> card;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkDescriptorPool sets = VK_NULL_HANDLE;
    VkSemaphore done = VK_NULL_HANDLE;
    std::uint64_t sent = 0;
    std::vector<VkCommandBuffer> commands;
    std::size_t next_command = 0;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    std::uint32_t used_sets = 0;
    std::vector<Buffer> uploads;
    Buffer back;
    /// In use by what has been written down, until the card has done it.
    std::vector<std::shared_ptr<void>> busy;
    std::vector<VkImageView> views;
    std::vector<VkSemaphoreSubmitInfo> waits;
    std::vector<VkSemaphoreSubmitInfo> signals;
    /// Masks and colour tables, by the picture they were sent from.
    std::map<const void*, std::pair<std::weak_ptr<lcomp::Picture>, SurfacePtr>> tables;
    bool failed = false;

    explicit Impl(std::shared_ptr<Card> c) : card(std::move(c)) {
        VkCommandPoolCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pi.queueFamilyIndex = card->family;
        check(vkCreateCommandPool(card->device, &pi, nullptr, &pool), "command pool");
        const VkDescriptorPoolSize sizes[] = {
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kSets},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSets * 3},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSets}};
        VkDescriptorPoolCreateInfo di{};
        di.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        di.maxSets = kSets;
        di.poolSizeCount = 3;
        di.pPoolSizes = sizes;
        check(vkCreateDescriptorPool(card->device, &di, nullptr, &sets), "descriptor pool");
        VkSemaphoreTypeCreateInfo ti{};
        ti.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        si.pNext = &ti;
        check(vkCreateSemaphore(card->device, &si, nullptr, &done), "semaphore");
    }

    ~Impl() {
        const VkDevice d = card->device;
        // Whatever was sent is let finish; what was only written down is dropped.
        if (sent)
            wait_for(sent);
        clear_up();
        for (const Buffer& b : uploads)
            destroy(b);
        destroy(back);
        vkDestroySemaphore(d, done, nullptr);
        vkDestroyDescriptorPool(d, sets, nullptr);
        vkDestroyCommandPool(d, pool, nullptr);
        tables.clear();
        card->let_go();
    }

    void destroy(const Buffer& b) const {
        vkDestroyBuffer(card->device, b.buffer, nullptr);
        vkFreeMemory(card->device, b.memory, nullptr);
    }

    Buffer buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags) {
        Buffer b;
        b.size = size;
        VkBufferCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size = size;
        ci.usage = usage;
        try {
            check(vkCreateBuffer(card->device, &ci, nullptr, &b.buffer), "buffer");
            VkMemoryRequirements need{};
            vkGetBufferMemoryRequirements(card->device, b.buffer, &need);
            VkMemoryAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            ai.allocationSize = need.size;
            ai.memoryTypeIndex = card->memory_type(need.memoryTypeBits, flags);
            check(vkAllocateMemory(card->device, &ai, nullptr, &b.memory), "buffer memory");
            check(vkBindBufferMemory(card->device, b.buffer, b.memory, 0), "buffer memory");
            void* at = nullptr;
            check(vkMapMemory(card->device, b.memory, 0, VK_WHOLE_SIZE, 0, &at), "buffer memory");
            b.mapped = static_cast<std::uint8_t*>(at);
        } catch (...) {
            destroy(b);
            throw;
        }
        return b;
    }

    /// Somewhere for the card to read `size` from. Offsets suit every format sent.
    std::pair<VkBuffer, VkDeviceSize> staged(const std::uint8_t* from, std::size_t stride,
                                             std::size_t row, int rows) {
        const VkDeviceSize size = row * std::size_t(rows);
        auto it =
            std::ranges::find_if(uploads, [&](const Buffer& b) { return b.size - b.used >= size; });
        if (it == uploads.end()) {
            uploads.push_back(buffer(
                std::max<VkDeviceSize>(size, 32ULL * 1024 * 1024), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
            it = std::prev(uploads.end());
        }
        const VkDeviceSize at = it->used;
        if (stride == row)
            std::memcpy(it->mapped + at, from, size);
        else
            for (int y = 0; y < rows; ++y)
                std::memcpy(it->mapped + at + std::size_t(y) * row, from + std::size_t(y) * stride,
                            row);
        it->used = std::min(it->size, (at + size + 255) & ~VkDeviceSize{255});
        return {it->buffer, at};
    }

    VkCommandBuffer recording() {
        if (cmd)
            return cmd;
        if (next_command == commands.size()) {
            VkCommandBufferAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            ai.commandPool = pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            VkCommandBuffer made = VK_NULL_HANDLE;
            check(vkAllocateCommandBuffers(card->device, &ai, &made), "command buffer");
            commands.push_back(made);
        }
        const VkCommandBuffer next = commands[next_command++];
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(next, &bi), "command buffer");
        cmd = next;
        return cmd;
    }

    /// Everything before this is seen by everything after it.
    void settle(VkPipelineStageFlags2 host = 0) {
        VkMemoryBarrier2 b{};
        b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        b.srcStageMask =
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = b.srcStageMask | host;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo di{};
        di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(recording(), &di);
    }

    void turn(VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
        VkImageMemoryBarrier2 b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        VkDependencyInfo di{};
        di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(recording(), &di);
    }

    /// A picture to write all of. What it had in it before is gone.
    SurfacePtr fresh(int w, int h, VkFormat format) {
        SurfacePtr s = card->take(w, h, format);
        busy.push_back(s);
        turn(s->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
             VK_IMAGE_LAYOUT_GENERAL);
        return s;
    }

    SurfacePtr sent_up(const std::uint8_t* from, std::size_t stride, int w, int h,
                       VkFormat format) {
        const SurfacePtr s = fresh(w, h, format);
        const auto [buffer, offset] =
            staged(from, stride, std::size_t(w) * std::size_t(bytes_of(format)), h);
        VkBufferImageCopy copy{};
        copy.bufferOffset = offset;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {std::uint32_t(w), std::uint32_t(h), 1};
        vkCmdCopyBufferToImage(recording(), buffer, s->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        return s;
    }

    SurfacePtr on_card(const Image& image) {
        if (!image.card) {
            if (image.px.empty())
                throw std::runtime_error("a picture with nothing in it");
            image.card =
                sent_up(image.px.data(), image.stride(), image.width, image.height, kColour);
        } else {
            busy.push_back(image.card);
        }
        return std::static_pointer_cast<Surface>(image.card);
    }

    template <typename Push>
    void run(VkPipeline pipeline, const Push& push, VkImageView target,
             std::array<VkImageView, 3> from, int across, int down,
             VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL, VkBuffer buffer = VK_NULL_HANDLE) {
        static_assert(sizeof(Push) <= 128);
        if (across <= 0 || down <= 0)
            return;
        if (used_sets == kSets)
            all_done();
        settle();
        const VkCommandBuffer c = recording();
        VkDescriptorSetAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = sets;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &card->set_layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        check(vkAllocateDescriptorSets(card->device, &ai, &set), "descriptor set");
        ++used_sets;
        const VkDescriptorImageInfo out{VK_NULL_HANDLE, target, VK_IMAGE_LAYOUT_GENERAL};
        std::array<VkDescriptorImageInfo, 3> in{};
        const VkDescriptorBufferInfo bytes{buffer, 0, VK_WHOLE_SIZE};
        std::vector<VkWriteDescriptorSet> writes;
        const auto write = [&](std::uint32_t binding, VkDescriptorType type) -> auto& {
            auto& w = writes.emplace_back();
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = set;
            w.dstBinding = binding;
            w.descriptorCount = 1;
            w.descriptorType = type;
            return w;
        };
        if (target)
            write(0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE).pImageInfo = &out;
        for (std::uint32_t i = 0; i < 3; ++i) {
            in[i] = {card->sampler, from[i] ? from[i] : from[0], layout};
            write(i + 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER).pImageInfo = &in[i];
        }
        if (buffer)
            write(4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER).pBufferInfo = &bytes;
        vkUpdateDescriptorSets(card->device, std::uint32_t(writes.size()), writes.data(), 0,
                               nullptr);
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, card->layout, 0, 1, &set, 0,
                                nullptr);
        vkCmdPushConstants(c, card->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(c, std::uint32_t(across), std::uint32_t(down), 1);
    }

    /// Hand over what is written down so far, without waiting for it.
    void submit() {
        if (!cmd)
            return;
        const VkCommandBuffer c = std::exchange(cmd, VK_NULL_HANDLE);
        check(vkEndCommandBuffer(c), "command buffer");
        VkCommandBufferSubmitInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        ci.commandBuffer = c;
        VkSemaphoreSubmitInfo mine{};
        mine.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        mine.semaphore = done;
        mine.value = sent + 1;
        mine.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        signals.push_back(mine);
        VkSubmitInfo2 si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        si.waitSemaphoreInfoCount = std::uint32_t(waits.size());
        si.pWaitSemaphoreInfos = waits.data();
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &ci;
        si.signalSemaphoreInfoCount = std::uint32_t(signals.size());
        si.pSignalSemaphoreInfos = signals.data();
        // FFmpeg's decoders may be on this queue too.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        if (card->hw->lock_queue)
            card->hw->lock_queue(card->context, card->family, card->queue_index);
        const VkResult result = vkQueueSubmit2(card->queue, 1, &si, VK_NULL_HANDLE);
        if (card->hw->unlock_queue)
            card->hw->unlock_queue(card->context, card->family, card->queue_index);
#pragma GCC diagnostic pop
        waits.clear();
        signals.clear();
        check(result, "the card would not take the work");
        ++sent;
    }

    bool wait_for(std::uint64_t value) const {
        VkSemaphoreWaitInfo wi{};
        wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wi.semaphoreCount = 1;
        wi.pSemaphores = &done;
        wi.pValues = &value;
        // Long past anything it could be doing.
        return vkWaitSemaphores(card->device, &wi, 5'000'000'000ULL) == VK_SUCCESS;
    }

    void clear_up() {
        for (const VkImageView v : views)
            vkDestroyImageView(card->device, v, nullptr);
        views.clear();
        busy.clear();
        for (Buffer& b : uploads)
            b.used = 0;
        used_sets = 0;
        next_command = 0;
    }

    void all_done() {
        submit();
        if (sent && !wait_for(sent))
            throw std::runtime_error("the card stopped answering");
        clear_up();
        check(vkResetDescriptorPool(card->device, sets, 0), "descriptor pool");
        check(vkResetCommandPool(card->device, pool, 0), "command pool");
    }

    void place(const SurfacePtr& canvas, const SurfacePtr& picture, const Placement& where) {
        const double det = where.xx * where.yy - where.xy * where.yx;
        const double x0 = std::max(0.0, where.left);
        const double y0 = std::max(0.0, where.top);
        const double x1 = std::min(double(picture->shared.width), where.right);
        const double y1 = std::min(double(picture->shared.height), where.bottom);
        if (std::abs(det) < 1e-12 || x1 <= x0 || y1 <= y0 || where.opacity <= 0.0)
            return;
        double left = 1e18;
        double right = -1e18;
        double top = 1e18;
        double bottom = -1e18;
        for (const auto& [px, py] : {std::pair{x0, y0}, {x1, y0}, {x0, y1}, {x1, y1}}) {
            const double cx = where.xx * px + where.xy * py + where.tx;
            const double cy = where.yx * px + where.yy * py + where.ty;
            left = std::min(left, cx);
            right = std::max(right, cx);
            top = std::min(top, cy);
            bottom = std::max(bottom, cy);
        }
        const auto within = [](double v, int most) {
            return int(std::clamp(v, 0.0, double(most)));
        };
        const int cx0 = within(std::floor(left), canvas->shared.width);
        const int cx1 = within(std::ceil(right), canvas->shared.width);
        const int cy0 = within(std::floor(top), canvas->shared.height);
        const int cy1 = within(std::ceil(bottom), canvas->shared.height);

        struct {
            std::array<int, 4> rect;
            std::array<float, 4> back;
            std::array<float, 4> edges;
            std::array<float, 4> more;
            std::array<float, 2> size;
            int mode;
        } push{{cx0, cy0, cx1, cy1},
               {float(where.yy / det), float(-where.xy / det), float(-where.yx / det),
                float(where.xx / det)},
               {float(x0), float(y0), float(x1), float(y1)},
               {float(where.tx), float(where.ty),
                float(std::lround(std::clamp(where.opacity, 0.0, 1.0) * 256.0)), float(where.soft)},
               {float(std::hypot(where.xx, where.yx)), float(std::hypot(where.xy, where.yy))},
               int(where.mode)};

        run(card->place, push, canvas->view, {picture->view}, (cx1 - cx0 + 15) / 16,
            (cy1 - cy0 + 15) / 16);
    }

    SurfacePtr decoded(const AVFrame& f, int w, int h, int turns);
};

namespace {

Image as_image(const SurfacePtr& s, bool opaque) {
    Image out;
    out.width = s->shared.width;
    out.height = s->shared.height;
    out.opaque = opaque;
    out.card = s;
    return out;
}

} // namespace

SurfacePtr Gpu::Impl::decoded(const AVFrame& f, int w, int h, int turns) {
    const bool there = f.format == AV_PIX_FMT_VULKAN;
    const auto* frames =
        there ? reinterpret_cast<const AVHWFramesContext*>(f.hw_frames_ctx->data) : nullptr;
    const auto format = AVPixelFormat(there ? frames->sw_format : f.format);
    const auto* desc = av_pix_fmt_desc_get(format);
    if (!desc || desc->nb_components != 3 ||
        (desc->flags &
         (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_BE |
          AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_FLOAT | AV_PIX_FMT_FLAG_BAYER)) ||
        !(desc->flags & AV_PIX_FMT_FLAG_PLANAR) || desc->comp[0].plane != 0)
        return nullptr;
    const int depth = desc->comp[0].depth;
    const int bytes = depth > 8 ? 2 : 1;
    const bool pair = desc->comp[1].plane == desc->comp[2].plane;
    if (desc->comp[0].step != bytes || desc->comp[1].step != (pair ? 2 : 1) * bytes)
        return nullptr;

    // Now and not in the middle, where it would let go of what is being put together here.
    if (used_sets == kSets)
        all_done();
    std::array<VkImageView, 3> planes{};
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
    if (there) {
        layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        auto* vkf = reinterpret_cast<AVVkFrame*>(f.data[0]);
        const auto* hf = static_cast<const AVVulkanFramesContext*>(frames->hwctx);
        const VkFormat* formats = av_vkfmt_from_pixfmt(format);
        AVFrame* kept = av_frame_clone(&f);
        if (!formats || !kept)
            return nullptr;
        busy.emplace_back(kept, [](void* p) {
            auto* frame = static_cast<AVFrame*>(p);
            av_frame_free(&frame);
        });
        const int count = av_pix_fmt_count_planes(format);
        const bool one = count > 1 && !vkf->img[1];
        for (int i = 0; i < count; ++i) {
            // Decoder pictures can be for more than sampling, which a plane of one cannot.
            VkImageViewUsageCreateInfo ui{};
            ui.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
            ui.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
            VkImageViewCreateInfo vi{};
            vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            vi.pNext = &ui;
            vi.image = vkf->img[one ? 0 : i];
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = formats[i];
            vi.subresourceRange = {one ? VkImageAspectFlags(VK_IMAGE_ASPECT_PLANE_0_BIT << i)
                                       : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT),
                                   0, 1, 0, 1};
            VkImageView view = VK_NULL_HANDLE;
            check(vkCreateImageView(card->device, &vi, nullptr, &view), "decoded picture");
            views.push_back(view);
            planes[std::size_t(i)] = view;
        }
        // The decoder may still be writing it, and may want it again to work out the next.
        auto* owner = const_cast<AVHWFramesContext*>(frames);
        hf->lock_frame(owner, vkf);
        for (int i = 0; i < (one ? 1 : count); ++i) {
            if (vkf->layout[i] != layout)
                turn(vkf->img[i], VK_IMAGE_ASPECT_COLOR_BIT, vkf->layout[i], layout);
            vkf->layout[i] = layout;
            vkf->access[i] = VkAccessFlagBits2(VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            VkSemaphoreSubmitInfo s{};
            s.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            s.semaphore = vkf->sem[i];
            s.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            s.value = vkf->sem_value[i];
            waits.push_back(s);
            s.value = ++vkf->sem_value[i];
            signals.push_back(s);
        }
        hf->unlock_frame(owner, vkf);
    } else {
        for (int i = 0; i < (pair ? 2 : 3); ++i) {
            if (!f.data[i] || f.linesize[i] <= 0)
                return nullptr;
            const int pw = i ? AV_CEIL_RSHIFT(f.width, desc->log2_chroma_w) : f.width;
            const int ph = i ? AV_CEIL_RSHIFT(f.height, desc->log2_chroma_h) : f.height;
            const bool two = i && pair;
            planes[std::size_t(i)] =
                sent_up(f.data[i], std::size_t(f.linesize[i]), pw, ph,
                        bytes == 1 ? (two ? VK_FORMAT_R8G8_UNORM : VK_FORMAT_R8_UNORM)
                                   : (two ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R16_UNORM))
                    ->view;
        }
    }
    if (pair)
        planes[2] = planes[1];

    const bool jpeg = format == AV_PIX_FMT_YUVJ420P || format == AV_PIX_FMT_YUVJ422P ||
                      format == AV_PIX_FMT_YUVJ444P;
    const bool full = f.color_range == AVCOL_RANGE_JPEG || jpeg;
    // What a texture's 1 is as a sample, and what a sample is in eighths of a bit.
    const double one = (bytes == 1 ? 255.0 : 65535.0) / double(1 << desc->comp[0].shift);
    const double unit = double(1 << (depth - 8));
    const double most = double((1 << depth) - 1);
    // A file that does not say which matrix it was made with is taken to be what its size says.
    const bool wide = f.colorspace == AVCOL_SPC_BT2020_NCL || f.colorspace == AVCOL_SPC_BT2020_CL;
    const bool hd = f.colorspace == AVCOL_SPC_BT709 ||
                    (f.colorspace == AVCOL_SPC_UNSPECIFIED && f.height >= 720);
    const double kr = wide ? 0.2627 : hd ? 0.2126 : 0.299;
    const double kb = wide ? 0.0593 : hd ? 0.0722 : 0.114;
    const double kg = 1.0 - kr - kb;

    struct {
        std::array<int, 4> size;
        std::array<int, 4> how;
        std::array<float, 4> scale;
        std::array<float, 4> matrix;
    } push{{w, h, f.width, f.height},
           {turns, pair ? desc->comp[1].offset / bytes : 0, pair ? desc->comp[2].offset / bytes : 0,
            desc->log2_chroma_w | desc->log2_chroma_h << 4},
           full ? std::array{float(one / most), 0.0F, float(one / most),
                             float(-double(1 << (depth - 1)) / most)}
                : std::array{float(one / (219.0 * unit)), float(-16.0 / 219.0),
                             float(one / (224.0 * unit)), float(-128.0 / 224.0)},
           {float(2.0 * (1.0 - kr)), float(-2.0 * kb * (1.0 - kb) / kg),
            float(-2.0 * kr * (1.0 - kr) / kg), float(2.0 * (1.0 - kb))}};

    SurfacePtr out = fresh(w, h, kColour);
    run(card->yuv, push, out->view, planes, (w + 15) / 16, (h + 15) / 16, layout);
    // At once: the decoder waits for this before it goes on from the same picture, and the next
    // one asked for may be waited for in what is written down after it.
    if (there)
        submit();
    return out;
}

Gpu::Gpu(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Gpu::~Gpu() = default;

std::shared_ptr<Gpu> Gpu::open() {
    if (const char* wanted = std::getenv("MUNKICAST_RENDER_BACKEND");
        wanted && std::string_view{wanted} == "cpu")
        return nullptr;
    try {
        return std::shared_ptr<Gpu>(new Gpu(std::make_unique<Impl>(Card::open())));
    } catch (const std::exception& e) {
        lc::warn("Timeline pictures are made without the graphics card: {}", e.what());
        return nullptr;
    }
}

bool Gpu::failed() const {
    return impl_->failed;
}

AVBufferRef* Gpu::device() const {
    return impl_->card->ref;
}

namespace {
/// Do `work`, and if the card gives up remember that it has. Nothing after that is tried.
template <typename Work>
void attempt(bool& failed, const Work& work) {
    if (failed)
        return;
    try {
        work();
    } catch (const std::exception& e) {
        lc::warn("The graphics card gave up on a timeline picture: {}", e.what());
        failed = true;
    }
}
} // namespace

Image Gpu::canvas(int w, int h, bool black) {
    Image out;
    out.width = w;
    out.height = h;
    attempt(impl_->failed, [&] {
        const SurfacePtr s = impl_->fresh(w, h, kColour);
        VkClearColorValue value{};
        value.float32[3] = black ? 1.0F : 0.0F;
        const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(impl_->recording(), s->image, VK_IMAGE_LAYOUT_GENERAL, &value, 1,
                             &all);
        out = as_image(s, black);
    });
    return out;
}

void Gpu::place(Image& canvas, const Image& picture, const Placement& where) {
    attempt(impl_->failed,
            [&] { impl_->place(impl_->on_card(canvas), impl_->on_card(picture), where); });
}

Image Gpu::transition(K kind, const Image& from, const Image& to, double t) {
    t = std::clamp(t, 0.0, 1.0);
    const int w = from.width;
    const int h = from.height;
    Placement where;
    where.right = w;
    where.bottom = h;
    if (kind == K::Cut)
        return t < 0.5 ? from : to;
    if (kind == K::Push || kind == K::Slide) {
        Image out = canvas(w, h);
        where.tx = kind == K::Push ? std::round(-t * w) : 0.0;
        place(out, from, where);
        where.tx = std::round((1.0 - t) * w);
        place(out, to, where);
        return out;
    }
    if (kind == K::Zoom) {
        Image out = canvas(w, h);
        place(out, to, where);
        where.xx = where.yy = 1.0 + t * 1.5;
        where.tx = w / 2.0 * (1.0 - where.xx);
        where.ty = h / 2.0 * (1.0 - where.yy);
        where.opacity = 1.0 - t;
        place(out, from, where);
        return out;
    }
    Image out;
    out.width = w;
    out.height = h;
    attempt(impl_->failed, [&] {
        const SurfacePtr a = impl_->on_card(from);
        const SurfacePtr b = impl_->on_card(to);
        const SurfacePtr s = impl_->fresh(w, h, kColour);
        struct {
            int kind;
            float t;
        } push{int(kind), float(t)};
        impl_->run(impl_->card->mix, push, s->view, {a->view, b->view}, (w + 15) / 16,
                   (h + 15) / 16);
        out = as_image(s, false);
    });
    return out;
}

Image Gpu::filtered(const Image& picture, const lcomp::VideoFilter& filter) {
    Image out = picture;
    attempt(impl_->failed, [&] {
        const SurfacePtr from = impl_->on_card(picture);
        SurfacePtr table;
        if (filter.auxiliary) {
            auto& tables = impl_->tables;
            std::erase_if(tables, [](const auto& t) { return t.second.first.expired(); });
            auto& [weak, known] = tables[filter.auxiliary.get()];
            if (!known) {
                const lcomp::Picture& p = *filter.auxiliary;
                known = impl_->sent_up(p.read_from(), p.stride, p.width, p.height, kColour);
                weak = filter.auxiliary;
            } else {
                impl_->busy.push_back(known);
            }
            table = known;
        }
        const SurfacePtr s = impl_->fresh(filter.width, filter.height, kWorked);
        struct {
            std::array<int, 4> info;
            std::array<float, 16> values;
        } push{{(filter.kind == 8 || filter.kind == 9) && !table ? 0 : filter.kind, 0, 0, 0},
               filter.values};
        impl_->run(impl_->card->filter, push, s->view,
                   {from->view, table ? table->view : from->view}, (filter.width + 15) / 16,
                   (filter.height + 15) / 16);
        out = as_image(s, false);
    });
    return out;
}

ImagePtr Gpu::decoded(const AVFrame& frame, int w, int h, int turns) {
    ImagePtr out;
    attempt(impl_->failed, [&] {
        if (const SurfacePtr s = impl_->decoded(frame, w, h, turns))
            out = std::make_shared<Image>(as_image(s, true));
    });
    return out;
}

bool Gpu::finish(Image& image, bool memory) {
    attempt(impl_->failed, [&] {
        const std::size_t size = image.stride() * std::size_t(image.height);
        if (memory) {
            SurfacePtr s = impl_->on_card(image);
            if (s->format != kColour) {
                Image plain = canvas(image.width, image.height);
                Placement whole;
                whole.right = image.width;
                whole.bottom = image.height;
                place(plain, image, whole);
                s = impl_->on_card(plain);
                image.card = plain.card;
            }
            Buffer& back = impl_->back;
            if (back.size < size) {
                impl_->all_done();
                impl_->destroy(std::exchange(back, {}));
                back = impl_->buffer(
                    size, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                        VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            }
            impl_->settle();
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {std::uint32_t(image.width), std::uint32_t(image.height), 1};
            vkCmdCopyImageToBuffer(impl_->recording(), s->image, VK_IMAGE_LAYOUT_GENERAL,
                                   back.buffer, 1, &copy);
            impl_->settle(VK_PIPELINE_STAGE_2_HOST_BIT);
        }
        impl_->all_done();
        if (memory)
            image.px.assign(impl_->back.mapped, impl_->back.mapped + size);
    });
    return !impl_->failed;
}

std::span<const std::uint8_t> Gpu::wire(const Image& image, Wire layout) {
    // The shader writes whole words, which is four pixels across.
    if (image.width % 4 || image.height % 2)
        return {};
    const bool ten = layout == Wire::Yuv422p10;
    const std::size_t w = std::size_t(image.width);
    const std::size_t h = std::size_t(image.height);
    const std::size_t size = ten ? w * h * 4 : w * h * 3 / 2;
    attempt(impl_->failed, [&] {
        Buffer& back = impl_->back;
        if (back.size < size) {
            impl_->all_done();
            impl_->destroy(std::exchange(back, {}));
            back = impl_->buffer(
                size, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        }
        const std::array<int, 4> push{image.width, image.height, image.width * (ten ? 2 : 1), ten};
        impl_->run(impl_->card->wire, push, VK_NULL_HANDLE, {impl_->on_card(image)->view},
                   (image.width / 4 + 7) / 8, (image.height / (ten ? 1 : 2) + 7) / 8,
                   VK_IMAGE_LAYOUT_GENERAL, back.buffer);
        impl_->settle(VK_PIPELINE_STAGE_2_HOST_BIT);
        impl_->all_done();
    });
    if (impl_->failed)
        return {};
    return {impl_->back.mapped, size};
}

const Gpu::Shared* Gpu::shared(const Image& image) {
    const auto* s = static_cast<const Surface*>(image.card.get());
    return s && s->format == kColour && s->shared.fd >= 0 ? &s->shared : nullptr;
}

} // namespace lcut

#endif
