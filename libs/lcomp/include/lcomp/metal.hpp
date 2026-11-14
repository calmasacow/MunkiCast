// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lcomp/composite.hpp>

namespace lcomp {

/// Native Metal executor for the shared scene plan. Outputs remain compatible with preview IPC
/// and encoders accepting host RGBA. One instance owns reusable textures for one canvas.
class MetalCompositor {
  public:
    static std::unique_ptr<MetalCompositor> create(std::string& error);
    ~MetalCompositor();
    [[nodiscard]] static bool supports(const DrawPlan& plan);
    [[nodiscard]] std::optional<Picture> render(const DrawPlan& plan, std::uint32_t max_edge,
                                               std::string& error, Picture* full_output = nullptr);

  private:
    MetalCompositor();
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace lcomp
