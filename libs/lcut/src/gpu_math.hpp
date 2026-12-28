// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What every card is told, worked out once: Vulkan, Direct3D and Metal run the same sums, and
// these are laid out as their shaders read them.

#include "lcut/image.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <ldoc/subdocument.hpp>
#include <optional>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

namespace lcut {

struct PlacePush {
    std::array<int, 4> rect;
    std::array<float, 4> back;
    std::array<float, 4> edges;
    std::array<float, 4> more;
    std::array<float, 2> size;
    int mode;
};

/// Nothing when the picture does not reach the canvas.
inline std::optional<PlacePush> place_push(int canvas_w, int canvas_h, int w, int h,
                                           const Placement& where) {
    const double det = where.xx * where.yy - where.xy * where.yx;
    const double x0 = std::max(0.0, where.left);
    const double y0 = std::max(0.0, where.top);
    const double x1 = std::min(double(w), where.right);
    const double y1 = std::min(double(h), where.bottom);
    if (std::abs(det) < 1e-12 || x1 <= x0 || y1 <= y0 || where.opacity <= 0.0)
        return std::nullopt;
    double left = 1e18;
    double right = -1e18;
    double top = 1e18;
    double bottom = -1e18;
    for (const auto& [px, py] : {std::pair{x0, y0}, {x1, y0}, {x0, y1}, {x1, y1}}) {
        const double cx = where.xx * px + where.xy * py + where.tx;
        const double cy = where.yx * px + where.yy * py + where.ty;
        left = std::min(left, cx);
        right = std::max(right, cx);
        top = std::min(top, cy);
        bottom = std::max(bottom, cy);
    }
    const auto within = [](double v, int most) { return int(std::clamp(v, 0.0, double(most))); };
    const PlacePush push{
        {within(std::floor(left), canvas_w), within(std::floor(top), canvas_h),
         within(std::ceil(right), canvas_w), within(std::ceil(bottom), canvas_h)},
        {float(where.yy / det), float(-where.xy / det), float(-where.yx / det),
         float(where.xx / det)},
        {float(x0), float(y0), float(x1), float(y1)},
        {float(where.tx), float(where.ty),
         float(std::lround(std::clamp(where.opacity, 0.0, 1.0) * 256.0)), float(where.soft)},
        {float(std::hypot(where.xx, where.yx)), float(std::hypot(where.xy, where.yy))},
        int(where.mode)};
    if (push.rect[2] <= push.rect[0] || push.rect[3] <= push.rect[1])
        return std::nullopt;
    return push;
}

struct YuvPush {
    std::array<int, 4> size;
    std::array<int, 4> how;
    std::array<float, 4> scale;
    std::array<float, 4> matrix;
};

/// How a decoded layout is read, or nothing for one that is the scaler's to do.
struct YuvLayout {
    const AVPixFmtDescriptor* desc = nullptr;
    int bytes = 1;     // to a sample
    bool pair = false; // U and V in one plane
};

inline std::optional<YuvLayout> yuv_layout(AVPixelFormat format) {
    const auto* desc = av_pix_fmt_desc_get(format);
    if (!desc || desc->nb_components != 3 ||
        (desc->flags &
         (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_BE |
          AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_FLOAT | AV_PIX_FMT_FLAG_BAYER)) ||
        !(desc->flags & AV_PIX_FMT_FLAG_PLANAR) || desc->comp[0].plane != 0)
        return std::nullopt;
    const int bytes = desc->comp[0].depth > 8 ? 2 : 1;
    const bool pair = desc->comp[1].plane == desc->comp[2].plane;
    if (desc->comp[0].step != bytes || desc->comp[1].step != (pair ? 2 : 1) * bytes)
        return std::nullopt;
    return YuvLayout{desc, bytes, pair};
}

/// `format` is the layout in memory, not the card's name for it.
inline YuvPush yuv_push(const AVFrame& f, AVPixelFormat format, const YuvLayout& layout, int w,
                        int h, int turns) {
    const auto& [desc, bytes, pair] = layout;
    const int depth = desc->comp[0].depth;
    const bool jpeg = format == AV_PIX_FMT_YUVJ420P || format == AV_PIX_FMT_YUVJ422P ||
                      format == AV_PIX_FMT_YUVJ444P;
    const bool full = f.color_range == AVCOL_RANGE_JPEG || jpeg;
    // What a texture's 1 is as a sample, and what a sample is in eighths of a bit.
    const double one = (bytes == 1 ? 255.0 : 65535.0) / double(1 << desc->comp[0].shift);
    const double unit = double(1 << (depth - 8));
    const double most = double((1 << depth) - 1);
    // A file that does not say which matrix it was made with is taken to be what its size says.
    const bool wide = f.colorspace == AVCOL_SPC_BT2020_NCL || f.colorspace == AVCOL_SPC_BT2020_CL;
    const bool hd = f.colorspace == AVCOL_SPC_BT709 ||
                    (f.colorspace == AVCOL_SPC_UNSPECIFIED && f.height >= 720);
    const double kr = wide ? 0.2627 : hd ? 0.2126 : 0.299;
    const double kb = wide ? 0.0593 : hd ? 0.0722 : 0.114;
    const double kg = 1.0 - kr - kb;
    return {{w, h, f.width, f.height},
            {turns, pair ? desc->comp[1].offset / bytes : 0,
             pair ? desc->comp[2].offset / bytes : 0,
             desc->log2_chroma_w | desc->log2_chroma_h << 4},
            full ? std::array{float(one / most), 0.0F, float(one / most),
                              float(-double(1 << (depth - 1)) / most)}
                 : std::array{float(one / (219.0 * unit)), float(-16.0 / 219.0),
                              float(one / (224.0 * unit)), float(-128.0 / 224.0)},
            {float(2.0 * (1.0 - kr)), float(-2.0 * kb * (1.0 - kb) / kg),
             float(-2.0 * kr * (1.0 - kr) / kg), float(2.0 * (1.0 - kb))}};
}

/// The transitions that are only pictures placed on a canvas. Nothing for the rest, which are a
/// shader of their own. `t` is 0..1.
template <typename Card>
std::optional<Image> placed_transition(Card& card, ldoc::TransitionKind kind, const Image& from,
                                       const Image& to, double t) {
    using K = ldoc::TransitionKind;
    const int w = from.width;
    const int h = from.height;
    Placement where;
    where.right = w;
    where.bottom = h;
    if (kind == K::Cut)
        return t < 0.5 ? from : to;
    if (kind == K::Push || kind == K::Slide) {
        Image out = card.canvas(w, h);
        where.tx = kind == K::Push ? std::round(-t * w) : 0.0;
        card.place(out, from, where);
        where.tx = std::round((1.0 - t) * w);
        card.place(out, to, where);
        return out;
    }
    if (kind == K::Zoom) {
        Image out = card.canvas(w, h);
        card.place(out, to, where);
        where.xx = where.yy = 1.0 + t * 1.5;
        where.tx = w / 2.0 * (1.0 - where.xx);
        where.ty = h / 2.0 * (1.0 - where.yy);
        where.opacity = 1.0 - t;
        card.place(out, from, where);
        return out;
    }
    return std::nullopt;
}

} // namespace lcut
