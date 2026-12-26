// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ldoc/edits.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <ranges>
#include <set>
#include <utility>

namespace ldoc {
namespace {

constexpr Frame kForever = std::numeric_limits<Frame>::max() / 4;

bool takes_part(const Track& track) { return !track.locked && track.auto_select; }

void sort_clips(Track& track) { std::ranges::stable_sort(track.clips, {}, &Clip::start); }

Edited refuse_locked(const Track& track) {
    return std::unexpected(std::format("track '{}' is locked", track.name));
}

/// The pieces a cut makes keep their partners: the right-hand halves of a linked pair are
/// linked to each other, and no longer to the left-hand ones.
class Relink {
public:
    Id operator()(const Id& old) {
        if (old.is_nil())
            return old;
        const auto [it, fresh] = renamed_.try_emplace(old, Id{});
        if (fresh)
            it->second = Id::generate();
        return it->second;
    }

private:
    std::map<Id, Id> renamed_;
};

/// Cut the clip covering `at`, if there is one with frames on both sides of it.
void split_track(Track& track, Frame at, Relink& relink) {
    const auto it = std::ranges::find_if(
        track.clips, [at](const Clip& c) { return c.start < at && at < c.end(); });
    if (it == track.clips.end())
        return;
    Clip right = head_trimmed(*it, at - it->start);
    right.id = Id::generate();
    right.link = relink(it->link);
    right.transition = {};
    right.fade_in = 0;
    it->duration = at - it->start;
    it->fade_out = 0;
    std::erase_if(it->markers, [&](const Marker& m) { return m.at >= it->duration; });
    std::erase_if(it->ramp, [&](const SpeedPoint& p) { return p.at >= it->duration; });
    track.clips.insert(std::next(it), std::move(right));
}

/// Empty `[from, to)` on one track.
void clear_range(Track& track, Frame from, Frame to, Relink& relink) {
    split_track(track, from, relink);
    split_track(track, to, relink);
    std::erase_if(track.clips,
                  [=](const Clip& c) { return c.start >= from && c.end() <= to; });
}

/// Move everything on a track that starts at or after `from`. Going left it moves only when
/// there is room for all of it: a music bed lying under the cut stays where it is, and the
/// track beneath it is left alone rather than piled up.
bool shift_track(Track& track, Frame from, Frame frames) {
    const auto first = std::ranges::find_if(
        track.clips, [from](const Clip& c) { return c.start >= from; });
    if (first == track.clips.end())
        return true;
    if (frames < 0) {
        const Frame wall = first == track.clips.begin() ? 0 : std::prev(first)->end();
        if (first->start + frames < wall)
            return false;
    }
    for (auto it = first; it != track.clips.end(); ++it)
        it->start += frames;
    return true;
}

/// The clips on either side of one, on its own track.
Clip* before(Track& track, const Clip& clip) {
    Clip* found = nullptr;
    for (Clip& c : track.clips)
        if (c.id != clip.id && c.end() <= clip.start && (!found || c.start > found->start))
            found = &c;
    return found;
}

Clip* after(Track& track, const Clip& clip) {
    for (Clip& c : track.clips)
        if (c.id != clip.id && c.start >= clip.end())
            return &c;
    return nullptr;
}

double pace_at_end(const Clip& clip) {
    return clip.ramp.empty() ? clip.speed : clip.ramp.back().speed;
}

/// One clip that has changed length where it stands.
struct Change {
    const Track* track = nullptr;
    /// Where the clip starts, and where on other tracks the time opened up or closed.
    Frame start = 0;
    Frame from = 0;
    Frame by = 0;
};

/// Move what follows each change. On a track with changes of its own every later clip moves by
/// all of them that came before it. The other tracks follow the first of those tracks, so a
/// picture and its sound trimmed together open the rest up once and not twice.
void ripple(Timeline& timeline, const std::vector<Change>& changes) {
    if (changes.empty())
        return;
    const Track* lead = changes.front().track;
    std::vector<Change> led;
    for (const Change& c : changes)
        if (c.track == lead)
            led.push_back(c);
    std::ranges::sort(led, std::ranges::greater{}, &Change::from);
    for (Track& track : timeline.tracks) {
        const bool own = std::ranges::any_of(
            changes, [&](const Change& c) { return c.track == &track; });
        if (!own) {
            if (takes_part(track))
                for (const Change& c : led)
                    shift_track(track, c.from, c.by);
            continue;
        }
        for (Clip& clip : track.clips) {
            Frame by = 0;
            for (const Change& c : changes)
                if (c.track == &track && c.start < clip.start)
                    by += c.by;
            clip.start += by;
        }
    }
}

std::expected<std::vector<ClipPlace>, std::string> find_all(Timeline& timeline,
                                                            const std::vector<Id>& clips) {
    std::vector<ClipPlace> out;
    for (const Id& id : clips) {
        const ClipPlace place = find_clip(timeline, id);
        if (!place.clip)
            return std::unexpected("there is no such clip");
        if (place.track->locked)
            return std::unexpected(std::format("track '{}' is locked", place.track->name));
        out.push_back(place);
    }
    if (out.empty())
        return std::unexpected("nothing is selected");
    return out;
}

} // namespace

// ---- looking ---------------------------------------------------------------------------------

ClipPlace find_clip(Timeline& timeline, const Id& id) {
    for (Track& track : timeline.tracks)
        if (Clip* clip = track.clip(id))
            return {&track, clip};
    return {};
}

const Track* track_of(const Timeline& timeline, const Id& clip) {
    for (const Track& track : timeline.tracks)
        if (track.clip(clip))
            return &track;
    return nullptr;
}

std::vector<Id> with_links(const Timeline& timeline, const std::vector<Id>& clips) {
    std::set<Id> links;
    std::set<Id> wanted(clips.begin(), clips.end());
    for (const Track& track : timeline.tracks)
        for (const Clip& c : track.clips)
            if (wanted.contains(c.id) && !c.link.is_nil())
                links.insert(c.link);
    // The named ones first and in the order given, so the first is still the one that was
    // clicked on.
    std::vector<Id> out = clips;
    for (const Track& track : timeline.tracks)
        for (const Clip& c : track.clips)
            if (!wanted.contains(c.id) && links.contains(c.link))
                out.push_back(c.id);
    return out;
}

std::optional<std::pair<Frame, Frame>> gap_at(const Track& track, Frame at) {
    Frame from = 0;
    for (const Clip& c : track.clips) {
        if (c.covers(at))
            return std::nullopt;
        if (c.start > at)
            return std::pair{from, c.start};
        from = c.end();
    }
    return std::nullopt;
}

std::vector<Frame> edit_points(const Timeline& timeline) {
    std::set<Frame> points;
    for (const Track& track : timeline.tracks)
        for (const Clip& c : track.clips) {
            points.insert(c.start);
            points.insert(c.end());
        }
    return {points.begin(), points.end()};
}

// ---- one clip --------------------------------------------------------------------------------

Clip head_trimmed(Clip clip, Frame frames) {
    const double media = std::max(0.0, clip.media_at(clip.start + frames));
    // Rounded to a millionth before it is taken apart, so that a position worked out by adding
    // speeds together does not come back as 9.9999999 and a sub-frame.
    const double clean = std::round(media * 1e6) / 1e6;
    clip.source_in = static_cast<Frame>(std::floor(clean));
    clip.source_sub = clean - std::floor(clean);

    for (SpeedPoint& p : clip.ramp)
        p.at -= frames;
    while (!clip.ramp.empty() && clip.ramp.front().at <= 0) {
        clip.speed = clip.ramp.front().speed;
        clip.ramp.erase(clip.ramp.begin());
    }
    for (auto& [name, channel] : clip.params)
        for (Keyframe& k : channel.keys)
            k.at -= frames;
    for (Marker& m : clip.markers)
        m.at -= frames;
    std::erase_if(clip.markers, [](const Marker& m) { return m.at < 0; });

    clip.start += frames;
    clip.duration -= frames;
    return clip;
}

Frame head_room(const Clip& clip, const MediaLength& media) {
    const Frame length = clip.is_media() && media ? media(clip) : 0;
    if (length <= 0 || clip.speed == 0.0)
        return kForever;
    const double at = static_cast<double>(clip.source_in) + clip.source_sub;
    const double room = clip.speed > 0.0 ? at : static_cast<double>(length - 1) - at;
    return std::max<Frame>(0, static_cast<Frame>(std::floor(room / std::abs(clip.speed) + 1e-6)));
}

Frame tail_room(const Clip& clip, const MediaLength& media) {
    const Frame length = clip.is_media() && media ? media(clip) : 0;
    const double pace = pace_at_end(clip);
    if (length <= 0 || pace == 0.0)
        return kForever;
    // Where the media would be on the first frame past the end.
    const double at = clip.media_at(clip.end());
    const double room = pace > 0.0 ? static_cast<double>(length) - at : at + 1.0;
    return std::max<Frame>(0, static_cast<Frame>(std::floor(room / std::abs(pace) + 1e-6)));
}

// ---- putting clips down ----------------------------------------------------------------------

Edited overwrite(Timeline& timeline, std::vector<Placement> placements) {
    if (placements.empty())
        return std::unexpected("there is nothing to put down");
    Relink relink;
    for (const Placement& p : placements) {
        Track* track = timeline.track(p.track);
        if (!track)
            return std::unexpected("there is no such track");
        if (track->locked)
            return refuse_locked(*track);
        if (p.clip.duration <= 0)
            return std::unexpected("a clip needs a length");
        if (p.clip.start < 0)
            return std::unexpected("a clip cannot start before zero");
        clear_range(*track, p.clip.start, p.clip.end(), relink);
    }
    for (Placement& p : placements) {
        Track* track = timeline.track(p.track);
        track->clips.push_back(std::move(p.clip));
        sort_clips(*track);
    }
    tidy(timeline);
    return {};
}

Edited insert(Timeline& timeline, Frame at, Frame length, std::vector<Placement> placements) {
    if (length <= 0)
        return std::unexpected("a clip needs a length");
    at = std::max<Frame>(0, at);
    std::set<Id> aimed;
    for (const Placement& p : placements) {
        const Track* track = timeline.track(p.track);
        if (!track)
            return std::unexpected("there is no such track");
        if (track->locked)
            return refuse_locked(*track);
        aimed.insert(p.track);
    }
    Relink relink;
    for (Track& track : timeline.tracks) {
        if (!aimed.contains(track.id) && !takes_part(track))
            continue;
        split_track(track, at, relink);
        shift_track(track, at, length);
    }
    for (Placement& p : placements) {
        Track* track = timeline.track(p.track);
        track->clips.push_back(std::move(p.clip));
        sort_clips(*track);
    }
    tidy(timeline);
    return {};
}

Edited replace(Timeline& timeline, Frame at, std::vector<Placement> placements,
               const MediaLength& media) {
    bool any = false;
    for (Placement& p : placements) {
        Track* track = timeline.track(p.track);
        if (!track)
            return std::unexpected("there is no such track");
        if (track->locked)
            return refuse_locked(*track);
        const auto it = std::ranges::find_if(track->clips,
                                             [at](const Clip& c) { return c.covers(at); });
        if (it == track->clips.end())
            continue;
        // The incoming clip says which of its frames belongs under the playhead by where it
        // starts: `start` is the frame of the timeline its `source_in` would sit on.
        Clip fresh = p.clip;
        const Frame early = fresh.start - it->start;
        fresh = head_trimmed(std::move(fresh), -std::min(early, head_room(fresh, media)));
        fresh.start = it->start;
        fresh.duration = 1;
        const Frame room = tail_room(fresh, media);
        if (room + 1 < it->duration)
            return std::unexpected(std::format("'{}' is too short to replace '{}'", fresh.name,
                                               it->name));
        fresh.duration = it->duration;
        fresh.transition = it->transition;
        *it = std::move(fresh);
        any = true;
    }
    if (!any)
        return std::unexpected("there is no clip under the playhead to replace");
    tidy(timeline);
    return {};
}

Edited ripple_overwrite(Timeline& timeline, Frame from, Frame to,
                        std::vector<Placement> placements) {
    if (placements.empty())
        return std::unexpected("there is nothing to put down");
    Frame length = 0;
    std::set<Id> aimed;
    for (Placement& p : placements) {
        const Track* track = timeline.track(p.track);
        if (!track)
            return std::unexpected("there is no such track");
        if (track->locked)
            return refuse_locked(*track);
        aimed.insert(p.track);
        p.clip.start = from;
        length = std::max(length, p.clip.duration);
    }
    Relink relink;
    const Frame change = length - (to - from);
    for (Track& track : timeline.tracks) {
        const bool target = aimed.contains(track.id);
        if (target)
            clear_range(track, from, to, relink);
        if (target || takes_part(track))
            shift_track(track, to, change);
    }
    for (Placement& p : placements) {
        Track* track = timeline.track(p.track);
        track->clips.push_back(std::move(p.clip));
        sort_clips(*track);
    }
    tidy(timeline);
    return {};
}

Id track_on_top(Timeline& timeline, Frame from, Frame to) {
    // Upwards from the bottom, remembering the last track with something in the way: the one
    // after it is the lowest that covers everything.
    Id found;
    int videos = 0;
    std::size_t above = 0;
    for (std::size_t i = 0; i < timeline.tracks.size(); ++i) {
        const Track& track = timeline.tracks[i];
        if (track.kind != TrackKind::Video)
            continue;
        ++videos;
        above = i + 1;
        const bool busy = track.locked || std::ranges::any_of(track.clips, [=](const Clip& c) {
                              return c.start < to && c.end() > from;
                          });
        if (busy)
            found = Id{};
        else if (found.is_nil())
            found = track.id;
    }
    if (!found.is_nil())
        return found;
    Track track;
    track.id = Id::generate();
    track.kind = TrackKind::Video;
    track.name = std::format("Video {}", videos + 1);
    track.patched = false;
    found = track.id;
    timeline.tracks.insert(timeline.tracks.begin() + static_cast<std::ptrdiff_t>(above),
                           std::move(track));
    return found;
}

// ---- taking clips away -----------------------------------------------------------------------

Edited lift(Timeline& timeline, const std::vector<Id>& clips) {
    const auto places = find_all(timeline, clips);
    if (!places)
        return std::unexpected(places.error());
    const std::set<Id> gone(clips.begin(), clips.end());
    for (Track& track : timeline.tracks)
        std::erase_if(track.clips, [&](const Clip& c) { return gone.contains(c.id); });
    tidy(timeline);
    return {};
}

Edited ripple_delete(Timeline& timeline, const std::vector<Id>& clips) {
    const auto places = find_all(timeline, clips);
    if (!places)
        return std::unexpected(places.error());
    // The stretches of time they covered, joined where they touch. A picture and its sound are
    // one stretch, so the tracks close up once and not twice.
    std::vector<std::pair<Frame, Frame>> spans;
    for (const ClipPlace& p : *places)
        spans.emplace_back(p.clip->start, p.clip->end());
    std::ranges::sort(spans);
    std::vector<std::pair<Frame, Frame>> joined;
    for (const auto& span : spans) {
        if (!joined.empty() && span.first <= joined.back().second)
            joined.back().second = std::max(joined.back().second, span.second);
        else
            joined.push_back(span);
    }
    if (const auto r = lift(timeline, clips); !r)
        return r;
    std::set<Id> touched;
    for (const ClipPlace& p : *places)
        touched.insert(p.track->id);
    // From the right, so that closing one gap does not move the next one along.
    for (const auto& [from, to] : joined | std::views::reverse) {
        for (Track& track : timeline.tracks) {
            if (!touched.contains(track.id) && !takes_part(track))
                continue;
            shift_track(track, to, from - to);
        }
    }
    tidy(timeline);
    return {};
}

Edited close_gaps(Timeline& timeline) {
    std::vector<std::pair<Frame, Frame>> busy;
    for (const Track& track : timeline.tracks)
        if (takes_part(track))
            for (const Clip& c : track.clips)
                busy.emplace_back(c.start, c.end());
    std::ranges::sort(busy);
    std::vector<std::pair<Frame, Frame>> holes;
    Frame reached = 0;
    for (const auto& [from, to] : busy) {
        if (from > reached)
            holes.emplace_back(reached, from);
        reached = std::max(reached, to);
    }
    if (holes.empty())
        return std::unexpected("no gap is empty on every track");
    // From the right, so that closing one does not move the next one along.
    for (const auto& [from, to] : holes | std::views::reverse)
        for (Track& track : timeline.tracks)
            if (takes_part(track))
                shift_track(track, to, from - to);
    tidy(timeline);
    return {};
}

Edited extract(Timeline& timeline, Frame from, Frame to, bool closing) {
    if (to <= from)
        return std::unexpected("that range is empty");
    Relink relink;
    bool any = false;
    for (Track& track : timeline.tracks) {
        if (!takes_part(track))
            continue;
        any = true;
        clear_range(track, from, to, relink);
        if (closing)
            shift_track(track, to, from - to);
    }
    if (!any)
        return std::unexpected("every track is locked or has auto-select off");
    tidy(timeline);
    return {};
}

Edited close_gap(Timeline& timeline, const Id& id, Frame at) {
    Track* aimed = timeline.track(id);
    if (!aimed)
        return std::unexpected("there is no such track");
    if (aimed->locked)
        return refuse_locked(*aimed);
    const auto gap = gap_at(*aimed, at);
    if (!gap)
        return std::unexpected("there is no gap there");
    for (Track& track : timeline.tracks)
        if (&track == aimed || takes_part(track))
            shift_track(track, gap->second, gap->first - gap->second);
    tidy(timeline);
    return {};
}

// ---- moving ----------------------------------------------------------------------------------

Edited move_clips(Timeline& timeline, const std::vector<Id>& clips, Frame frames, int lanes,
                  TrackKind lane_kind, bool inserting) {
    const auto places = find_all(timeline, clips);
    if (!places)
        return std::unexpected(places.error());
    Frame first = kForever;
    for (const ClipPlace& p : *places)
        first = std::min(first, p.clip->start);
    frames = std::max(frames, -first);

    std::vector<Id> lane_ids;
    for (const Track& track : timeline.tracks)
        if (track.kind == lane_kind)
            lane_ids.push_back(track.id);
    const auto lane_of = [&](const Id& id) {
        return static_cast<int>(std::ranges::find(lane_ids, id) - lane_ids.begin());
    };
    // Held at the top and bottom track, all of them together, so a stack keeps its shape.
    for (const ClipPlace& p : *places) {
        if (p.track->kind != lane_kind)
            continue;
        const int lane = lane_of(p.track->id);
        lanes = std::clamp(lanes, -lane, static_cast<int>(lane_ids.size()) - 1 - lane);
    }

    std::vector<Placement> moved;
    Frame from = kForever;
    Frame to = 0;
    for (const ClipPlace& p : *places) {
        Placement place{p.track->id, *p.clip};
        if (p.track->kind == lane_kind)
            place.track = lane_ids[static_cast<std::size_t>(lane_of(p.track->id) + lanes)];
        place.clip.start += frames;
        from = std::min(from, place.clip.start);
        to = std::max(to, place.clip.end());
        moved.push_back(std::move(place));
    }
    for (const Placement& p : moved)
        if (const Track* track = timeline.track(p.track); track->locked)
            return refuse_locked(*track);
    const std::set<Id> gone(clips.begin(), clips.end());
    for (Track& track : timeline.tracks)
        std::erase_if(track.clips, [&](const Clip& c) { return gone.contains(c.id); });
    return inserting ? insert(timeline, from, to - from, std::move(moved))
                     : overwrite(timeline, std::move(moved));
}

Edited swap_clip(Timeline& timeline, const Id& id, int towards) {
    // Each linked partner changes places on its own track, so the sound goes with the picture.
    const auto places = find_all(timeline, with_links(timeline, {id}));
    if (!places)
        return std::unexpected(places.error());
    bool any = false;
    for (const ClipPlace& p : *places) {
        Clip* other = towards < 0 ? before(*p.track, *p.clip) : after(*p.track, *p.clip);
        if (!other)
            continue;
        Clip& left = towards < 0 ? *other : *p.clip;
        Clip& right = towards < 0 ? *p.clip : *other;
        const Frame start = left.start;
        const Frame gap = right.start - left.end();
        right.start = start;
        left.start = right.end() + gap;
        left.transition = {};
        right.transition = {};
        sort_clips(*p.track);
        any = true;
    }
    if (!any)
        return std::unexpected("there is no clip on that side to change places with");
    tidy(timeline);
    return {};
}

// ---- cutting ---------------------------------------------------------------------------------

Edited split(Timeline& timeline, Frame at, const std::vector<Id>& clips) {
    const std::set<Id> named(clips.begin(), clips.end());
    Relink relink;
    bool any = false;
    for (Track& track : timeline.tracks) {
        const Clip* clip = track.clip_at(at);
        if (!clip || clip->start == at)
            continue;
        if (named.empty() ? !takes_part(track) : !named.contains(clip->id))
            continue;
        if (track.locked)
            return refuse_locked(track);
        split_track(track, at, relink);
        any = true;
    }
    if (!any)
        return std::unexpected("there is nothing to cut at the playhead");
    tidy(timeline);
    return {};
}

bool through_edit(const Track& track, const Clip& clip) {
    for (const Clip& left : track.clips) {
        if (left.end() != clip.start)
            continue;
        return left.source == clip.source && left.generator == clip.generator &&
               left.settings == clip.settings && pace_at_end(left) == clip.speed &&
               !clip.transition.real() &&
               (!clip.is_media() ||
                std::abs(left.media_at(left.end()) -
                         (static_cast<double>(clip.source_in) + clip.source_sub)) < 1e-3);
    }
    return false;
}

Edited join(Timeline& timeline, Frame at, const std::vector<Id>& clips) {
    const std::set<Id> named(clips.begin(), clips.end());
    bool any = false;
    for (Track& track : timeline.tracks) {
        const auto right = std::ranges::find(track.clips, at, &Clip::start);
        if (right == track.clips.end() || right == track.clips.begin())
            continue;
        const auto left = std::prev(right);
        if (named.empty() ? !takes_part(track)
                          : !named.contains(left->id) && !named.contains(right->id))
            continue;
        if (track.locked)
            return refuse_locked(track);
        if (!through_edit(track, *right))
            continue;
        const Frame was = left->duration;
        left->duration += right->duration;
        left->fade_out = right->fade_out;
        for (SpeedPoint p : right->ramp) {
            p.at += was;
            left->ramp.push_back(p);
        }
        for (Marker m : right->markers) {
            m.at += was;
            left->markers.push_back(std::move(m));
        }
        track.clips.erase(right);
        any = true;
    }
    if (!any)
        return std::unexpected("there is no cut there that can be joined");
    tidy(timeline);
    return {};
}

// ---- trimming --------------------------------------------------------------------------------

Trimmed trim(Timeline& timeline, const std::vector<ClipEdge>& edges, Frame frames,
             const MediaLength& media) {
    std::vector<Id> ids;
    for (const ClipEdge& e : edges)
        ids.push_back(e.clip);
    const auto places = find_all(timeline, ids);
    if (!places)
        return std::unexpected(places.error());

    Frame low = -kForever;
    Frame high = kForever;
    for (std::size_t i = 0; i < edges.size(); ++i) {
        const auto& [track, clip] = (*places)[i];
        if (edges[i].edge == Edge::Head) {
            const Clip* left = before(*track, *clip);
            low = std::max({low, (left ? left->end() : 0) - clip->start,
                            -head_room(*clip, media)});
            high = std::min(high, clip->duration - 1);
        } else {
            const Clip* right = after(*track, *clip);
            low = std::max(low, 1 - clip->duration);
            high = std::min({high, right ? right->start - clip->end() : kForever,
                             tail_room(*clip, media)});
        }
    }
    frames = std::clamp(frames, low, std::max(low, high));
    for (std::size_t i = 0; i < edges.size(); ++i) {
        Clip& clip = *(*places)[i].clip;
        if (edges[i].edge == Edge::Head)
            clip = head_trimmed(clip, frames);
        else
            clip.duration += frames;
    }
    tidy(timeline);
    return frames;
}

Trimmed ripple_trim(Timeline& timeline, const std::vector<ClipEdge>& edges, Frame frames,
                    const MediaLength& media) {
    std::vector<Id> ids;
    for (const ClipEdge& e : edges)
        ids.push_back(e.clip);
    const auto places = find_all(timeline, ids);
    if (!places)
        return std::unexpected(places.error());

    Frame low = -kForever;
    Frame high = kForever;
    for (std::size_t i = 0; i < edges.size(); ++i) {
        const Clip& clip = *(*places)[i].clip;
        if (edges[i].edge == Edge::Head) {
            low = std::max(low, -head_room(clip, media));
            high = std::min(high, clip.duration - 1);
        } else {
            low = std::max(low, 1 - clip.duration);
            high = std::min(high, tail_room(clip, media));
        }
    }
    frames = std::clamp(frames, low, std::max(low, high));

    std::vector<Change> changes;
    for (std::size_t i = 0; i < edges.size(); ++i) {
        const auto& [track, clip] = (*places)[i];
        const bool head = edges[i].edge == Edge::Head;
        changes.push_back({track, clip->start, head ? clip->start : clip->end(),
                           head ? -frames : frames});
    }
    for (std::size_t i = 0; i < edges.size(); ++i) {
        Clip& clip = *(*places)[i].clip;
        if (edges[i].edge == Edge::Head) {
            // The clip keeps its place and what it opens on changes; the rest closes up.
            const Frame start = clip.start;
            clip = head_trimmed(clip, frames);
            clip.start = start;
        } else {
            clip.duration += frames;
        }
    }
    ripple(timeline, changes);
    tidy(timeline);
    return frames;
}

Trimmed roll(Timeline& timeline, const std::vector<Id>& incoming, Frame frames,
             const MediaLength& media) {
    const auto places = find_all(timeline, incoming);
    if (!places)
        return std::unexpected(places.error());
    Frame low = -kForever;
    Frame high = kForever;
    std::vector<Clip*> lefts;
    for (const auto& [track, clip] : *places) {
        Clip* left = before(*track, *clip);
        if (!left || left->end() != clip->start)
            return std::unexpected("a roll needs a clip on both sides of the cut");
        lefts.push_back(left);
        low = std::max({low, 1 - left->duration, -head_room(*clip, media)});
        high = std::min({high, clip->duration - 1, tail_room(*left, media)});
    }
    frames = std::clamp(frames, low, std::max(low, high));
    for (std::size_t i = 0; i < places->size(); ++i) {
        lefts[i]->duration += frames;
        *(*places)[i].clip = head_trimmed(*(*places)[i].clip, frames);
    }
    tidy(timeline);
    return frames;
}

Trimmed slip(Timeline& timeline, const std::vector<Id>& clips, Frame frames,
             const MediaLength& media) {
    const auto places = find_all(timeline, clips);
    if (!places)
        return std::unexpected(places.error());
    Frame low = -kForever;
    Frame high = kForever;
    for (const auto& [track, clip] : *places) {
        if (!clip->is_media())
            return std::unexpected(std::format("'{}' has no media to slip", clip->name));
        const Frame length = media ? media(*clip) : 0;
        const double opens = static_cast<double>(clip->source_in) + clip->source_sub;
        const double closes = clip->media_at(clip->end() - 1);
        low = std::max(low, static_cast<Frame>(std::ceil(-std::min(opens, closes) - 1e-6)));
        if (length > 0)
            high = std::min(high, static_cast<Frame>(std::floor(
                                      static_cast<double>(length - 1) - std::max(opens, closes) +
                                      1e-6)));
    }
    frames = std::clamp(frames, low, std::max(low, high));
    for (const auto& [track, clip] : *places)
        clip->source_in += frames;
    return frames;
}

Trimmed slide(Timeline& timeline, const std::vector<Id>& clips, Frame frames,
              const MediaLength& media) {
    const auto places = find_all(timeline, clips);
    if (!places)
        return std::unexpected(places.error());
    const std::set<Id> moving(clips.begin(), clips.end());
    struct Side {
        Clip* left = nullptr;
        Clip* right = nullptr;
    };
    std::vector<Side> sides;
    Frame low = -kForever;
    Frame high = kForever;
    for (const auto& [track, clip] : *places) {
        Side side{before(*track, *clip), after(*track, *clip)};
        // A neighbour that is moving too is not one to be trimmed.
        if (side.left && moving.contains(side.left->id))
            side.left = nullptr;
        else if (!side.left)
            low = std::max(low, -clip->start);
        if (side.right && moving.contains(side.right->id))
            side.right = nullptr;
        if (side.left) {
            const bool touching = side.left->end() == clip->start;
            low = std::max(low, touching ? 1 - side.left->duration
                                         : side.left->end() - clip->start);
            if (touching)
                high = std::min(high, tail_room(*side.left, media));
            else
                side.left = nullptr;
        }
        if (side.right) {
            const bool touching = clip->end() == side.right->start;
            high = std::min(high, touching ? side.right->duration - 1
                                           : side.right->start - clip->end());
            if (touching)
                low = std::max(low, -head_room(*side.right, media));
            else
                side.right = nullptr;
        }
        sides.push_back(side);
    }
    frames = std::clamp(frames, low, std::max(low, high));
    for (std::size_t i = 0; i < places->size(); ++i) {
        if (sides[i].left)
            sides[i].left->duration += frames;
        if (sides[i].right)
            *sides[i].right = head_trimmed(*sides[i].right, frames);
        (*places)[i].clip->start += frames;
    }
    tidy(timeline);
    return frames;
}

Trimmed trim_to(Timeline& timeline, Frame at, Edge edge, const MediaLength& media) {
    std::vector<ClipEdge> edges;
    Frame frames = 0;
    for (const Track& track : timeline.tracks) {
        if (!takes_part(track))
            continue;
        const Clip* clip = track.clip_at(at);
        if (!clip || (edge == Edge::Head && clip->start == at))
            continue;
        const Frame by = edge == Edge::Head ? at - clip->start : at - clip->end();
        // The cut nearest the playhead decides; a music bed that began a minute earlier does
        // not lose that minute.
        if (edges.empty() || std::abs(by) < std::abs(frames)) {
            edges.clear();
            frames = by;
        }
        if (by == frames)
            edges.push_back({clip->id, edge});
    }
    if (edges.empty())
        return std::unexpected("there is no clip under the playhead to trim");
    return ripple_trim(timeline, edges, frames, media);
}

// ---- speed -----------------------------------------------------------------------------------

Edited set_speed(Timeline& timeline, const std::vector<Id>& clips, double speed, bool rippling,
                 const MediaLength& media) {
    if (!std::isfinite(speed) || std::abs(speed) > 100.0)
        return std::unexpected("that is not a speed");
    const auto places = find_all(timeline, clips);
    if (!places)
        return std::unexpected(places.error());
    std::vector<Change> changes;
    for (const auto& [track, clip] : *places) {
        const Frame was = clip->duration;
        const Clip* next = after(*track, *clip);
        const Frame wall = next ? next->start : kForever;
        // What it shows now, as a stretch of the media, from the first frame to past the last.
        const double opens = static_cast<double>(clip->source_in) + clip->source_sub;
        const double closes = clip->media_at(clip->end());
        const double low = std::min(opens, clip->speed < 0.0 ? closes + 1.0 : closes);
        const double span = std::max(1.0, std::abs(closes - opens));
        const double factor = speed == 0.0 ? 0.0 : std::abs(speed);
        const Frame wanted =
            factor == 0.0 ? was
                          : std::max<Frame>(1, static_cast<Frame>(std::llround(span / factor)));
        const double first = speed < 0.0 ? low + span - 1.0 : low;
        clip->ramp.clear();
        clip->speed = speed;
        clip->source_in = static_cast<Frame>(std::floor(std::max(0.0, first) + 1e-6));
        clip->source_sub = 0.0;
        // Curves stretch with the picture they were drawn against.
        const double stretch = static_cast<double>(wanted) / static_cast<double>(was);
        for (auto& [name, channel] : clip->params)
            for (std::size_t i = 0; i < channel.keys.size(); ++i) {
                Frame at = static_cast<Frame>(
                    std::llround(static_cast<double>(channel.keys[i].at) * stretch));
                if (i > 0)
                    at = std::max(at, channel.keys[i - 1].at + 1);
                channel.keys[i].at = at;
            }
        clip->duration = 1;
        clip->duration = std::min(wanted, 1 + tail_room(*clip, media));
        if (!rippling)
            clip->duration = std::min(clip->duration, wall - clip->start);
        else
            changes.push_back({track, clip->start, clip->start + was, clip->duration - was});
    }
    ripple(timeline, changes);
    tidy(timeline);
    return {};
}

Edited set_ramp(Timeline& timeline, const Id& id, Frame at, double speed) {
    const auto places = find_all(timeline, {id});
    if (!places)
        return std::unexpected(places.error());
    if (!std::isfinite(speed) || std::abs(speed) > 100.0)
        return std::unexpected("that is not a speed");
    Clip& clip = *places->front().clip;
    if (!clip.covers(at))
        return std::unexpected("the playhead is not over that clip");
    const Frame into = at - clip.start;
    if (into == 0) {
        clip.speed = speed;
        return {};
    }
    const auto it = std::ranges::lower_bound(clip.ramp, into, {}, &SpeedPoint::at);
    if (it != clip.ramp.end() && it->at == into)
        it->speed = speed;
    else
        clip.ramp.insert(it, SpeedPoint{into, speed});
    return {};
}

Edited clear_ramp(Timeline& timeline, const Id& id, Frame at) {
    const auto places = find_all(timeline, {id});
    if (!places)
        return std::unexpected(places.error());
    Clip& clip = *places->front().clip;
    if (std::erase_if(clip.ramp, [&](const SpeedPoint& p) { return p.at == at - clip.start; }) == 0)
        return std::unexpected("there is no speed point there");
    return {};
}

Edited freeze(Timeline& timeline, const Id& id, Frame at) {
    const auto places = find_all(timeline, {id});
    if (!places)
        return std::unexpected(places.error());
    Clip& clip = *places->front().clip;
    if (!clip.covers(at))
        return std::unexpected("the playhead is not over that clip");
    clip.source_in = clip.source_at(at);
    clip.source_sub = 0.0;
    clip.speed = 0.0;
    clip.ramp.clear();
    return {};
}

// ---- finishing -------------------------------------------------------------------------------

void tidy(Timeline& timeline) {
    std::map<Id, int> linked;
    for (const Track& track : timeline.tracks)
        for (const Clip& c : track.clips)
            if (!c.link.is_nil())
                ++linked[c.link];
    for (Track& track : timeline.tracks) {
        for (std::size_t i = 0; i < track.clips.size(); ++i) {
            Clip& c = track.clips[i];
            if (!c.link.is_nil() && linked[c.link] < 2)
                c.link = Id{};
            c.fade_in = std::clamp<Frame>(c.fade_in, 0, c.duration);
            c.fade_out = std::clamp<Frame>(c.fade_out, 0, c.duration - c.fade_in);
            if (!c.transition.real())
                continue;
            if (i == 0 || track.clips[i - 1].end() != c.start)
                c.transition = {};
            else
                c.transition.duration =
                    std::min({c.transition.duration, c.duration, track.clips[i - 1].duration});
        }
    }
}

std::optional<TimelineCommand> timeline_change(const Timeline& before, const Timeline& after,
                                               std::string description) {
    std::vector<TimelineCommand> steps;
    for (const Track& was : before.tracks)
        if (!after.track(was.id))
            steps.push_back(RemoveTrack{was.id});
    for (std::size_t i = 0; i < after.tracks.size(); ++i) {
        const Track& now = after.tracks[i];
        const Track* was = before.track(now.id);
        if (!was) {
            steps.push_back(AddTrack{now, i});
            continue;
        }
        if (was->clips != now.clips)
            steps.push_back(SetTrackClips{now.id, now.clips});
    }
    if (steps.empty())
        return std::nullopt;
    return make_timeline_batch(std::move(steps), std::move(description));
}

} // namespace ldoc
