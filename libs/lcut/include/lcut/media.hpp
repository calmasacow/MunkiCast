// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lcut/image.hpp"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace lcut {

/// The rate every sound here is worked in, whatever it was recorded at.
inline constexpr int kSampleRate = 48000;

/// What a media file's container and stream headers say about it.
struct ProbeInfo {
    int width = 0;
    int height = 0;
    double seconds = 0.0;
    double fps = 0.0;
    std::int64_t frames = 0;
    std::string codec;
    std::string audio_codec;
    int channels = 0;
    int sample_rate = 0;
    std::string timecode;
    std::string shot;
    bool still = false;
};

/// Read a file's stream and format metadata in-process without starting a subprocess.
/// Safe to call from any thread concurrently.
[[nodiscard]] ProbeInfo probe(const std::string& path);

/// Whether this machine can encode with one of FFmpeg's encoders: it is opened, so an encoder
/// that is built in but has no card or driver behind it is not one. Takes up to a second.
[[nodiscard]] bool encodes(const std::string& encoder);

/// Decode a file's primary audio stream into a peak envelope of `rate` buckets per second (0..1).
/// Optionally writes the container duration in seconds to `seconds_out`. Stops early when
/// `stop` becomes true. Safe to call from any thread concurrently.
[[nodiscard]] std::vector<float> audio_envelope(const std::string& path, int rate,
                                                double* seconds_out = nullptr,
                                                const std::atomic<bool>* stop = nullptr);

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
    /// With `gpu`, pictures are decoded and scaled by the card, where it can, and stay there.
    explicit MediaReader(std::shared_ptr<class Gpu> gpu = {});
    ~MediaReader();
    MediaReader(const MediaReader&) = delete;
    MediaReader& operator=(const MediaReader&) = delete;

    /// The frame showing `seconds` into the file, fitted inside `w` by `h`. Past either end it
    /// is the first or the last. Null when the file is missing or has no picture.
    [[nodiscard]] ImagePtr frame(const std::string& path, double seconds, int w, int h);

    /// Say that a new picture is being made. Two shots of one file in the same picture, as a
    /// dissolve between them has, are then each read by a decoder of their own: one going to
    /// and fro between them would seek twice a frame.
    void next_picture() { ++picture_; }

    /// That frame will be wanted soon. The file is opened and read up to it on another thread:
    /// between two keyframes that can take as long as thirty frames last. Unless it is wanted
    /// `soon`, half of the card's decoder is left for what is playing meanwhile.
    void expect(const std::string& path, double seconds, bool soon = false);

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
    struct Coming;
    /// Take in what `expect` has ready, and see to it that a frame wanted now is among it.
    void arrive(const std::string& path, double seconds);
    /// The decoder best placed to read `seconds` into the file, or any when that is negative.
    Video* video(const std::string& path, double seconds = -1.0, int w = 0, int h = 0);
    Audio* audio(const std::string& path);

    std::multimap<std::string, std::unique_ptr<Video>> videos_;
    std::map<std::string, std::unique_ptr<Audio>> audios_;
    std::shared_ptr<class Gpu> gpu_;
    std::vector<Coming> coming_;
    std::uint64_t clock_ = 0;
    std::uint64_t picture_ = 0;
};

} // namespace lcut
