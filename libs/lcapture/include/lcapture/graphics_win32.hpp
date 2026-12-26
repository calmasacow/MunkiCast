// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "lcapture/d3d11.hpp"

namespace munkicast::capture {
// Native capture on the compositor device; only immutable GPU leases leave this object.
class GraphicsCapture {
  public:
    static std::expected<std::unique_ptr<GraphicsCapture>, std::string>
    open(ID3D11Device*, const std::string& identity, bool window, bool cursor);
    ~GraphicsCapture();
    std::shared_ptr<const D3d11Frame> frame(std::string& error);

  private:
    struct Impl;
    explicit GraphicsCapture(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};
} // namespace munkicast::capture
