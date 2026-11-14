// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "lcapture/video.hpp"

#include <expected>

namespace munkicast::capture {
class DesktopCapture {
  public:
    static std::expected<std::unique_ptr<DesktopCapture>, std::string>
    open(const std::string& output, bool cursor = false);
    ~DesktopCapture();
    std::shared_ptr<const VideoFrame> frame(std::string& error);

  private:
    struct Impl;
    explicit DesktopCapture(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
} // namespace munkicast::capture
