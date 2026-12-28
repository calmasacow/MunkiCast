// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lcut/image.hpp"

#include <array>
#include <cstdint>
#include <ldoc/subdocument.hpp>
#include <memory>
#include <span>
#include <string>

struct AVBufferRef;
struct AVFrame;

namespace lcomp {
struct VideoFilter;
}

namespace lcut {

/// What image.hpp and transition() do, done by the graphics card.
///
/// Pictures made here have `Image::card` and no `px`: they never leave the card unless they are
/// asked to. Everything is only written down until `finish`, which has the card do it and waits.
/// If the card gives up, `failed` says so, and whoever is using it goes on without.
///
/// For one thread at a time. Several can be open, and share the card's device.
class Gpu {
  public:
    /// Null where there is no card that can, and when MUNKICAST_RENDER_BACKEND is "cpu".
    [[nodiscard]] static std::shared_ptr<Gpu> open();
    ~Gpu();
    Gpu(const Gpu&) = delete;
    Gpu& operator=(const Gpu&) = delete;

    [[nodiscard]] Image canvas(int w, int h, bool black = false);
    void place(Image& canvas, const Image& picture, const Placement& where);
    [[nodiscard]] Image transition(ldoc::TransitionKind kind, const Image& from, const Image& to,
                                   double t);
    [[nodiscard]] Image filtered(const Image& picture, const lcomp::VideoFilter& filter);

    /// A decoded frame, from the card's own decoder or from memory, made `w` by `h` after so many
    /// quarter turns. Null for a layout it does not know, which is the scaler's to do.
    [[nodiscard]] ImagePtr decoded(const AVFrame& frame, int w, int h, int turns);

    /// Have it done. With `memory`, `image` has its `px` as well afterwards.
    bool finish(Image& image, bool memory);

    enum class Wire { Nv12, Yuv422p10 };
    /// A finished picture as an encoder takes it, planes tightly packed. Good until the next
    /// call. Both sides must be even. Empty when it could not be.
    [[nodiscard]] std::span<const std::uint8_t> wire(const Image& image, Wire layout);

    [[nodiscard]] bool failed() const;
    /// The FFmpeg device its decoders run on.
    [[nodiscard]] AVBufferRef* device() const;

    /// What the window's own device on the same card needs to show a finished RGBA8 picture
    /// without a copy of it. Linux: the same VkImage made there on this memory, with these `usage`
    /// bits, exportable as the opaque descriptor `fd`, and left in the general layout. Windows:
    /// `handle` is the texture's shared handle, and `card` starts with the adapter's LUID. Mac:
    /// `handle` is the id<MTLTexture> itself, as there is one device.
    struct Shared {
        std::uint64_t id = 0;
        int fd = -1;
        void* handle = nullptr;
        int width = 0;
        int height = 0;
        std::uint32_t usage = 0;
        std::uint32_t memory_type = 0;
        std::uint64_t size = 0;
        std::array<std::uint8_t, 16> card{};
    };

    /// Null when it cannot be shared. The descriptor or handle stays this side's.
    [[nodiscard]] static const Shared* shared(const Image& image);

  private:
    struct Impl;
    explicit Gpu(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace lcut
