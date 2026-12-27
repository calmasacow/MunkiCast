// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ldoc/types.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace lcut {

/// A picture in memory: R, G, B, A bytes, colour already multiplied by alpha, rows tightly
/// packed from the top.
///
/// Premultiplied, because everything done with one here -- scaling, mixing, laying one over
/// another -- is only right when it is. Eight bits in the timeline's own gamma, which is what
/// is delivered and what an editor's blend modes are defined over.
struct Image {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> px;
    /// Every pixel is known to be solid, so nothing under it needs reading.
    bool opaque = false;
    /// The same picture on the graphics card, for one made there or already sent. See gpu.hpp.
    /// Only the thread that has the picture's `Gpu` touches it.
    mutable std::shared_ptr<void> card;

    Image() = default;
    Image(int w, int h) : width(w), height(h), px(std::size_t(w) * std::size_t(h) * 4) {}

    [[nodiscard]] std::uint8_t* row(int y) { return px.data() + std::size_t(y) * stride(); }
    [[nodiscard]] const std::uint8_t* row(int y) const {
        return px.data() + std::size_t(y) * stride();
    }
    [[nodiscard]] std::size_t stride() const { return std::size_t(width) * 4; }
    [[nodiscard]] bool empty() const { return width <= 0 || height <= 0; }
};
using ImagePtr = std::shared_ptr<const Image>;

/// Do `work(from, to)` over 0..count in slices, on as many threads as are worth having.
void parallel(int count, const std::function<void(int, int)>& work);

/// Lay `over`, `opacity` of it, on `under`. The same size.
void lay_over(Image& under, const Image& over, double opacity = 1.0,
              ldoc::BlendMode mode = ldoc::BlendMode::Normal);

/// Where a picture goes on a canvas: a point `p` of the picture lands at `m * p + t`.
struct Placement {
    double xx = 1.0, xy = 0.0, yx = 0.0, yy = 1.0;
    double tx = 0.0, ty = 0.0;
    /// The part of the picture that shows, in its own pixels, and how far in from those edges
    /// it takes to reach full strength.
    double left = 0.0, top = 0.0, right = 0.0, bottom = 0.0;
    double soft = 0.0;
    double opacity = 1.0;
    ldoc::BlendMode mode = ldoc::BlendMode::Normal;
};
void place(Image& canvas, const Image& picture, const Placement& where);

} // namespace lcut
