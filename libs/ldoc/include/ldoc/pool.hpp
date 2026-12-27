// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ldoc/types.hpp"
#include "ldoc/workbench.hpp"

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// The media pool: what is known about a project's media, and how it is arranged.
///
/// Kept in `Media.json` beside the manifest and not in it. A manifest is rewritten whole by
/// every build that opens the project, and one that had never heard of a keyword would drop
/// every keyword there is; a file it does not know about it leaves alone.
namespace ldoc {

/// A place in a clip worth coming back to. Seconds and not frames: a clip has a rate of its
/// own, and every timeline it is used on may have another.
struct PoolMarker {
    Id id;
    double at = 0.0;
    std::string name;
    std::uint32_t color = 0x2A7FDB;

    friend bool operator==(const PoolMarker&, const PoolMarker&) = default;
};

/// What somebody has said about one piece of media.
struct PoolClip {
    /// The file a subclip is a stretch of. Empty for a clip that is a whole file, whose key
    /// is the file.
    std::string file;
    /// What it is called, when that is not what its file is called.
    std::string name;
    /// How big the file was, which is how a file of the same name somewhere else is known to
    /// be this one. Zero when it was never seen.
    std::uint64_t bytes = 0;

    int rating = 0; ///< 0 to 5; 0 is unrated.
    bool good = false;
    bool rejected = false;
    std::uint32_t color = 0; ///< Packed 0xRRGGBB; 0 is none.
    std::vector<std::string> keywords;
    /// Everything that is only words, by field: "description", "comments", "scene", "shot",
    /// "take", "camera".
    std::map<std::string, std::string> notes;

    /// The marked range, in seconds. A subclip always has both.
    std::optional<double> in;
    std::optional<double> out;
    std::vector<PoolMarker> markers;

    /// Sound recorded separately, used in place of the clip's own, and where in that file the
    /// clip begins.
    std::string sound;
    double sound_offset = 0.0;

    [[nodiscard]] bool subclip() const { return !file.empty(); }
    /// Whether anybody has said anything that finding it again would need.
    [[nodiscard]] bool tagged() const;

    friend bool operator==(const PoolClip&, const PoolClip&) = default;
};

/// One test in a smart bin.
///
/// `field` is a name `ClipFacts::text` or `ClipFacts::number` answers to. `op` is "is", "is-not",
/// "contains", "lacks", "at-least" or "at-most".
struct PoolRule {
    std::string field;
    std::string op;
    std::string value;

    friend bool operator==(const PoolRule&, const PoolRule&) = default;
};

struct PoolBin {
    Id id;
    Id parent; ///< Nil at the top.
    std::string name;
    std::uint32_t color = 0;
    /// In every project on this computer rather than in this one.
    bool shared = false;

    /// Filled by its rules instead of by hand.
    bool smart = false;
    bool any = false; ///< One rule is enough, rather than all of them.
    std::vector<PoolRule> rules;

    /// Keys of clips. A clip may be in any number of bins: a bin is a list, not a place.
    std::vector<std::string> items;

    friend bool operator==(const PoolBin&, const PoolBin&) = default;
};

struct Pool {
    /// By key: a file's path -- relative to the project when it is inside it, so that the
    /// project can be moved -- or, for a subclip, that and an id.
    std::map<std::string, PoolClip> clips;
    std::vector<PoolBin> bins;

    [[nodiscard]] const PoolBin* bin(const Id& id) const;
    /// The file a key stands for, as a key.
    [[nodiscard]] const std::string& file_of(const std::string& key) const;
    /// `id` and every bin inside it.
    [[nodiscard]] std::vector<Id> family(const Id& id) const;

    friend bool operator==(const Pool&, const Pool&) = default;
};

/// What becomes of some clips, and of the bins. A clip set to nothing is forgotten.
struct PoolCommand {
    std::string label;
    std::map<std::string, std::optional<PoolClip>> clips;
    std::optional<std::vector<PoolBin>> bins;
};

struct PoolApplied {
    std::string description;
    PoolCommand inverse;
};

/// Do it, and say how to undo it. Refused, leaving the pool alone, if a bin would be its own
/// ancestor or hang from one that is not there.
[[nodiscard]] std::expected<PoolApplied, std::string> apply(Pool& pool, const PoolCommand& command);

using PoolHistory = SubHistory<Pool, PoolCommand>;

/// Everything a rule or a search may ask about a clip, some of it the file's and some of it
/// said by a person.
struct ClipFacts {
    std::string name;
    std::string folder;
    std::string kind; ///< "video", "audio" or "still".
    std::string codec;
    double seconds = 0.0;
    double fps = 0.0;
    int width = 0;
    int height = 0;
    int age_days = 0; ///< Since it was modified, in calendar days.
    int used = 0;     ///< Times it is on a timeline.
    bool offline = false;
    const PoolClip* said = nullptr;

    [[nodiscard]] std::optional<double> number(std::string_view field) const;
    /// Lower case, one entry per value: a clip has several keywords.
    [[nodiscard]] std::vector<std::string> text(std::string_view field) const;
};

[[nodiscard]] bool matches(const PoolRule& rule, const ClipFacts& clip);
/// Whether a smart bin holds it. One with no rules holds nothing.
[[nodiscard]] bool matches(const PoolBin& bin, const ClipFacts& clip);
/// Whether every word of `search` is somewhere in what is known about it.
[[nodiscard]] bool found(std::string_view search, const ClipFacts& clip);

/// The smart bins every project has, by a key that is not an id: they are not in the file.
struct StockBin {
    std::string key;
    PoolBin bin;
};
[[nodiscard]] const std::vector<StockBin>& stock_bins();

/// `shared` picks which of the two files is being written: this project's, or the one with the
/// bins that are in every project.
[[nodiscard]] std::string pool_to_json(const Pool& pool, bool shared = false);
[[nodiscard]] std::expected<Pool, std::string> pool_from_json(std::string_view text);

} // namespace ldoc
