// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <chrono>
#include <ldoc/document.hpp>
#include <lrhi/composite.hpp>

class WindowsProjectors {
  public:
    explicit WindowsProjectors(munkicast::rhi::VkCtx* device);
    ~WindowsProjectors();
    std::string control(const std::string& json, const ldoc::Project& project);
    std::optional<std::chrono::nanoseconds> pump(const ldoc::Project& project);
    bool wants(const ldoc::Id& canvas) const;
    std::vector<munkicast::rhi::PresentationTarget> acquire(const ldoc::Id& canvas);
    void present(const ldoc::Id& canvas);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
