// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lcut/image.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

namespace lcut {
namespace {

/// Threads kept for the length of the program. A picture is a few milliseconds of work and
/// starting threads for each would be a good part of that.
class Crew {
public:
    Crew() {
        // Not all of them: a show may be on air from the same machine.
        const unsigned n = std::clamp(std::thread::hardware_concurrency() / 2, 1U, 8U);
        for (unsigned i = 1; i < n; ++i)
            threads_.emplace_back([this](std::stop_token stop) { serve(stop); });
    }
    ~Crew() {
        for (auto& t : threads_)
            t.request_stop();
        wake_.notify_all();
    }

    void run(int count, const std::function<void(int, int)>& work) {
        const int slices = std::min<int>(count, int(threads_.size() + 1) * 2);
        // One picture at a time. Whoever is second does its own, which is never wrong and only
        // as slow as having no crew.
        const std::unique_lock turn(turn_, std::try_to_lock);
        if (slices <= 1 || !turn.owns_lock()) {
            work(0, count);
            return;
        }
        {
            const std::scoped_lock lock(mutex_);
            work_ = &work;
            count_ = count;
            slices_ = slices;
            next_ = 0;
            left_ = slices;
        }
        wake_.notify_all();
        take();
        std::unique_lock lock(mutex_);
        done_.wait(lock, [this] { return left_ == 0; });
        work_ = nullptr;
    }

private:
    void serve(const std::stop_token& stop) {
        while (!stop.stop_requested()) {
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, stop, [this] { return work_ && next_ < slices_; });
            }
            if (!stop.stop_requested())
                take();
        }
    }
    void take() {
        for (;;) {
            const std::function<void(int, int)>* work = nullptr;
            int from = 0;
            int to = 0;
            {
                const std::scoped_lock lock(mutex_);
                if (!work_ || next_ >= slices_)
                    return;
                const int slice = next_++;
                work = work_;
                from = int(std::int64_t(count_) * slice / slices_);
                to = int(std::int64_t(count_) * (slice + 1) / slices_);
            }
            (*work)(from, to);
            const std::scoped_lock lock(mutex_);
            if (--left_ == 0)
                done_.notify_all();
        }
    }

    std::mutex turn_;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::condition_variable done_;
    const std::function<void(int, int)>* work_ = nullptr;
    int count_ = 0;
    int slices_ = 0;
    int next_ = 0;
    int left_ = 0;
    std::vector<std::jthread> threads_;
};

float lum(const std::array<float, 3>& c) { return 0.3F * c[0] + 0.59F * c[1] + 0.11F * c[2]; }
float sat(const std::array<float, 3>& c) {
    return std::max({c[0], c[1], c[2]}) - std::min({c[0], c[1], c[2]});
}

/// The colour `c` moved to a given lightness, and pulled back into range without changing hue.
std::array<float, 3> with_lum(std::array<float, 3> c, float l) {
    const float d = l - lum(c);
    for (float& v : c)
        v += d;
    const float low = std::min({c[0], c[1], c[2]});
    const float high = std::max({c[0], c[1], c[2]});
    for (float& v : c) {
        if (low < 0.0F && l != low)
            v = l + (v - l) * l / (l - low);
        if (high > 1.0F && high != l)
            v = l + (v - l) * (1.0F - l) / (high - l);
    }
    return c;
}
std::array<float, 3> with_sat(std::array<float, 3> c, float s) {
    const float low = std::min({c[0], c[1], c[2]});
    const float range = sat(c);
    for (float& v : c)
        v = range > 0.0F ? (v - low) / range * s : 0.0F;
    return c;
}

/// What a mode makes of a channel, `b` below and `s` on top, both straight.
float mixed(float b, float s, ldoc::BlendMode mode) {
    using M = ldoc::BlendMode;
    const auto burn = [](float x, float y) {
        return x >= 1.0F ? 1.0F : y <= 0.0F ? 0.0F : 1.0F - std::min(1.0F, (1.0F - x) / y);
    };
    const auto dodge = [](float x, float y) {
        return x <= 0.0F ? 0.0F : y >= 1.0F ? 1.0F : std::min(1.0F, x / (1.0F - y));
    };
    switch (mode) {
    case M::Darken:      return std::min(b, s);
    case M::Multiply:    return b * s;
    case M::ColorBurn:   return burn(b, s);
    case M::LinearBurn:  return std::max(0.0F, b + s - 1.0F);
    case M::Lighten:     return std::max(b, s);
    case M::Screen:      return b + s - b * s;
    case M::ColorDodge:  return dodge(b, s);
    case M::LinearDodge: return std::min(1.0F, b + s);
    case M::Overlay:     return b < 0.5F ? 2.0F * b * s : 1.0F - 2.0F * (1.0F - b) * (1.0F - s);
    case M::HardLight:   return s < 0.5F ? 2.0F * b * s : 1.0F - 2.0F * (1.0F - b) * (1.0F - s);
    case M::SoftLight:
        return s < 0.5F ? b - (1.0F - 2.0F * s) * b * (1.0F - b)
                        : b + (2.0F * s - 1.0F) *
                                  ((b < 0.25F ? ((16.0F * b - 12.0F) * b + 4.0F) * b
                                              : std::sqrt(b)) -
                                   b);
    case M::VividLight:
        return s < 0.5F ? burn(b, 2.0F * s) : dodge(b, 2.0F * (s - 0.5F));
    case M::LinearLight: return std::clamp(b + 2.0F * s - 1.0F, 0.0F, 1.0F);
    case M::PinLight:
        return s < 0.5F ? std::min(b, 2.0F * s) : std::max(b, 2.0F * (s - 0.5F));
    case M::HardMix:     return b + s >= 1.0F ? 1.0F : 0.0F;
    case M::Difference:  return std::abs(b - s);
    case M::Exclusion:   return b + s - 2.0F * b * s;
    case M::Subtract:    return std::max(0.0F, b - s);
    case M::Divide:      return s <= 0.0F ? 1.0F : std::min(1.0F, b / s);
    default:             return s;
    }
}

bool whole_colour(ldoc::BlendMode mode) {
    using M = ldoc::BlendMode;
    return mode == M::Hue || mode == M::Saturation || mode == M::Color || mode == M::Luminosity;
}

/// One premultiplied pixel over another. `a` is 0..256 of the one on top.
inline void over(std::uint8_t* d, const std::uint8_t* s, int a) {
    if (a >= 256 && s[3] == 255) {
        std::memcpy(d, s, 4);
        return;
    }
    const std::uint64_t keep = static_cast<std::uint64_t>(255 * 256 - s[3] * a);
    const std::uint64_t sa255 = static_cast<std::uint64_t>(a) * std::uint64_t{255};
    // Exact division by 65280 via 40-bit fixed-point reciprocal (verified bit-identical across
    // the entire 0..16,679,040 numerator range).
    constexpr std::uint64_t kInv65280 = std::uint64_t{16843010};
    for (int k = 0; k < 4; ++k) {
        const std::uint64_t num =
            static_cast<std::uint64_t>(s[k]) * sa255 + static_cast<std::uint64_t>(d[k]) * keep +
            std::uint64_t{32640};
        const std::uint64_t q = (num * kInv65280) >> 40;
        d[k] = static_cast<std::uint8_t>(q > std::uint64_t{255} ? std::uint64_t{255} : q);
    }
}

void blend(std::uint8_t* d, const std::uint8_t* s, float opacity, ldoc::BlendMode mode) {
    using M = ldoc::BlendMode;
    const float sa = float(s[3]) / 255.0F * opacity;
    if (sa <= 0.0F)
        return;
    const float da = float(d[3]) / 255.0F;
    std::array<float, 3> top{};
    std::array<float, 3> under{};
    for (std::size_t k = 0; k < 3; ++k) {
        top[k] = std::min(1.0F, float(s[k]) / float(s[3]));
        under[k] = d[3] ? std::min(1.0F, float(d[k]) / float(d[3])) : 0.0F;
    }
    std::array<float, 3> made{};
    if (whole_colour(mode)) {
        made = mode == M::Hue          ? with_lum(with_sat(top, sat(under)), lum(under))
               : mode == M::Saturation ? with_lum(with_sat(under, sat(top)), lum(under))
               : mode == M::Color      ? with_lum(top, lum(under))
                                       : with_lum(under, lum(top));
    } else {
        for (std::size_t k = 0; k < 3; ++k)
            made[k] = mixed(under[k], top[k], mode);
    }
    const float alpha = sa + da * (1.0F - sa);
    for (std::size_t k = 0; k < 3; ++k) {
        // Where there is nothing below there is nothing to mix with, and the top shows as it is.
        const float c = sa * (1.0F - da) * top[k] + sa * da * made[k] +
                        (1.0F - sa) * da * under[k];
        d[k] = std::uint8_t(std::lround(std::clamp(c, 0.0F, 1.0F) * 255.0F));
    }
    d[3] = std::uint8_t(std::lround(std::clamp(alpha, 0.0F, 1.0F) * 255.0F));
}

} // namespace

void parallel(int count, const std::function<void(int, int)>& work) {
    static Crew crew;
    crew.run(count, work);
}

void lay_over(Image& under, const Image& top, double opacity, ldoc::BlendMode mode) {
    const int w = std::min(under.width, top.width);
    const int a = int(std::lround(std::clamp(opacity, 0.0, 1.0) * 256.0));
    if (a <= 0)
        return;
    parallel(std::min(under.height, top.height), [&](int from, int to) {
        for (int y = from; y < to; ++y) {
            std::uint8_t* d = under.row(y);
            const std::uint8_t* s = top.row(y);
            if (mode == ldoc::BlendMode::Normal && a >= 256 && top.opaque) {
                std::memcpy(d, s, std::size_t(w) * 4);
                continue;
            }
            for (int x = 0; x < w; ++x, d += 4, s += 4)
                if (mode == ldoc::BlendMode::Normal)
                    over(d, s, a);
                else
                    blend(d, s, float(a) / 256.0F, mode);
        }
    });
    if (top.opaque && a >= 256 && mode == ldoc::BlendMode::Normal && w == under.width &&
        top.height >= under.height)
        under.opaque = true;
}

void place(Image& canvas, const Image& picture, const Placement& where) {
    const double det = where.xx * where.yy - where.xy * where.yx;
    const double x0 = std::max(0.0, where.left);
    const double y0 = std::max(0.0, where.top);
    const double x1 = std::min(double(picture.width), where.right);
    const double y1 = std::min(double(picture.height), where.bottom);
    if (picture.empty() || canvas.empty() || std::abs(det) < 1e-12 || x1 <= x0 || y1 <= y0 ||
        where.opacity <= 0.0)
        return;

    // Its corners on the canvas, for where to look at all.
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
    const int cx0 = std::max(0, int(std::floor(left)));
    const int cx1 = std::min(canvas.width, int(std::ceil(right)));
    const int cy0 = std::max(0, int(std::floor(top)));
    const int cy1 = std::min(canvas.height, int(std::ceil(bottom)));
    if (cx1 <= cx0 || cy1 <= cy0)
        return;

    const int a = int(std::lround(std::clamp(where.opacity, 0.0, 1.0) * 256.0));
    const bool normal = where.mode == ldoc::BlendMode::Normal;
    const auto whole = [](double v) { return std::abs(v - std::round(v)) < 1e-4; };
    // A picture that lands pixel on pixel is copied. It is most of them.
    if (where.xx == 1.0 && where.yy == 1.0 && where.xy == 0.0 && where.yx == 0.0 &&
        whole(where.tx) && whole(where.ty) && whole(x0) && whole(y0) && whole(x1) && whole(y1) &&
        where.soft <= 0.0) {
        const int ox = int(std::lround(where.tx));
        const int oy = int(std::lround(where.ty));
        parallel(cy1 - cy0, [&](int from, int to) {
            for (int y = cy0 + from; y < cy0 + to; ++y) {
                std::uint8_t* d = canvas.row(y) + std::size_t(cx0) * 4;
                const std::uint8_t* s = picture.row(y - oy) + std::size_t(cx0 - ox) * 4;
                if (normal && a >= 256 && picture.opaque) {
                    std::memcpy(d, s, std::size_t(cx1 - cx0) * 4);
                    continue;
                }
                for (int x = cx0; x < cx1; ++x, d += 4, s += 4)
                    normal ? over(d, s, a) : blend(d, s, float(a) / 256.0F, where.mode);
            }
        });
        if (normal && a >= 256 && picture.opaque && cx0 == 0 && cy0 == 0 && cx1 == canvas.width &&
            cy1 == canvas.height)
            canvas.opaque = true;
        return;
    }

    // Axis-aligned fast path (zoom, picture-in-picture, crop and pan with no rotation):
    // precompute horizontal sample coordinates, weights and edge coverage once instead of per
    // pixel.
    if (where.xy == 0.0 && where.yx == 0.0) {
        const double ixx = 1.0 / where.xx;
        const double iyy = 1.0 / where.yy;
        const double sx = std::abs(where.xx);
        const double sy = std::abs(where.yy);
        const double soft = std::max(0.0, where.soft);
        const int span_x = cx1 - cx0;
        struct XTap {
            int u0 = 0;
            int u1 = 0;
            int wu = 0;
            double cover = 0.0;
        };
        std::vector<XTap> xtaps(static_cast<std::size_t>(span_x));
        int active_x0 = span_x;
        int active_x1 = 0;
        for (int xi = 0; xi < span_x; ++xi) {
            const double u = (double(cx0 + xi) + 0.5 - where.tx) * ixx;
            const double edge_x = std::min(u - x0, x1 - u);
            if (edge_x * sx <= -0.5)
                continue;
            double cov = std::min(1.0, edge_x * sx + 0.5);
            if (soft > 0.0)
                cov *= std::clamp(edge_x / soft, 0.0, 1.0);
            if (cov <= 0.0)
                continue;
            const double fu = u - 0.5;
            const int iu = int(std::floor(fu));
            xtaps[std::size_t(xi)] = {std::clamp(iu, 0, picture.width - 1) * 4,
                                      std::clamp(iu + 1, 0, picture.width - 1) * 4,
                                      int((fu - iu) * 256.0), cov};
            active_x0 = std::min(active_x0, xi);
            active_x1 = std::max(active_x1, xi + 1);
        }
        if (active_x1 <= active_x0)
            return;
        parallel(cy1 - cy0, [&](int from, int to) {
            for (int y = cy0 + from; y < cy0 + to; ++y) {
                const double v = (double(y) + 0.5 - where.ty) * iyy;
                const double edge_y = std::min(v - y0, y1 - v);
                if (edge_y * sy <= -0.5)
                    continue;
                double cov_y = std::min(1.0, edge_y * sy + 0.5);
                if (soft > 0.0)
                    cov_y *= std::clamp(edge_y / soft, 0.0, 1.0);
                if (cov_y <= 0.0)
                    continue;
                const double fv = v - 0.5;
                const int iv = int(std::floor(fv));
                const int wv = int((fv - iv) * 256.0);
                const int inv_wv = 256 - wv;
                const std::uint8_t* up = picture.row(std::clamp(iv, 0, picture.height - 1));
                const std::uint8_t* down = picture.row(std::clamp(iv + 1, 0, picture.height - 1));
                std::uint8_t* d = canvas.row(y) + std::size_t(cx0 + active_x0) * 4;
                const double a_y = double(a) * cov_y;
                for (int xi = active_x0; xi < active_x1; ++xi, d += 4) {
                    const XTap& xt = xtaps[std::size_t(xi)];
                    if (xt.cover <= 0.0)
                        continue;
                    const int wu = xt.wu;
                    const int inv_wu = 256 - wu;
                    const std::uint8_t* u0_up = up + xt.u0;
                    const std::uint8_t* u1_up = up + xt.u1;
                    const std::uint8_t* u0_dn = down + xt.u0;
                    const std::uint8_t* u1_dn = down + xt.u1;
                    std::uint8_t s[4];
                    for (int k = 0; k < 4; ++k) {
                        const int p = u0_up[k] * inv_wu + u1_up[k] * wu;
                        const int q = u0_dn[k] * inv_wu + u1_dn[k] * wu;
                        s[k] = std::uint8_t((p * inv_wv + q * wv + 32768) >> 16);
                    }
                    if (normal)
                        over(d, s, int(a_y * xt.cover + 0.5));
                    else
                        blend(d, s, float(a_y / 256.0 * xt.cover), where.mode);
                }
            }
        });
        return;
    }

    // Backwards: for each pixel of the canvas, where in the picture it comes from.
    const double ixx = where.yy / det;
    const double ixy = -where.xy / det;
    const double iyx = -where.yx / det;
    const double iyy = where.xx / det;
    // How many of the canvas's pixels one of the picture's covers, so that an edge is always
    // one canvas pixel soft and never a staircase.
    const double sx = std::hypot(where.xx, where.yx);
    const double sy = std::hypot(where.xy, where.yy);
    const double soft = std::max(0.0, where.soft);
    parallel(cy1 - cy0, [&](int from, int to) {
        for (int y = cy0 + from; y < cy0 + to; ++y) {
            std::uint8_t* d = canvas.row(y) + std::size_t(cx0) * 4;
            const double rx = double(cx0) + 0.5 - where.tx;
            const double ry = double(y) + 0.5 - where.ty;
            double u = ixx * rx + ixy * ry;
            double v = iyx * rx + iyy * ry;
            for (int x = cx0; x < cx1; ++x, d += 4, u += ixx, v += iyx) {
                const double edge_x = std::min(u - x0, x1 - u);
                const double edge_y = std::min(v - y0, y1 - v);
                double cover = std::min(1.0, edge_x * sx + 0.5) * std::min(1.0, edge_y * sy + 0.5);
                if (edge_x * sx <= -0.5 || edge_y * sy <= -0.5 || cover <= 0.0)
                    continue;
                if (soft > 0.0)
                    cover *= std::clamp(edge_x / soft, 0.0, 1.0) *
                             std::clamp(edge_y / soft, 0.0, 1.0);
                // Between the four pixels round the point.
                const double fu = u - 0.5;
                const double fv = v - 0.5;
                const int iu = int(std::floor(fu));
                const int iv = int(std::floor(fv));
                const int wu = int((fu - iu) * 256.0);
                const int wv = int((fv - iv) * 256.0);
                const int u0 = std::clamp(iu, 0, picture.width - 1);
                const int u1 = std::clamp(iu + 1, 0, picture.width - 1);
                const std::uint8_t* up = picture.row(std::clamp(iv, 0, picture.height - 1));
                const std::uint8_t* down = picture.row(std::clamp(iv + 1, 0, picture.height - 1));
                std::uint8_t s[4];
                for (int k = 0; k < 4; ++k) {
                    const int p = up[u0 * 4 + k] * (256 - wu) + up[u1 * 4 + k] * wu;
                    const int q = down[u0 * 4 + k] * (256 - wu) + down[u1 * 4 + k] * wu;
                    s[k] = std::uint8_t((p * (256 - wv) + q * wv + 32768) >> 16);
                }
                if (normal)
                    over(d, s, int(double(a) * cover + 0.5));
                else
                    blend(d, s, float(double(a) / 256.0 * cover), where.mode);
            }
        }
    });
}

} // namespace lcut
