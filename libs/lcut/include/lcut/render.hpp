// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lcut/image.hpp"
#include "ldoc/subdocument.hpp"

#include <functional>
#include <memory>
#include <string>

namespace lcut {

/// Where the pictures come from. Anything not given is a clip that shows nothing.
struct Sources {
    /// The frame of a file at a time, no larger than it need be to fill a box this size: scaled
    /// to fit inside `w` by `h`, keeping its shape.
    std::function<ImagePtr(const std::string& path, double seconds, int w, int h)> media;
    /// What a title or a generator draws, `into` frames after it starts, `w` by `h`.
    std::function<ImagePtr(const ldoc::Clip& clip, ldoc::Frame into, int w, int h)> drawn;
    /// The timeline inside a compound clip.
    std::function<std::shared_ptr<const ldoc::Timeline>(const std::string& path)> nested;
};

struct RenderOptions {
    /// Work effects out on a picture the size the timeline is delivered at, so that a blur of
    /// ten pixels looks as wide here as it will there. Off while playing, when a smaller
    /// picture on time is worth more than a right one late.
    bool exact_effects = true;
    /// Black where nothing is drawn, rather than see-through.
    bool over_black = true;
    /// Have the graphics card do it. The picture that comes back is on the card.
    class Gpu* gpu = nullptr;
    /// With `gpu`: bring the picture back to memory as well.
    bool to_memory = false;
};

/// The timeline's picture at a frame, at whatever size is asked for.
[[nodiscard]] ImagePtr render(const ldoc::Timeline& timeline, ldoc::Frame at, int w, int h,
                              const Sources& sources, const RenderOptions& options = {});

/// Two whole frames on their way from one to the other, `t` of the way through, 0 to 1.
/// Either may be missing, which is nothing at all.
[[nodiscard]] Image transition(ldoc::TransitionKind kind, const Image* from, const Image* to,
                               double t, int w, int h);

} // namespace lcut
