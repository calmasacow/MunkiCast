// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdlib>
#include <string>

namespace lc {
inline std::string environment(const char* name) {
#ifdef _WIN32
    std::size_t size = 0;
    if (::getenv_s(&size, nullptr, 0, name) != 0 || size == 0)
        return {};
    std::string value(size, '\0');
    if (::getenv_s(&size, value.data(), value.size(), name) != 0 || size == 0)
        return {};
    value.resize(size - 1);
    return value;
#else
    const char* value = std::getenv(name);
    return value ? value : "";
#endif
}
} // namespace lc
