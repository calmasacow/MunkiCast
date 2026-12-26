// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lcomp/composite.hpp>
#include <lrhi/vulkan.hpp>
#include <span>

namespace munkicast::rhi {

/// A compositor-owned display slot. A foreign slot has been released by Wayland before
/// being reused; the GPU must acquire ownership before overwriting it. Never write a slot
/// still on screen. Display backpressure drops an update instead of blocking the encoder.
struct PresentationTarget {
    const capture::DmabufImage* image = nullptr;
    bool foreign = false;
    bool swapchain = false; ///< Native presentation image; finish in PRESENT_SRC_KHR.
};

/// Executes the shared plan on one device. With `nv12_output`, `full_output` comes back as a
/// GPU-resident NV12 frame (`Picture::nv12`) when possible, and as RGBA pixels otherwise.
/// `host_nv12_output` instead requests host NV12 for even-sized encoder frames. Preview
/// pictures remain RGBA. With asynchronous_output and native D3D11 output, preview may be
/// one published frame behind; GPU input leases stay retained until completion. Caller must
/// use one canvas per compositor for deferred previews. Other outputs stay synchronous.
/// `display_output` requests an independent shared RGBA lease for a display thread/device;
/// no window-system or presentation call is needed on the producer's output clock.
/// The device must outlive the compositor.
class GpuCompositor {
  public:
    static std::unique_ptr<GpuCompositor> create(VkCtx& device, std::string& error);
    ~GpuCompositor();
    /// Warm shared surfaces before output starts; no allocation during projector activation.
    void prepare_native_output(int width, int height);
    [[nodiscard]] std::optional<lcomp::Picture>
    render(const lcomp::DrawPlan& plan, std::uint32_t max_edge, std::string& error,
           lcomp::Picture* full_output = nullptr, std::span<const PresentationTarget> displays = {},
           bool nv12_output = false, bool host_nv12_output = false, bool d3d11_output = false,
           bool asynchronous_output = false, lcomp::Picture* display_output = nullptr,
           bool readback_preview = true, bool borrow_preview = false);

  private:
    GpuCompositor();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace munkicast::rhi
