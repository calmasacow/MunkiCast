// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ldoc/node.hpp"

#include <ldoc/document.hpp>
#include <array>
#include <string_view>

/// What can change about a graphic source while it is on air.
///
/// Any other setting changing means a different source, and the worker is rebuilt for it: a new
/// process, a new browser, a blank picture while they start. Doing that because an operator
/// corrected a name would take the graphic off air to do it. These keys are carried to the page
/// that is already playing instead.
namespace lcomp {

inline constexpr std::array<std::string_view, 5> kLiveGraphicKeys = {
    /// The values the show has given the graphic's fields, as a JSON object.
    "fields",
    /// "play", "stop" or "clear": the last thing the operator asked for.
    "live.command",
    /// Goes up with every command, so that Play twice is two commands.
    "live.serial",
    /// Changes when the graphic is saved. The new version is picked up once it is off air.
    "live.revision",
    /// Play when the scene shows it and clear when it goes, with nobody pressing anything.
    "autoPlay",
};

/// Takes the live settings out of `settings` and returns them. For any other type of source
/// there are none.
inline ldoc::ParamMap take_live_settings(std::string_view type, ldoc::ParamMap& settings) {
    ldoc::ParamMap live;
    if (type != "source.graphic")
        return live;
    for (const std::string_view key : kLiveGraphicKeys)
        if (const auto it = settings.find(key); it != settings.end()) {
            live.insert(*it);
            settings.erase(it);
        }
    return live;
}

/// Whether two sources differ in anything a running worker cannot simply be told.
inline bool same_worker(const ldoc::Source& a, const ldoc::Source& b) {
    if (a.type != b.type)
        return false;
    auto left = a.settings, right = b.settings;
    take_live_settings(a.type, left);
    take_live_settings(b.type, right);
    return left == right;
}

} // namespace lcomp
