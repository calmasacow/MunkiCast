// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ldoc/subcommand.hpp"
#include "ldoc/subdocument.hpp"

#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

/// The edits an editor makes, as arithmetic on a timeline.
///
/// Each takes a timeline, changes it in place, and says why when it cannot. None of them knows
/// about undo, a mouse or a file: the caller works on a copy, and `timeline_change` turns the
/// difference between the copy and the original into one undoable command. That is what lets a
/// drag be shown while it is happening -- the copy is drawn and thrown away on every movement
/// -- and be one step of history when it is let go.
///
/// What "every track" means here is the auto-select rule: an edit that reaches past the clips
/// it names touches the tracks that are unlocked and have auto-select on. A track the edit was
/// aimed at always takes part, unless it is locked.
namespace ldoc {

/// How many frames of media a clip has to draw on, counted like `Clip::source_in`. Zero means
/// there is no end to it: a title, a still, or a file nobody has measured yet.
using MediaLength = std::function<Frame(const Clip&)>;

using Edited = std::expected<void, std::string>;

/// A clip and the track it goes on.
struct Placement {
    Id track;
    Clip clip;
};

struct ClipPlace {
    Track* track = nullptr;
    Clip* clip = nullptr;
};

// ---- looking ---------------------------------------------------------------------------------

/// Find a clip by its id, wherever it is.
[[nodiscard]] ClipPlace find_clip(Timeline& timeline, const Id& id);
[[nodiscard]] const Track* track_of(const Timeline& timeline, const Id& clip);
/// Those clips, and every clip linked to one of them.
[[nodiscard]] std::vector<Id> with_links(const Timeline& timeline, const std::vector<Id>& clips);
/// The empty stretch around `at` on a track: after the clip before it, up to the next clip.
/// Nothing when a clip is there, or when nothing follows.
[[nodiscard]] std::optional<std::pair<Frame, Frame>> gap_at(const Track& track, Frame at);
/// Every place a clip begins or ends, in order, once each.
[[nodiscard]] std::vector<Frame> edit_points(const Timeline& timeline);

// ---- one clip --------------------------------------------------------------------------------

/// The same clip opening `frames` later (or earlier, when negative) and ending where it did.
/// The picture under every remaining frame is unchanged: the media window, the speed ramp, the
/// keyframes and the markers all move with the edge.
[[nodiscard]] Clip head_trimmed(Clip clip, Frame frames);
/// How far the clip could be opened up at each end before its media runs out. A very large
/// number when it never does.
[[nodiscard]] Frame head_room(const Clip& clip, const MediaLength& media);
[[nodiscard]] Frame tail_room(const Clip& clip, const MediaLength& media);

// ---- putting clips down ----------------------------------------------------------------------

/// Record over whatever is there. What is under the new clips is trimmed and split, never more
/// than that.
Edited overwrite(Timeline& timeline, std::vector<Placement> placements);
/// Open a gap of `length` at `at` on every track, splitting what is there, and fill it.
Edited insert(Timeline& timeline, Frame at, Frame length, std::vector<Placement> placements);
/// Put each clip where the one at `at` is, at that clip's length. A placement's `start` is the
/// timeline frame its first media frame belongs on, so the two playheads line up.
Edited replace(Timeline& timeline, Frame at, std::vector<Placement> placements,
               const MediaLength& media);
/// Swap what is between `from` and `to` for clips of another length, and close up or make room.
Edited ripple_overwrite(Timeline& timeline, Frame from, Frame to,
                        std::vector<Placement> placements);
/// The lowest video track with nothing on or above it between the two frames, making one when
/// every track is busy there.
[[nodiscard]] Id track_on_top(Timeline& timeline, Frame from, Frame to);

// ---- taking clips away -----------------------------------------------------------------------

/// Leave a gap.
Edited lift(Timeline& timeline, const std::vector<Id>& clips);
/// Close it behind them.
Edited ripple_delete(Timeline& timeline, const std::vector<Id>& clips);
/// Take everything between two frames out of every track. `ripple` closes the gap.
Edited extract(Timeline& timeline, Frame from, Frame to, bool ripple);
Edited close_gap(Timeline& timeline, const Id& track, Frame at);
/// Close every stretch that is empty on all the tracks taking part. A gap over which something
/// else is still playing stays: closing it would pull a picture away from its sound.
Edited close_gaps(Timeline& timeline);

// ---- moving ----------------------------------------------------------------------------------

/// Move clips by `frames`, and by `lanes` video tracks (up is positive) or audio tracks (down is
/// positive) for the kind of track named. What they land on is recorded over; with `inserting`
/// it is pushed along instead.
Edited move_clips(Timeline& timeline, const std::vector<Id>& clips, Frame frames, int lanes,
                  TrackKind lane_kind, bool inserting = false);
/// Change places with the clip beside it. `towards` is -1 for the left, +1 for the right.
Edited swap_clip(Timeline& timeline, const Id& clip, int towards);

// ---- cutting ---------------------------------------------------------------------------------

/// Cut at `at`: the named clips, or with none named every track.
Edited split(Timeline& timeline, Frame at, const std::vector<Id>& clips = {});
/// Join the two halves of a cut that changes nothing: the same media, running straight on.
Edited join(Timeline& timeline, Frame at, const std::vector<Id>& clips = {});
/// Whether the cut that opens this clip is one of those.
[[nodiscard]] bool through_edit(const Track& track, const Clip& clip);

// ---- trimming --------------------------------------------------------------------------------

/// Which side of a clip.
enum class Edge : std::uint8_t { Head, Tail };

struct ClipEdge {
    Id clip;
    Edge edge = Edge::Head;
    friend bool operator==(const ClipEdge&, const ClipEdge&) = default;
};

/// The rest return how far the edit actually went: media runs out, clips cannot be shorter than
/// a frame, and stopping there is what a hand on a mouse expects.
using Trimmed = std::expected<Frame, std::string>;

/// Move edges within the space around them, leaving gaps.
Trimmed trim(Timeline& timeline, const std::vector<ClipEdge>& edges, Frame frames,
             const MediaLength& media);
/// Move edges and everything after them.
Trimmed ripple_trim(Timeline& timeline, const std::vector<ClipEdge>& edges, Frame frames,
                    const MediaLength& media);
/// Move the cut before each clip: one side gives up what the other gains.
Trimmed roll(Timeline& timeline, const std::vector<Id>& incoming, Frame frames,
             const MediaLength& media);
/// Show a later (or earlier) part of the media in the same place.
Trimmed slip(Timeline& timeline, const std::vector<Id>& clips, Frame frames,
             const MediaLength& media);
/// Move clips between their neighbours, which are trimmed to suit.
Trimmed slide(Timeline& timeline, const std::vector<Id>& clips, Frame frames,
              const MediaLength& media);
/// Trim the start or the end of the clips under `at` to it, and close up.
Trimmed trim_to(Timeline& timeline, Frame at, Edge edge, const MediaLength& media);

// ---- speed -----------------------------------------------------------------------------------

/// Run clips at another speed, showing the same media: half the speed is twice the length.
/// `ripple` moves what follows; without it a longer clip stops at its neighbour.
Edited set_speed(Timeline& timeline, const std::vector<Id>& clips, double speed, bool ripple,
                 const MediaLength& media);
/// Give the stretch of a clip from `at` to the next speed change a speed of its own.
Edited set_ramp(Timeline& timeline, const Id& clip, Frame at, double speed);
/// Take away the speed change at exactly `at`, which goes on at the speed before it.
Edited clear_ramp(Timeline& timeline, const Id& clip, Frame at);
/// Hold the frame at `at` for the length of the clip.
Edited freeze(Timeline& timeline, const Id& clip, Frame at);

// ---- finishing -------------------------------------------------------------------------------

/// Drop what an edit has left meaningless: a transition with no clip before it, a link with one
/// clip in it, a fade longer than its clip.
void tidy(Timeline& timeline);

/// The one command that turns `before` into `after`, or nothing when they are the same.
[[nodiscard]] std::optional<TimelineCommand> timeline_change(const Timeline& before,
                                                             const Timeline& after,
                                                             std::string description);

} // namespace ldoc
