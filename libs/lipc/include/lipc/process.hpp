// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#ifdef _WIN32
#include "lipc/resource.hpp"

#include <cstdint>

namespace lipc {
struct ChildProcess {
    Resource process;
    Resource job;
    std::uint32_t id = 0;
    bool wait(unsigned milliseconds) const;
    void terminate();
};
} // namespace lipc
#endif
