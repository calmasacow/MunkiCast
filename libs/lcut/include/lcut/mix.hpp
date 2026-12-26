// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lcut/media.hpp"
#include "lcut/render.hpp"
#include "ldoc/subdocument.hpp"

#include <map>
#include <memory>
#include <span>
#include <vector>

namespace lcomp {
class AudioFilters;
}

namespace lcut {

/// How loud a track got, each side, as a share of full scale.
struct Level {
    float left = 0.0F;
    float right = 0.0F;
};

/// The timeline's sound, a block at a time.
///
/// It remembers nothing about where it has been except what its effects need to: a compressor
/// has to know what it heard a moment ago. Reset it before starting somewhere else.
class Mixer {
public:
    Mixer();
    ~Mixer();
    Mixer(const Mixer&) = delete;
    Mixer& operator=(const Mixer&) = delete;

    /// The number of samples a block has. Effects work in blocks this long and no other.
    static constexpr int kBlock = 480;

    /// `kBlock` stereo samples, the first at timeline position `from` in frames and each one
    /// `step` frames after the last. `levels`, if given, comes back with one entry per track in
    /// the timeline's order and then the master's.
    void mix(const ldoc::Timeline& timeline, double from, double step, std::span<float> out,
             MediaReader& media, const Sources& sources, std::vector<Level>* levels = nullptr);

    void reset();

private:
    void tracks(const ldoc::Timeline& timeline, double from, double step, std::span<float> out,
                MediaReader& media, const Sources& sources, std::vector<Level>* levels, int depth);
    /// One clip's own sound, before the track has had its say.
    void clip(const ldoc::Timeline& timeline, const ldoc::Clip& clip, double from, double step,
              std::span<float> out, MediaReader& media, const Sources& sources, int depth);

    std::map<ldoc::Id, std::unique_ptr<lcomp::AudioFilters>> effects_;
};

} // namespace lcut
