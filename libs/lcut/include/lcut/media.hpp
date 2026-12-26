// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lcut/image.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>

namespace lcut {

/// The rate every sound here is worked in, whatever it was recorded at.
inline constexpr int kSampleRate = 48000;

/// Frames and sound out of media files, at any time and in any order.
///
/// Asked for one after another it decodes straight on; asked to jump it seeks. Going backwards
/// it keeps a run of frames, because a file can only be decoded forwards and one seek a frame
/// is a slideshow.
///
/// For one thread at a time. Two things that read at once -- a viewer and its sound -- each
/// have their own.
class MediaReader {
public:
    MediaReader();
    ~MediaReader();
    MediaReader(const MediaReader&) = delete;
    MediaReader& operator=(const MediaReader&) = delete;

    /// The frame showing `seconds` into the file, fitted inside `w` by `h`. Past either end it
    /// is the first or the last. Null when the file is missing or has no picture.
    [[nodiscard]] ImagePtr frame(const std::string& path, double seconds, int w, int h);

    /// A frame near `seconds`: the last one at or before it that can be read without the ones
    /// leading up to it. For a picture of roughly what is there, at a fraction of the cost.
    [[nodiscard]] ImagePtr glance(const std::string& path, double seconds, int w, int h);

    /// Stereo, interleaved: `out.size() / 2` samples, the first `from` seconds in and each one
    /// `step` seconds after the last. A `step` that is not a sample long is a speed, and a
    /// negative one runs backwards. False, and silence, when there is no sound to read.
    bool sound(const std::string& path, double from, double step, std::span<float> out);

    /// How long the file is, in seconds. Zero for a still and for one that will not open.
    [[nodiscard]] double seconds(const std::string& path);

    /// Let go of every file, so that they can be replaced or deleted.
    void close();

private:
    struct Video;
    struct Audio;
    Video* video(const std::string& path);
    Audio* audio(const std::string& path);

    std::map<std::string, std::unique_ptr<Video>> videos_;
    std::map<std::string, std::unique_ptr<Audio>> audios_;
    std::uint64_t clock_ = 0;
};

} // namespace lcut
