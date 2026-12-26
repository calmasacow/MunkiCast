// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lcut/image.hpp>
#include <lcut/render.hpp>
#include <ldoc/subdocument.hpp>

#include <map>
#include <memory>
#include <string>

namespace munkicast::ui {

/// Draws what the Edit page makes for itself: titles, colours, bars, and the project's graphics.
///
/// For one thread, whichever that is; it holds the pictures it last drew, because a title is
/// the same picture for five seconds.
class EditPainter {
public:
    [[nodiscard]] lcut::ImagePtr draw(const ldoc::Clip& clip, ldoc::Frame into, double fps, int w,
                                      int h);

private:
    [[nodiscard]] std::shared_ptr<const ldoc::Graphic> graphic(const std::string& path);

    std::map<std::string, lcut::ImagePtr> drawn_;
    std::map<std::string, std::pair<long long, std::shared_ptr<const ldoc::Graphic>>> graphics_;
};

/// Every compound clip in a timeline, and in those, found while on the thread that may look.
using NestedTimelines = std::map<std::string, std::shared_ptr<const ldoc::Timeline>, std::less<>>;

} // namespace munkicast::ui
