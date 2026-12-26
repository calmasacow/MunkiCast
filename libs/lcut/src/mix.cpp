// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lcut/mix.hpp"

#include <lcomp/audio_filters.hpp>
#include <lcomp/filters.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace lcut {
namespace {

using ldoc::Clip;
using ldoc::Frame;
using ldoc::Timeline;

constexpr int kDeepest = 8;
constexpr std::size_t kSamples = std::size_t(Mixer::kBlock) * 2;

double gain_of(double db) { return db <= -100.0 ? 0.0 : std::pow(10.0, db / 20.0); }

/// Where in its media a clip is, at a place between two frames as well as on one.
double media_between(const Clip& clip, double at) {
    const auto frame = Frame(std::floor(at));
    const double here = clip.media_at(frame);
    return here + (clip.media_at(frame + 1) - here) * (at - double(frame));
}

/// The clip's level at a place on the timeline: its volume, its fades, and its share of any
/// cross fade at either end.
double level_at(const ldoc::Track& track, const Clip& clip, double at) {
    double level = gain_of(clip.gain_db + clip.param("volume", Frame(std::floor(at))));
    const double into = at - double(clip.start);
    const double left = double(clip.end()) - at;
    if (clip.fade_in > 0 && into < double(clip.fade_in))
        level *= std::clamp(into / double(clip.fade_in), 0.0, 1.0);
    if (clip.fade_out > 0 && left < double(clip.fade_out))
        level *= std::clamp(left / double(clip.fade_out), 0.0, 1.0);
    if (clip.transition.real()) {
        const double from = double(clip.start - clip.transition.lead());
        level *= std::clamp((at - from) / double(clip.transition.duration), 0.0, 1.0);
    }
    for (const Clip& next : track.clips)
        if (next.start == clip.end() && next.transition.real()) {
            const double from = double(next.start - next.transition.lead());
            level *= 1.0 - std::clamp((at - from) / double(next.transition.duration), 0.0, 1.0);
        }
    return level;
}

/// From when to when a clip is heard, which is longer than it is when it is faded across.
std::pair<double, double> heard(const ldoc::Track& track, const Clip& clip) {
    double from = double(clip.start);
    double to = double(clip.end());
    if (clip.transition.real())
        from -= double(clip.transition.lead());
    for (const Clip& next : track.clips)
        if (next.start == clip.end() && next.transition.real())
            to += double(next.transition.trail());
    return {from, to};
}

/// Equal power, and unity in the middle, so a track nobody has panned is not turned down.
std::pair<float, float> pan_of(double pan) {
    pan = std::clamp(pan, -1.0, 1.0);
    return {float(pan > 0.0 ? std::cos(pan * std::numbers::pi / 2.0) : 1.0),
            float(pan < 0.0 ? std::cos(pan * std::numbers::pi / 2.0) : 1.0)};
}

} // namespace

Mixer::Mixer() = default;
Mixer::~Mixer() = default;

void Mixer::reset() { effects_.clear(); }

void Mixer::clip(const Timeline& t, const Clip& c, double from, double step, std::span<float> out,
                 MediaReader& media, const Sources& sources, int depth) {
    const double fps = t.fps.hz();
    const double a = media_between(c, from) / fps;
    const double b = media_between(c, from + step * kBlock) / fps;
    const double pace = (b - a) / kBlock;
    if (c.generator == "timeline") {
        const auto inner =
            sources.nested && depth < kDeepest ? sources.nested(c.source) : nullptr;
        if (inner)
            tracks(*inner, a * inner->fps.hz(), pace * inner->fps.hz(), out, media, sources,
                   nullptr, depth + 1);
    } else if (c.is_media()) {
        media.sound(c.source, a, pace, out);
    }
}

void Mixer::tracks(const Timeline& t, double from, double step, std::span<float> out,
                   MediaReader& media, const Sources& sources, std::vector<Level>* levels,
                   int depth) {
    std::ranges::fill(out, 0.0F);
    const double until = from + step * kBlock;
    const double first = std::min(from, until);
    const double last = std::max(from, until);
    std::array<float, kSamples> lane{};
    std::array<float, kSamples> one{};
    if (levels)
        levels->assign(t.tracks.size() + 1, {});
    for (std::size_t n = 0; n < t.tracks.size(); ++n) {
        const ldoc::Track& track = t.tracks[n];
        if (track.kind != ldoc::TrackKind::Audio || !t.audible(track))
            continue;
        lane.fill(0.0F);
        bool any = false;
        for (const Clip& c : track.clips) {
            const auto [begins, ends] = heard(track, c);
            if (!c.enabled || ends <= first || begins >= last)
                continue;
            any = true;
            one.fill(0.0F);
            clip(t, c, from, step, one, media, sources, depth);
            const bool filtered = std::ranges::any_of(c.effects, [](const ldoc::Effect& e) {
                const auto* info = lcomp::filter_info(e.type);
                return e.enabled && info && info->audio;
            });
            if (filtered) {
                auto& chain = effects_[c.id];
                if (!chain)
                    chain = std::make_unique<lcomp::AudioFilters>();
                // One that will not run leaves the sound as it was, which is better than none.
                std::array<float, kSamples> tried = one;
                std::vector<ldoc::Effect> sound;
                for (const ldoc::Effect& e : c.effects)
                    if (const auto* info = lcomp::filter_info(e.type); info && info->audio)
                        sound.push_back(e);
                if (chain->process(tried, sound))
                    one = tried;
            }
            // The level is worked out at each end of the block and drawn straight between, except
            // that the clip itself begins and ends on the sample it should.
            const double g0 = level_at(track, c, from);
            const double g1 = level_at(track, c, until);
            const double p0 = c.param("pan", Frame(std::floor(from))) / 100.0;
            const double p1 = c.param("pan", Frame(std::floor(until))) / 100.0;
            const auto [l0, r0] = pan_of(p0);
            const auto [l1, r1] = pan_of(p1);
            for (int i = 0; i < kBlock; ++i) {
                const double at = from + step * i;
                if (at < begins || at >= ends)
                    continue;
                const float k = float(i) / kBlock;
                const auto g = float(g0 + (g1 - g0) * double(k));
                const auto s = std::size_t(i) * 2;
                lane[s] += one[s] * g * (l0 + (l1 - l0) * k);
                lane[s + 1] += one[s + 1] * g * (r0 + (r1 - r0) * k);
            }
        }
        if (!any)
            continue;
        const auto gain = float(gain_of(track.gain_db));
        const auto [l, r] = pan_of(track.pan);
        Level level;
        for (std::size_t s = 0; s < kSamples; s += 2) {
            const float x = lane[s] * gain * l;
            const float y = lane[s + 1] * gain * r;
            out[s] += x;
            out[s + 1] += y;
            level.left = std::max(level.left, std::abs(x));
            level.right = std::max(level.right, std::abs(y));
        }
        if (levels)
            (*levels)[n] = level;
    }
    const auto master = float(gain_of(t.master_gain_db));
    Level level;
    for (std::size_t s = 0; s < kSamples; s += 2) {
        out[s] *= master;
        out[s + 1] *= master;
        level.left = std::max(level.left, std::abs(out[s]));
        level.right = std::max(level.right, std::abs(out[s + 1]));
    }
    if (levels)
        levels->back() = level;
}

void Mixer::mix(const Timeline& timeline, double from, double step, std::span<float> out,
                MediaReader& media, const Sources& sources, std::vector<Level>* levels) {
    if (out.size() != kSamples)
        return;
    tracks(timeline, from, step, out, media, sources, levels, 0);
}

} // namespace lcut
