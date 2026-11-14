// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lcomp/composite.hpp>
#include <array>

namespace lcomp {

/// Native Metal executor for the shared scene plan. Outputs remain compatible with preview IPC
/// and encoders accepting host RGBA. With nv12_size, the output instead retains an IOSurface
/// NV12 buffer at the requested size, using bilinear resizing. One instance owns one canvas.
class MetalCompositor {
  public:
    static std::unique_ptr<MetalCompositor> create(std::string& error);
    ~MetalCompositor();
    [[nodiscard]] static bool supports(const DrawPlan& plan);
    [[nodiscard]] std::optional<Picture> render(const DrawPlan& plan, std::uint32_t max_edge,
                                               std::string& error, Picture* full_output = nullptr,
                                               std::array<std::uint32_t, 2> nv12_size = {});

  private:
    MetalCompositor();
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace lcomp
