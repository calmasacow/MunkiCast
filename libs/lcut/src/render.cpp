// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lcut/render.hpp"

#include "lcut/gpu.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <lcomp/composite.hpp>
#include <lcomp/filters.hpp>
#include <numbers>
#include <span>

namespace lcut {
namespace {

using ldoc::Clip;
using ldoc::Frame;
using ldoc::Timeline;

/// Compound clips inside compound clips, and no further than anybody means to go.
constexpr int kDeepest = 8;

struct Job {
    const Timeline& timeline;
    Frame at;
    const Sources& sources;
    const RenderOptions& options;
    int depth;
};

ImagePtr render_at(const Job& job, int w, int h);

void lay(Gpu* gpu, Image& under, const Image& over, double opacity, ldoc::BlendMode mode) {
    if (!gpu)
        return lay_over(under, over, opacity, mode);
    Placement whole;
    whole.right = over.width;
    whole.bottom = over.height;
    whole.opacity = opacity;
    whole.mode = mode;
    gpu->place(under, over, whole);
}

bool has_pictures_effects(const Clip& clip) {
    return std::ranges::any_of(clip.effects, [](const ldoc::Effect& e) {
        const auto* info = lcomp::filter_info(e.type);
        return e.enabled && info && !info->audio;
    });
}

lcomp::Picture to_picture(const Image& image) {
    lcomp::Picture out;
    out.width = image.width;
    out.height = image.height;
    out.stride = std::uint32_t(image.stride());
    out.status = lcomp::PictureStatus::Complete;
    out.pixels = image.px;
    if (!image.opaque)
        // The filters work on colour that has not been multiplied.
        parallel(image.height, [&](int y0, int y1) {
            for (std::size_t i = std::size_t(y0) * out.stride; i < std::size_t(y1) * out.stride;
                 i += 4) {
                const int a = out.pixels[i + 3];
                if (a != 0 && a != 255)
                    for (std::size_t k = 0; k < 3; ++k)
                        out.pixels[i + k] =
                            std::uint8_t(std::min(255, (out.pixels[i + k] * 255 + a / 2) / a));
            }
        });
    return out;
}

Image from_picture(lcomp::Picture picture) {
    Image out;
    out.width = picture.width;
    out.height = picture.height;
    out.px = std::move(picture.pixels);
    std::atomic<bool> solid = true;
    parallel(out.height, [&](int y0, int y1) {
        bool all = true;
        for (std::size_t i = std::size_t(y0) * out.stride(); i < std::size_t(y1) * out.stride();
             i += 4) {
            const int a = out.px[i + 3];
            if (a == 255)
                continue;
            all = false;
            for (std::size_t k = 0; k < 3; ++k)
                out.px[i + k] = std::uint8_t((out.px[i + k] * a + 127) / 255);
        }
        if (!all)
            solid = false;
    });
    out.opaque = solid;
    return out;
}

/// The same, on the card. Video delay is the one it leaves to the CPU: it is a store of frames.
Image with_effects(Gpu& gpu, const Image& image, const Clip& clip, Frame into, double fps);

Image with_effects(const Image& image, const Clip& clip, Frame into, double fps) {
    lcomp::Picture picture = to_picture(image);
    const auto time = std::uint64_t(std::max<double>(0.0, double(into)) / fps * 1e9);
    for (const ldoc::Effect& e : clip.effects) {
        const auto* info = lcomp::filter_info(e.type);
        if (!e.enabled || !info || info->audio)
            continue;
        const auto size = lcomp::filter_size(std::span{&e, 1}, picture.width, picture.height);
        // One that cannot be worked out -- a mask whose file is gone -- is one that is not there.
        if (!size || size->x < 1.0 || size->y < 1.0)
            continue;
        picture = lcomp::filter_picture(
            picture, lcomp::resolve_filter(e, picture.width, picture.height, time), parallel);
    }
    return from_picture(std::move(picture));
}

Image with_effects(Gpu& gpu, const Image& image, const Clip& clip, Frame into, double fps) {
    Image picture = image;
    const auto time = std::uint64_t(std::max<double>(0.0, double(into)) / fps * 1e9);
    for (const ldoc::Effect& e : clip.effects) {
        const auto* info = lcomp::filter_info(e.type);
        if (!e.enabled || !info || info->audio)
            continue;
        const auto size = lcomp::filter_size(std::span{&e, 1}, picture.width, picture.height);
        if (!size || size->x < 1.0 || size->y < 1.0)
            continue;
        const auto filter = lcomp::resolve_filter(e, picture.width, picture.height, time);
        if (filter.kind == 13) {
            if (filter.values[0] <= 0 || !gpu.finish(picture, true))
                continue;
            picture = from_picture(lcomp::filter_picture(to_picture(picture), filter, parallel));
        } else {
            picture = gpu.filtered(picture, filter);
        }
    }
    return picture;
}

/// Draw one clip where its settings put it.
void draw(Image& canvas, const Job& job, const Clip& clip, bool alone) {
    const Timeline& t = job.timeline;
    const double fps = t.fps.hz();
    const double scale = double(canvas.width) / double(t.width);
    const double zoom_x = clip.param("zoom_x", job.at);
    const double zoom_y = clip.param("zoom_y", job.at);
    double opacity = clip.param("opacity", job.at) / 100.0;
    const Frame into = job.at - clip.start;
    // A fade reaches nothing just before the clip starts and just after it ends.
    if (clip.fade_in > 0 && into < clip.fade_in)
        opacity *= std::clamp((double(into) + 0.5) / double(clip.fade_in), 0.0, 1.0);
    if (clip.fade_out > 0 && clip.end() - job.at <= clip.fade_out)
        opacity *=
            std::clamp((double(clip.end() - job.at) - 0.5) / double(clip.fade_out), 0.0, 1.0);
    if (opacity <= 0.0 || zoom_x <= 0.0 || zoom_y <= 0.0)
        return;
    const bool effects = has_pictures_effects(clip);
    Gpu* const gpu = job.options.gpu;
    const auto worked_on = [&](const Image& image) {
        return gpu ? with_effects(*gpu, image, clip, into, fps)
                   : with_effects(image, clip, into, fps);
    };

    if (clip.generator == "adjustment") {
        // Everything under it, worked on, and laid back over itself.
        if (!effects)
            return;
        lay(gpu, canvas, worked_on(canvas), opacity, clip.blend);
        return;
    }

    // How big to ask for: as big as it will be seen, and with an effect on it as big as it will
    // be delivered.
    const double worked = effects && job.options.exact_effects ? 1.0 : scale;
    const double wanted = std::max({1.0, zoom_x, zoom_y}) * worked;
    const auto box = [&](double k, int limit) {
        return std::clamp(int(std::lround(double(limit) * k)), 1, 8192);
    };
    ImagePtr picture;
    if (clip.is_media()) {
        if (job.sources.media)
            picture = job.sources.media(clip.source, std::max(0.0, clip.media_at(job.at)) / fps,
                                        box(wanted, t.width), box(wanted, t.height));
    } else if (clip.generator == "timeline") {
        if (job.sources.nested && job.depth < kDeepest)
            if (const auto inner = job.sources.nested(clip.source)) {
                const double k =
                    std::min(double(t.width) / inner->width, double(t.height) / inner->height) *
                    wanted;
                RenderOptions options = job.options;
                options.over_black = false;
                picture = render_at(
                    {*inner,
                     Frame(std::floor(clip.media_at(job.at) / fps * inner->fps.hz() + 1e-6)),
                     job.sources, options, job.depth + 1},
                    box(k, inner->width), box(k, inner->height));
            }
    } else if (job.sources.drawn) {
        picture = job.sources.drawn(clip, into, box(wanted, t.width), box(wanted, t.height));
    }
    if (!picture || picture->empty())
        return;
    if (effects)
        picture = std::make_shared<Image>(worked_on(*picture));

    // The picture fills the frame as far as its shape lets it, then is zoomed, turned and moved
    // about the frame's middle and its anchor.
    const double pw = picture->width;
    const double ph = picture->height;
    double fit = std::min(double(canvas.width) / pw, double(canvas.height) / ph);
    // A pixel's worth of rounding is not a scale: without this a picture that was asked for at
    // exactly the right size would be resampled to it.
    if (std::abs(pw * fit - pw) < 1.0 && std::abs(ph * fit - ph) < 1.0)
        fit = 1.0;
    const double angle = -clip.param("rotation", job.at) * std::numbers::pi / 180.0;
    const double c = std::cos(angle);
    const double s = std::sin(angle);
    const bool still = clip.bypassed("transform");
    const bool flip_x = clip.flip_x && !still;
    const bool flip_y = clip.flip_y && !still;
    const double kx = fit * zoom_x * (flip_x ? -1.0 : 1.0);
    const double ky = fit * zoom_y * (flip_y ? -1.0 : 1.0);
    // Up is up: a positive Y moves the picture up, as it does on every inspector.
    const double ax = clip.param("anchor_x", job.at) * scale;
    const double ay = -clip.param("anchor_y", job.at) * scale;
    const double cx = double(canvas.width) / 2.0 + clip.param("pos_x", job.at) * scale + ax;
    const double cy = double(canvas.height) / 2.0 - clip.param("pos_y", job.at) * scale + ay;

    Placement where;
    where.xx = c * kx;
    where.xy = -s * ky;
    where.yx = s * kx;
    where.yy = c * ky;
    if (std::abs(where.xy) < 1e-9 && std::abs(where.yx) < 1e-9)
        where.xy = where.yx = 0.0;
    // The anchor, measured on the picture before it is zoomed.
    const double ox = pw / 2.0 + ax / (fit * (flip_x ? -1.0 : 1.0));
    const double oy = ph / 2.0 + ay / (fit * (flip_y ? -1.0 : 1.0));
    where.tx = cx - (where.xx * ox + where.xy * oy);
    where.ty = cy - (where.yx * ox + where.yy * oy);
    if (where.xx == 1.0 && where.yy == 1.0 && where.xy == 0.0 && where.yx == 0.0) {
        // Bars either side are the same width to a pixel, and the picture stays unresampled.
        where.tx = std::round(where.tx);
        where.ty = std::round(where.ty);
    }
    const double crop = scale / fit;
    where.left = clip.param("crop_left", job.at) * crop;
    where.right = pw - clip.param("crop_right", job.at) * crop;
    where.top = clip.param("crop_top", job.at) * crop;
    where.bottom = ph - clip.param("crop_bottom", job.at) * crop;
    where.soft = clip.param("crop_soft", job.at) * crop;
    where.opacity = opacity;
    where.mode = alone || clip.bypassed("composite") ? ldoc::BlendMode::Normal : clip.blend;
    gpu ? gpu->place(canvas, *picture, where) : place(canvas, *picture, where);
}

ImagePtr render_at(const Job& job, int w, int h) {
    Gpu* const gpu = job.options.gpu;
    const auto blank = [&] { return gpu ? gpu->canvas(w, h) : Image(w, h); };
    auto canvas =
        std::make_shared<Image>(gpu ? gpu->canvas(w, h, job.options.over_black) : Image(w, h));
    if (job.options.over_black && !gpu) {
        parallel(h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                std::uint8_t* row = canvas->row(y);
                for (int x = 0; x < w; ++x)
                    row[std::size_t(x) * 4 + 3] = 255;
            }
        });
        canvas->opaque = true;
    }
    for (const ldoc::Track& track : job.timeline.tracks) {
        if (track.kind != ldoc::TrackKind::Video || !track.enabled)
            continue;
        const Clip* moving = nullptr;
        for (const Clip& c : track.clips)
            if (c.transition.real() && job.at >= c.start - c.transition.lead() &&
                job.at < c.start + c.transition.trail())
                moving = &c;
        if (!moving) {
            if (const Clip* clip = track.clip_at(job.at); clip && clip->enabled)
                draw(*canvas, job, *clip, false);
            continue;
        }
        // Both shots whole, on nothing, and then one picture made of the two. A shot with no
        // media left past its cut holds its last frame, which the reader sees to.
        const Clip* before = nullptr;
        for (const Clip& c : track.clips)
            if (c.end() == moving->start)
                before = &c;
        Image from = blank();
        Image to = blank();
        if (before && before->enabled)
            draw(from, job, *before, true);
        if (moving->enabled)
            draw(to, job, *moving, true);
        const double done = (double(job.at - (moving->start - moving->transition.lead())) + 0.5) /
                            double(moving->transition.duration);
        const auto kind = moving->transition.kind;
        lay(gpu, *canvas,
            gpu ? gpu->transition(kind, from, to, done) : transition(kind, &from, &to, done, w, h),
            1.0, moving->blend);
    }
    return canvas;
}

} // namespace

Image transition(ldoc::TransitionKind kind, const Image* from, const Image* to, double t, int w,
                 int h) {
    using K = ldoc::TransitionKind;
    t = std::clamp(t, 0.0, 1.0);
    Image out(w, h);
    // Avoid allocating and zeroing an empty canvas when both sides of the transition exist.
    Image nothing;
    if (!from || !to)
        nothing = Image(w, h);
    const Image& a = from ? *from : nothing;
    const Image& b = to ? *to : nothing;
    bool out_opaque = false;

    // How much of the incoming picture shows at a point, for those that are a shape.
    const auto shaped = [&](const auto& share) {
        parallel(h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                std::uint8_t* d = out.row(y);
                const std::uint8_t* p = a.row(y);
                const std::uint8_t* q = b.row(y);
                for (int x = 0; x < w; ++x)
                    for (int k = 0, m = int(std::clamp(share(x + 0.5, y + 0.5), 0.0, 1.0) * 256.0);
                         k < 4; ++k, ++d, ++p, ++q)
                        *d = std::uint8_t((*p * (256 - m) + *q * m + 128) >> 8);
            }
        });
    };
    const auto shifted = [&](const Image& picture, double dx) {
        Placement where;
        where.tx = std::round(dx);
        where.right = w;
        where.bottom = h;
        place(out, picture, where);
    };

    switch (kind) {
    case K::Cut:
        out = t < 0.5 ? a : b;
        out_opaque = out.opaque;
        break;
    case K::CrossDissolve: {
        // Constant blend weight across the frame lets the inner loop vectorize over flat bytes.
        const int m = int(t * 256.0);
        const int inv = 256 - m;
        const std::size_t bytes = std::size_t(w) * 4;
        parallel(h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                std::uint8_t* d = out.row(y);
                const std::uint8_t* p = a.row(y);
                const std::uint8_t* q = b.row(y);
                for (std::size_t i = 0; i < bytes; ++i)
                    d[i] = std::uint8_t((p[i] * inv + q[i] * m + 128) >> 8);
            }
        });
        out_opaque = a.opaque && b.opaque;
        break;
    }
    case K::DipToBlack:
    case K::DipToWhite: {
        const int dip = kind == K::DipToWhite ? 255 : 0;
        const Image& shot = t < 0.5 ? a : b;
        const int m = int(std::abs(t - 0.5) * 2.0 * 256.0);
        parallel(h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                std::uint8_t* d = out.row(y);
                const std::uint8_t* s = shot.row(y);
                for (int x = 0; x < w; ++x, d += 4, s += 4) {
                    for (int k = 0; k < 3; ++k)
                        d[k] = std::uint8_t((s[k] * m + dip * (256 - m) + 128) >> 8);
                    d[3] = std::uint8_t((s[3] * m + 255 * (256 - m) + 128) >> 8);
                }
            }
        });
        out_opaque = shot.opaque;
        break;
    }
    case K::Push:
        shifted(a, -t * w);
        shifted(b, (1.0 - t) * w);
        break;
    case K::Slide:
        shifted(a, 0.0);
        shifted(b, (1.0 - t) * w);
        break;
    case K::WipeRight:
        shaped([&](double x, double) { return t * (w + 1.0) - x + 0.5; });
        break;
    case K::WipeLeft:
        shaped([&](double x, double) { return x - (1.0 - t) * (w + 1.0) + 0.5; });
        break;
    case K::WipeDown:
        shaped([&](double, double y) { return t * (h + 1.0) - y + 0.5; });
        break;
    case K::WipeUp:
        shaped([&](double, double y) { return y - (1.0 - t) * (h + 1.0) + 0.5; });
        break;
    case K::Iris: {
        const double reach = std::hypot(w, h) / 2.0 * t;
        shaped(
            [&](double x, double y) { return reach - std::hypot(x - w / 2.0, y - h / 2.0) + 0.5; });
        break;
    }
    case K::ClockWipe:
        shaped([&](double x, double y) {
            const double dx = x - w / 2.0;
            const double dy = y - h / 2.0;
            double turn = std::atan2(dx, -dy) / (2.0 * std::numbers::pi);
            if (turn < 0.0)
                turn += 1.0;
            // The hand's edge is a pixel soft wherever along it you are.
            return (t - turn) * 2.0 * std::numbers::pi * std::hypot(dx, dy) + 0.5;
        });
        break;
    case K::Zoom: {
        out = b;
        Placement where;
        where.xx = where.yy = 1.0 + t * 1.5;
        where.tx = w / 2.0 * (1.0 - where.xx);
        where.ty = h / 2.0 * (1.0 - where.yy);
        where.right = w;
        where.bottom = h;
        where.opacity = 1.0 - t;
        place(out, a, where);
        break;
    }
    }
    out.opaque = out_opaque;
    return out;
}

ImagePtr render(const Timeline& timeline, Frame at, int w, int h, const Sources& sources,
                const RenderOptions& options) {
    if (w <= 0 || h <= 0)
        return nullptr;
    ImagePtr made = render_at({timeline, at, sources, options, 0}, w, h);
    // Made here a moment ago, and nobody else's yet.
    if (options.gpu && !options.gpu->finish(const_cast<Image&>(*made), options.to_memory))
        return nullptr;
    return made;
}

} // namespace lcut
