// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lcut/sync.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace lcut {
namespace {

/// Changes in loudness and not loudness: how far each moment stands from the second round it,
/// on a scale where twice as loud is one step wherever it is. A microphone's distance and its
/// gain both go.
std::vector<float> shape(std::span<const float> loud, int rate) {
    const auto n = static_cast<std::ptrdiff_t>(loud.size());
    std::vector<double> sum(loud.size() + 1, 0.0);
    std::vector<float> level(loud.size());
    for (std::size_t i = 0; i < loud.size(); ++i) {
        level[i] = std::log2(loud[i] + 0.01F);
        sum[i + 1] = sum[i] + double(level[i]);
    }
    std::vector<float> out(loud.size());
    for (std::ptrdiff_t i = 0; i < n; ++i) {
        const std::ptrdiff_t a = std::max<std::ptrdiff_t>(0, i - rate / 2);
        const std::ptrdiff_t b = std::min<std::ptrdiff_t>(n, i + rate / 2 + 1);
        out[std::size_t(i)] = level[std::size_t(i)] -
                              float((sum[std::size_t(b)] - sum[std::size_t(a)]) / double(b - a));
    }
    return out;
}

std::vector<float> coarser(const std::vector<float>& fine, int by) {
    std::vector<float> out(fine.size() / std::size_t(by));
    for (std::size_t i = 0; i < out.size(); ++i) {
        for (int k = 0; k < by; ++k)
            out[i] += fine[i * std::size_t(by) + std::size_t(k)];
        out[i] /= float(by);
    }
    return out;
}

/// How alike they are with `b` starting `lag` readings before `a` does.
double alike(const std::vector<float>& a, const std::vector<float>& b, std::ptrdiff_t lag,
             std::ptrdiff_t least) {
    const std::ptrdiff_t from = std::max<std::ptrdiff_t>(0, -lag);
    const std::ptrdiff_t to =
        std::min(std::ptrdiff_t(a.size()), std::ptrdiff_t(b.size()) - lag);
    if (to - from < least)
        return 0.0;
    float ab = 0.0F;
    float aa = 0.0F;
    float bb = 0.0F;
    const float* pa = a.data();
    const float* pb = b.data() + lag;
    for (std::ptrdiff_t i = from; i < to; ++i) {
        ab += pa[i] * pb[i];
        aa += pa[i] * pa[i];
        bb += pb[i] * pb[i];
    }
    const double size = std::sqrt(double(aa) * double(bb));
    return size > 1e-3 ? double(ab) / size : 0.0;
}

} // namespace

std::optional<SoundMatch> match_sound(std::span<const float> picture, std::span<const float> sound,
                                      int rate) {
    // Roughly first, at a tenth of the readings, then exactly round the likeliest places.
    constexpr int kCoarse = 10;
    constexpr double kEnough = 0.45;
    if (rate < kCoarse || picture.size() < std::size_t(rate) || sound.size() < std::size_t(rate))
        return std::nullopt;
    const std::vector<float> a = shape(picture, rate);
    const std::vector<float> b = shape(sound, rate);
    // Overlapping by a moment, anything matches anything.
    const auto least = std::ptrdiff_t(
        std::max<std::size_t>(std::size_t(rate), std::min(std::min(a.size(), b.size()) / 2,
                                                          std::size_t(rate) * 10)));

    const std::vector<float> ca = coarser(a, kCoarse);
    const std::vector<float> cb = coarser(b, kCoarse);
    std::vector<SoundMatch> rough;
    for (std::ptrdiff_t lag = -std::ptrdiff_t(ca.size()); lag < std::ptrdiff_t(cb.size()); ++lag)
        if (const double s = alike(ca, cb, lag, least / kCoarse); s > 0.15)
            rough.push_back({double(lag), s});
    const std::size_t keep = std::min<std::size_t>(rough.size(), 24);
    std::partial_sort(rough.begin(), rough.begin() + std::ptrdiff_t(keep), rough.end(),
                      [](const SoundMatch& x, const SoundMatch& y) { return x.score > y.score; });

    SoundMatch best;
    double second = 0.0;
    std::vector<SoundMatch> exact;
    for (std::size_t i = 0; i < keep; ++i) {
        SoundMatch top;
        const auto about = std::ptrdiff_t(rough[i].offset) * kCoarse;
        for (std::ptrdiff_t lag = about - kCoarse; lag <= about + kCoarse; ++lag)
            if (const double s = alike(a, b, lag, least); s > top.score)
                top = {double(lag), s};
        exact.push_back(top);
        if (top.score > best.score)
            best = top;
    }
    for (const SoundMatch& m : exact)
        if (std::abs(m.offset - best.offset) > double(rate) / 4)
            second = std::max(second, m.score);
    if (best.score < kEnough || second > best.score * 0.9)
        return std::nullopt;
    best.offset /= rate;
    return best;
}

} // namespace lcut
