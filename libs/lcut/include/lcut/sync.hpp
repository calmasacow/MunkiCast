// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <optional>
#include <span>

namespace lcut {

/// Where one recording of a moment lies in another.
struct SoundMatch {
    /// How far into the sound the picture begins, in seconds. Negative when it began first.
    double offset = 0.0;
    /// How alike they are where they lie over each other, up to 1.
    double score = 0.0;
};

/// Find a camera's own sound in a recording made apart from it, by how loud each is from moment
/// to moment -- which two microphones agree about even when nothing else of theirs is alike.
///
/// Both are `rate` readings a second. Nothing when they do not match anywhere, or match as well
/// in two places, which is what music and room tone do.
///
/// ponytail: good to one reading, a hundredth of a second here, which is under half a frame at
/// 50. Correlate the samples themselves around the answer if lips ever show it. And one offset
/// for the whole clip: clocks that drift apart over an hour are not followed.
[[nodiscard]] std::optional<SoundMatch> match_sound(std::span<const float> picture,
                                                    std::span<const float> sound, int rate);

} // namespace lcut
