// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "lcomp/preview.hpp"

namespace lencode {
class NativeRecorder {
  public:
    NativeRecorder();
    ~NativeRecorder();
    lcomp::RecordState control(const lcomp::RecordRequest&, const ldoc::Project&);
    bool wants(const ldoc::Id&) const;
    std::optional<lcomp::RecordState> frame(const ldoc::Id&, const lcomp::Picture&,
                                            std::chrono::steady_clock::time_point);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace lencode
