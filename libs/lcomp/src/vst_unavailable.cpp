// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcomp/vst.hpp"

namespace lcomp {
VstInfo vst_probe(const ldoc::Effect&) {
    VstInfo info;
    info.error = "VST workers are unavailable in the Windows MVP";
    return info;
}

std::expected<std::string, std::string> vst_snapshot(const ldoc::Effect&) {
    return std::unexpected("VST workers are unavailable in the Windows MVP");
}
} // namespace lcomp
