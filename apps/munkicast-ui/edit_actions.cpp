// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the Edit page's keys, menus and toolbar do. `edit.cpp` is the document, the transport
// and the older commands; this is the editor's hands.

#include "edit.hpp"
#include "preferences.hpp"

#include "assetcache.hpp"
#include "document.hpp"
#include "editconvert.hpp"
#include "media.hpp"

#include <QDateTime>
#include <QFileInfo>
#include <QGuiApplication>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <format>
#include <ranges>
#include <set>

namespace munkicast::ui {
namespace {

using ldoc::ClipEdge;
using ldoc::Edge;
using ldoc::Frame;
using ldoc::Id;
using ldoc::Timeline;
using ldoc::TrackKind;

/// "there is no such clip" is what the library says; the notice bar starts with a capital.
QString sentence(const std::string& text) {
    QString out = QString::fromStdString(text);
    if (!out.isEmpty())
        out[0] = out[0].toUpper();
    if (!out.endsWith(QLatin1Char('.')))
        out += QLatin1Char('.');
    return out;
}

bool contains(const std::vector<Id>& ids, const Id& id) {
    return std::ranges::find(ids, id) != ids.end();
}

/// The colours flags and markers come in, first the one a key gives.
constexpr std::uint32_t kFlagBlue = 0x3B7DD8;
constexpr std::uint32_t kMarkerBlue = 0x3B7DD8;

/// What the transition keys add, from Preferences.
QString usual_transition() { return preference("transitionKind").toString(); }

/// How far the jump keys go, in frames.
int usual_jump(double fps) {
    return std::max(1, int(std::lround(preference("jumpSeconds").toDouble() * fps)));
}

} // namespace

// ---- one edit at a time ----------------------------------------------------------------------

const Timeline* Edit::current() const {
    const ldoc::TimelineHistory* h = history();
    return h ? &h->document() : nullptr;
}

const Timeline* Edit::shown() const { return preview_ ? preview_.get() : current(); }

bool Edit::preview(const std::string& label, const Change& change) {
    const Timeline* t = current();
    if (!t)
        return false;
    auto next = std::make_shared<Timeline>(*t);
    const bool made = change(*next).has_value();
    if (made) {
        preview_ = std::move(next);
        preview_label_ = label;
    } else {
        preview_.reset();
    }
    inspected_stale_ = true;
    emit previewChanged();
    return made;
}

bool Edit::commitPreview() {
    const Timeline* t = current();
    if (!t || !preview_)
        return false;
    const auto change = ldoc::timeline_change(*t, *preview_, preview_label_);
    preview_.reset();
    inspected_stale_ = true;
    emit previewChanged();
    if (change)
        run(*change);
    return change.has_value();
}

void Edit::cancelPreview() {
    trimming_from_.reset();
    if (!preview_)
        return;
    preview_.reset();
    inspected_stale_ = true;
    emit previewChanged();
}

bool Edit::apply(const std::string& label, const Change& change, const QString& gesture) {
    const Timeline* t = current();
    if (!t)
        return false;
    cancelPreview();
    Timeline next = *t;
    if (const auto made = change(next); !made) {
        emit notice(sentence(made.error()));
        return false;
    }
    const auto command = ldoc::timeline_change(*t, next, label);
    if (!command)
        return false;
    run(*command, gesture);
    return true;
}

void Edit::settle() {
    prune();
    touched();
    emit playheadChanged();
    emit selectionChanged();
}

void Edit::prune() {
    const Timeline* t = current();
    const auto gone = [t](const Id& id) { return !t || !ldoc::track_of(*t, id); };
    std::erase_if(selection_, gone);
    std::erase_if(edges_, [&](const ClipEdge& e) { return gone(e.clip); });
    if (transition_ != Id{}) {
        const ldoc::Clip* clip = findClip(transition_);
        if (!clip || !clip->transition.real())
            transition_ = {};
    }
    if (gap_) {
        const ldoc::Track* track = t ? t->track(gap_->first) : nullptr;
        if (!track || !ldoc::gap_at(*track, gap_->second))
            gap_.reset();
    }
    syncPrimary();
}

void Edit::syncPrimary() {
    // The older commands work on one clip, and that is the first of the selection.
    selected_clip_ = selection_.empty() ? Id{} : selection_.front();
    const Timeline* t = current();
    const ldoc::Track* track = t ? ldoc::track_of(*t, selected_clip_) : nullptr;
    selected_track_ = track ? track->id : Id{};
}

double Edit::seconds(const QString& path) const {
    if (const auto it = seconds_.constFind(path); it != seconds_.constEnd())
        return *it;
    double length = 0.0;
    if (path.endsWith(QLatin1String(".mtime"))) {
        const auto inner = nested(path.toStdString());
        length = inner && inner->fps.hz() > 0.0
                     ? static_cast<double>(inner->duration()) / inner->fps.hz()
                     : 0.0;
        return length; // It can grow, so it is not remembered.
    }
    const Probe& probe = probed(path);
    // A still has a frame and no length of its own.
    if (probe.frames != 1)
        length = probe.duration;
    seconds_.insert(path, length);
    return length;
}

const Probe& Edit::probed(const QString& path) const {
    auto it = probes_.find(path);
    if (it != probes_.end())
        return *it;
    if (const Media* pool = media()) {
        if (const MediaProbe* known = pool->knownProbe(path)) {
            Probe p;
            p.size = QSize(known->width, known->height);
            p.codec = known->codec;
            p.audio_codec = known->audioCodec;
            p.duration = known->seconds;
            p.frames = Media::kindOf(path) == QLatin1String("still") ? 1 : 0;
            return *probes_.insert(path, std::move(p));
        }
    }
    return *probes_.insert(path, probe_asset(path));
}

ldoc::MediaLength Edit::mediaLength() const {
    const double rate = fps();
    return [this, rate](const ldoc::Clip& clip) -> Frame {
        const QString path = QString::fromStdString(clip.source);
        if (path.isEmpty())
            return 0;
        return static_cast<Frame>(seconds(path) * rate);
    };
}

const ldoc::Clip* Edit::findClip(const Id& id) const {
    const Timeline* t = current();
    const ldoc::Track* track = t ? ldoc::track_of(*t, id) : nullptr;
    return track ? track->clip(id) : nullptr;
}

bool Edit::isAudioClip(const Id& id) const {
    const Timeline* t = current();
    const ldoc::Track* track = t ? ldoc::track_of(*t, id) : nullptr;
    return track && track->kind == TrackKind::Audio;
}

// ---- modes -----------------------------------------------------------------------------------

void Edit::setTool(const QString& tool) {
    if (tool == tool_)
        return;
    tool_ = tool;
    emit modeChanged();
}

void Edit::setDynamicTrim(bool on) {
    if (on == dynamic_trim_)
        return;
    dynamic_trim_ = on;
    emit modeChanged();
}

void Edit::setSlideMode(bool on) {
    if (on == slide_mode_)
        return;
    slide_mode_ = on;
    emit modeChanged();
}

void Edit::setSnapping(bool on) {
    if (on == snapping_)
        return;
    snapping_ = on;
    emit modeChanged();
    if (preferences_)
        preferences_->set(QStringLiteral("snapping"), on);
}

void Edit::setLinkedSelection(bool on) {
    if (on == linked_selection_)
        return;
    linked_selection_ = on;
    emit modeChanged();
    if (preferences_)
        preferences_->set(QStringLiteral("linkedSelection"), on);
}

void Edit::setLooping(bool on) {
    if (on == looping_)
        return;
    looping_ = on;
    emit modeChanged();
}

void Edit::setViewer(const QString& viewer) {
    if (viewer == viewer_)
        return;
    viewer_ = viewer;
    emit modeChanged();
}

// ---- selection -------------------------------------------------------------------------------

QStringList Edit::selection() const {
    QStringList out;
    for (const Id& id : selection_)
        out.append(to_qt(id));
    return out;
}

bool Edit::isSelected(const Id& clip) const { return contains(selection_, clip); }

std::vector<Id> Edit::withLinked(const std::vector<Id>& clips) const {
    const Timeline* t = current();
    return t && linked_selection_ ? ldoc::with_links(*t, clips) : clips;
}

void Edit::setSelection(std::vector<Id> clips) {
    selection_ = std::move(clips);
    edges_.clear();
    gap_.reset();
    transition_ = {};
    syncPrimary();
    inspected_stale_ = true;
    emit selectionChanged();
}

void Edit::setEdges(std::vector<ClipEdge> edges) {
    selection_.clear();
    edges_ = std::move(edges);
    gap_.reset();
    transition_ = {};
    syncPrimary();
    inspected_stale_ = true;
    emit selectionChanged();
}

void Edit::setGap(const Id& track, Frame at) {
    selection_.clear();
    edges_.clear();
    gap_ = {track, at};
    transition_ = {};
    syncPrimary();
    inspected_stale_ = true;
    emit selectionChanged();
}

void Edit::selectTransition(const Id& clip) {
    selection_.clear();
    edges_.clear();
    gap_.reset();
    transition_ = clip;
    syncPrimary();
    inspected_stale_ = true;
    emit selectionChanged();
}

void Edit::selectNearestEdit() {
    const Timeline* t = current();
    if (!t)
        return;
    const Frame at = t->playhead;
    const ldoc::Clip* best = nullptr;
    Edge side = Edge::Head;
    Frame distance = 0;
    // Picture before sound, and the lowest of those: the cut an editor is looking at.
    for (const TrackKind kind : {TrackKind::Video, TrackKind::Audio}) {
        for (const ldoc::Track& track : t->tracks) {
            if (track.kind != kind || track.locked || !track.auto_select)
                continue;
            for (const ldoc::Clip& c : track.clips) {
                for (const Edge e : {Edge::Head, Edge::Tail}) {
                    const Frame d = std::abs((e == Edge::Head ? c.start : c.end()) - at);
                    if (!best || d < distance) {
                        best = &c;
                        side = e;
                        distance = d;
                    }
                }
            }
        }
        if (best)
            break;
    }
    if (!best) {
        emit notice(tr("There is no cut to select."));
        return;
    }
    const Frame cut = side == Edge::Head ? best->start : best->end();
    setEdges(edgesAt(*ldoc::track_of(*t, best->id), cut, true, true));
}

std::vector<ClipEdge> Edit::edgesAt(const ldoc::Track& track, Frame cut, bool outgoing,
                                    bool incoming_side) const {
    const Timeline* t = current();
    std::vector<ClipEdge> out;
    if (!t)
        return out;
    const auto wants = [this](const ldoc::Track& on) {
        return trim_side_ == QLatin1String("both") ||
               (trim_side_ == QLatin1String("audio")) == (on.kind == TrackKind::Audio);
    };
    std::set<Id> links;
    for (const ldoc::Clip& c : track.clips) {
        const bool tail = outgoing && c.end() == cut;
        const bool head = incoming_side && c.start == cut;
        if (!tail && !head)
            continue;
        out.push_back({c.id, tail ? Edge::Tail : Edge::Head});
        if (!c.link.is_nil())
            links.insert(c.link);
    }
    if (linked_selection_)
        for (const ldoc::Track& other : t->tracks) {
            if (other.id == track.id || other.locked)
                continue;
            for (const ldoc::Clip& c : other.clips)
                if (links.contains(c.link) &&
                    ((outgoing && c.end() == cut) || (incoming_side && c.start == cut)))
                    out.push_back({c.id, outgoing && c.end() == cut ? Edge::Tail : Edge::Head});
        }
    if (trim_side_ != QLatin1String("both")) {
        std::vector<ClipEdge> kept;
        for (const ClipEdge& e : out)
            if (wants(*ldoc::track_of(*t, e.clip)))
                kept.push_back(e);
        if (!kept.empty())
            return kept;
    }
    return out;
}

void Edit::cycleEdges() {
    const Timeline* t = current();
    if (!t || edges_.empty()) {
        selectNearestEdit();
        return;
    }
    // Both sides, then what comes in, then what goes out, and round again.
    const ldoc::Clip* clip = findClip(edges_.front().clip);
    const Frame cut = edges_.front().edge == Edge::Head ? clip->start : clip->end();
    const bool heads = std::ranges::any_of(edges_, [](auto& e) { return e.edge == Edge::Head; });
    const bool tails = std::ranges::any_of(edges_, [](auto& e) { return e.edge == Edge::Tail; });
    const ldoc::Track& track = *ldoc::track_of(*t, clip->id);
    auto next = heads && tails ? edgesAt(track, cut, false, true)
                : heads        ? edgesAt(track, cut, true, false)
                               : edgesAt(track, cut, true, true);
    if (next.empty())
        next = edgesAt(track, cut, true, true);
    setEdges(std::move(next));
}

// ---- trimming --------------------------------------------------------------------------------

ldoc::Edited Edit::moveEdges(Timeline& timeline, const std::vector<ClipEdge>& edges, Frame by,
                             bool rippling) const {
    // A cut picked on both sides rolls; anything picked on one side trims.
    std::vector<Id> rolls;
    std::vector<ClipEdge> singles;
    for (const ClipEdge& e : edges) {
        const ldoc::ClipPlace place = ldoc::find_clip(timeline, e.clip);
        if (!place.clip)
            return std::unexpected("there is no such clip");
        const Frame cut = e.edge == Edge::Head ? place.clip->start : place.clip->end();
        const bool both = std::ranges::any_of(edges, [&](const ClipEdge& other) {
            if (other.edge == e.edge)
                return false;
            const ldoc::Clip* partner = place.track->clip(other.clip);
            return partner &&
                   (other.edge == Edge::Head ? partner->start : partner->end()) == cut;
        });
        if (!both)
            singles.push_back(e);
        else if (e.edge == Edge::Head)
            rolls.push_back(e.clip);
    }
    const ldoc::MediaLength media = mediaLength();
    if (!rolls.empty()) {
        const auto went = ldoc::roll(timeline, rolls, by, media);
        if (!went)
            return std::unexpected(went.error());
        by = *went;
    }
    if (!singles.empty()) {
        const auto went = rippling ? ldoc::ripple_trim(timeline, singles, by, media)
                                   : ldoc::trim(timeline, singles, by, media);
        if (!went)
            return std::unexpected(went.error());
    }
    return {};
}

void Edit::nudge(Frame by) {
    const bool trimming = tool_ == QLatin1String("trim");
    if (!edges_.empty()) {
        apply("Trim", [&](Timeline& t) { return moveEdges(t, edges_, by, trimming); });
        return;
    }
    if (selection_.empty())
        return;
    if (!trimming) {
        apply("Nudge", [&](Timeline& t) {
            return ldoc::move_clips(t, selection_, by, 0, TrackKind::Video);
        });
        return;
    }
    apply(slide_mode_ ? "Slide" : "Slip", [&](Timeline& t) -> ldoc::Edited {
        const auto went = slide_mode_ ? ldoc::slide(t, selection_, by, mediaLength())
                                      : ldoc::slip(t, selection_, by, mediaLength());
        if (!went)
            return std::unexpected(went.error());
        return {};
    });
}

// ---- source edits ----------------------------------------------------------------------------

Id Edit::destination(const Timeline& t, TrackKind kind) const {
    for (const ldoc::Track& track : t.tracks)
        if (track.kind == kind && track.patched && !track.locked)
            return track.id;
    return {};
}

std::optional<Edit::Incoming> Edit::incoming() {
    const Timeline* t = current();
    if (!t) {
        emit notice(tr("Open a timeline first."));
        return std::nullopt;
    }
    if (source_path_.isEmpty()) {
        emit notice(tr("Open a file in the Source viewer first."));
        return std::nullopt;
    }
    Incoming in;
    in.path = source_path_;
    in.key = source_key_;
    const int frames = sourceFrames(source_path_);
    const Frame marked = source_out_ > source_in_ ? source_out_ : 0;
    in.in = source_in_;
    // A still or a title has no length to take, so it gets the one in Preferences.
    const auto still = static_cast<Frame>(preference("stillSeconds").toDouble() * fps());
    in.length = (marked ? marked : frames > 0 ? frames : still) - source_in_;
    const Probe& probe = probed(source_path_);
    const bool nested_timeline = source_path_.endsWith(QLatin1String(".mtime"));
    in.video = nested_timeline || !probe.size.isEmpty();
    in.audio = nested_timeline || !probe.audio_codec.isEmpty();
    in.at = t->in_point.value_or(t->playhead);
    // Three points make an edit, and the fourth is worked out: a range on the timeline decides
    // how much of the source is used, and an out point alone is where the source has to end.
    if (t->in_point && t->out_point && *t->out_point > *t->in_point) {
        in.ranged = true;
        in.range_out = *t->out_point;
        in.length = *t->out_point - *t->in_point;
        if (frames > 0)
            in.length = std::min<Frame>(in.length, frames - source_in_);
    } else if (!t->in_point && t->out_point) {
        in.at = std::max<Frame>(0, *t->out_point - in.length);
    }
    if (in.length <= 0) {
        emit notice(tr("That range is empty."));
        return std::nullopt;
    }
    return in;
}

ldoc::Clip Edit::clipOf(const QString& path, Frame at, Frame in, Frame length) const {
    ldoc::Clip clip;
    clip.id = Id::generate();
    clip.source = path.toStdString();
    clip.name = QFileInfo(path).fileName().toStdString();
    clip.start = at;
    clip.duration = length;
    clip.source_in = in;
    if (path.endsWith(QLatin1String(".mtime")))
        clip.generator = "timeline";
    else if (path.endsWith(QLatin1String(".manim")))
        clip.generator = "graphic";
    if (!clip.is_media())
        clip.name = QFileInfo(path).completeBaseName().toStdString();
    return clip;
}

std::vector<ldoc::Placement> Edit::place(const Incoming& what, const Id& video,
                                         const Id& audio) const {
    std::vector<ldoc::Placement> out;
    if (what.video && !video.is_nil())
        out.push_back({video, clipOf(what.path, what.at, what.in, what.length)});
    if (what.audio && !audio.is_nil())
        out.push_back({audio, clipOf(what.path, what.at, what.in, what.length)});
    const Media* pool = media();
    const ldoc::PoolClip* said = pool ? pool->said(what.key) : nullptr;
    if (said && !said->name.empty())
        for (ldoc::Placement& p : out)
            p.clip.name = said->name;
    if (said && !said->sound.empty() && what.audio && !audio.is_nil()) {
        // The sound recorded for it, from the moment this picture begins.
        ldoc::Clip& clip = out.back().clip;
        clip.source = pool->soundOf(what.key).toStdString();
        clip.source_in = what.in + static_cast<Frame>(std::lround(said->sound_offset * fps()));
        if (clip.source_in < 0) { // The recorder was started after the camera.
            clip.start -= clip.source_in;
            clip.duration += clip.source_in;
            clip.source_in = 0;
        }
        if (clip.duration <= 0)
            out.pop_back();
    }
    if (out.size() == 2)
        out[0].clip.link = out[1].clip.link = Id::generate();
    return out;
}

bool Edit::editSource(const QString& how) {
    const auto in = incoming();
    if (!in)
        return false;
    const Timeline& t = *current();
    const Id video = destination(t, TrackKind::Video);
    const Id audio = destination(t, TrackKind::Audio);
    Incoming what = *in;
    const std::string name = QFileInfo(what.path).fileName().toStdString();
    Frame land = what.at + what.length;
    const auto verb = [&](const char* text) { return std::format("{} '{}'", text, name); };
    const auto nothing = std::unexpected(
        std::string{"there is no destination track that is unlocked: choose one on the track "
                    "headers"});
    bool made = false;

    if (how == QLatin1String("insert")) {
        made = apply(verb("Insert"), [&](Timeline& n) -> ldoc::Edited {
            auto clips = place(what, video, audio);
            if (clips.empty())
                return nothing;
            return ldoc::insert(n, what.at, what.length, std::move(clips));
        });
    } else if (how == QLatin1String("overwrite")) {
        made = apply(verb("Overwrite"), [&](Timeline& n) -> ldoc::Edited {
            auto clips = place(what, video, audio);
            if (clips.empty())
                return nothing;
            return ldoc::overwrite(n, std::move(clips));
        });
    } else if (how == QLatin1String("append")) {
        made = apply(verb("Append"), [&](Timeline& n) -> ldoc::Edited {
            what.at = n.duration();
            what.length = in->length;
            land = what.at + what.length;
            auto clips = place(what, video, audio);
            if (clips.empty())
                return nothing;
            return ldoc::overwrite(n, std::move(clips));
        });
    } else if (how == QLatin1String("place-on-top")) {
        made = apply(verb("Place on top"), [&](Timeline& n) -> ldoc::Edited {
            const Id top = what.video
                               ? ldoc::track_on_top(n, what.at, what.at + what.length)
                               : Id{};
            // The sound goes under everything already sounding there, on a track of its own.
            const Id under = what.audio ? freeAudioTrack(n, what.at, what.at + what.length) : Id{};
            auto clips = place(what, top, under);
            if (clips.empty())
                return nothing;
            return ldoc::overwrite(n, std::move(clips));
        });
    } else if (how == QLatin1String("replace")) {
        made = apply(verb("Replace"), [&](Timeline& n) -> ldoc::Edited {
            // The frame in the Source viewer lands on the playhead's frame, unless a range
            // was marked, and then the marked frame is the clip's first.
            what.at = n.playhead - (source_position_ - what.in);
            auto clips = place(what, video, audio);
            if (clips.empty())
                return nothing;
            return ldoc::replace(n, n.playhead, std::move(clips), mediaLength());
        });
        land = t.playhead;
    } else if (how == QLatin1String("ripple-overwrite") || how == QLatin1String("fit-to-fill")) {
        // What is replaced: the marked range, or the clip under the playhead.
        Frame from = what.at;
        Frame to = what.range_out;
        if (!what.ranged) {
            const ldoc::Track* track = t.track(what.video ? video : audio);
            const ldoc::Clip* under = track ? track->clip_at(t.playhead) : nullptr;
            const auto gap = track ? ldoc::gap_at(*track, t.playhead) : std::nullopt;
            if (under) {
                from = under->start;
                to = under->end();
            } else if (gap && how == QLatin1String("fit-to-fill")) {
                from = gap->first;
                to = gap->second;
            } else {
                emit notice(tr("Mark a range on the timeline, or put the playhead over a clip."));
                return false;
            }
        }
        what.at = from;
        const Frame marked = source_out_ > source_in_ ? source_out_
                                                      : sourceFrames(source_path_);
        what.length = marked - source_in_;
        if (what.length <= 0) {
            emit notice(tr("That range is empty."));
            return false;
        }
        if (how == QLatin1String("fit-to-fill")) {
            // The whole of the marked source in exactly that space, at whatever speed it takes.
            const double speed =
                static_cast<double>(what.length) / static_cast<double>(to - from);
            what.length = to - from;
            made = apply(verb("Fit to fill"), [&](Timeline& n) -> ldoc::Edited {
                auto clips = place(what, video, audio);
                if (clips.empty())
                    return nothing;
                for (ldoc::Placement& p : clips)
                    p.clip.speed = speed;
                return ldoc::overwrite(n, std::move(clips));
            });
            land = to;
        } else {
            made = apply(verb("Ripple overwrite"), [&](Timeline& n) -> ldoc::Edited {
                auto clips = place(what, video, audio);
                if (clips.empty())
                    return nothing;
                return ldoc::ripple_overwrite(n, from, to, std::move(clips));
            });
            land = from + what.length;
        }
    }
    if (made) {
        // On to the end of what was just laid down, ready for the next.
        setPlayhead(static_cast<int>(land));
        if (current()->in_point || current()->out_point)
            clearRange();
    }
    return made;
}

Id Edit::freeAudioTrack(Timeline& t, Frame from, Frame to) const {
    int n = 0;
    for (const ldoc::Track& track : t.tracks) {
        if (track.kind != TrackKind::Audio)
            continue;
        ++n;
        if (!track.locked && std::ranges::none_of(track.clips, [=](const ldoc::Clip& c) {
                return c.start < to && c.end() > from;
            }))
            return track.id;
    }
    ldoc::Track track;
    track.id = Id::generate();
    track.kind = TrackKind::Audio;
    track.name = std::format("Audio {}", n + 1);
    track.patched = false;
    t.tracks.push_back(track);
    return track.id;
}

std::vector<ldoc::Placement> Edit::dragPlacements(Timeline& t, const Id& over, Frame at) const {
    Incoming what;
    what.path = drag_path_;
    what.key = drag_key_;
    what.in = drag_in_;
    what.length = drag_out_ - drag_in_;
    what.at = at;
    what.video = drag_video_;
    what.audio = drag_audio_;
    const ldoc::Track* track = t.track(over);
    if (!track)
        return {};
    // The track under the pointer takes its own half; the other half goes to the track of the
    // other kind with the same number, or to the last there is.
    const bool on_video = track->kind == TrackKind::Video;
    int number = 0;
    for (const ldoc::Track& k : t.tracks) {
        if (k.kind != track->kind)
            continue;
        ++number;
        if (k.id == over)
            break;
    }
    Id other;
    int n = 0;
    for (const ldoc::Track& k : t.tracks)
        if (k.kind != track->kind && ++n <= number && !k.locked)
            other = k.id;
    if (on_video ? !drag_video_ : !drag_audio_)
        return {};
    std::vector<ldoc::Placement> out =
        on_video ? place(what, over, other) : place(what, other, over);
    // Whatever was carried with it, one after another.
    for (const QString& key : drag_rest_)
        if (auto more = fromPool(key)) {
            what.at += what.length;
            more->at = what.at;
            what.length = more->length;
            std::ranges::move(on_video ? place(*more, over, other) : place(*more, other, over),
                              std::back_inserter(out));
        }
    return out;
}

void Edit::finishDrag() { cancelSourceDrag(); }

Id Edit::appendTrack(Timeline& t, TrackKind kind) const {
    const auto there = std::ranges::count(t.tracks, kind, &ldoc::Track::kind);
    return laneTrack(t, kind, static_cast<int>(there));
}

void Edit::setRange(int from, int to) {
    if (to > from)
        run(ldoc::SetTimelineRange{from, to}, QStringLiteral("timeline.range"));
}

// ---- tracks ----------------------------------------------------------------------------------

void Edit::changeTracks(const std::string& label,
                        const std::function<bool(ldoc::Track&, int)>& change,
                        const QString& gesture) {
    const Timeline* t = current();
    if (!t)
        return;
    std::vector<ldoc::TimelineCommand> steps;
    int video = 0;
    int audio = 0;
    for (const ldoc::Track& track : t->tracks) {
        const int number = track.kind == TrackKind::Audio ? ++audio : ++video;
        ldoc::Track next = track;
        if (change(next, number))
            steps.push_back(track_as_is(next));
    }
    if (steps.size() == 1)
        run(steps.front(), gesture);
    else if (!steps.empty())
        run(ldoc::make_timeline_batch(std::move(steps), label), gesture);
}

void Edit::setDestination(const QString& trackId) {
    const Id id = from_qt(trackId);
    const Timeline* t = current();
    const ldoc::Track* wanted = t ? t->track(id) : nullptr;
    if (!wanted)
        return;
    // One of each kind: turning one on turns the others of its kind off.
    const bool on = destination(*t, wanted->kind) != id;
    changeTracks("Destination", [&](ldoc::Track& track, int) {
        const bool patched = on && track.id == id;
        if (track.kind != wanted->kind || track.patched == patched)
            return false;
        track.patched = patched;
        return true;
    });
}

void Edit::setTrackNumber(const QString& verb, TrackKind kind, int number) {
    const Timeline* t = current();
    if (!t)
        return;
    int n = 0;
    for (const ldoc::Track& track : t->tracks) {
        if (track.kind != kind || ++n != number)
            continue;
        const QString id = to_qt(track.id);
        verb == QLatin1String("destination") ? setDestination(id) : toggleTrack(id, verb);
        return;
    }
}

void Edit::setTrackColor(const QString& trackId, int color) {
    changeTracks("Track colour", [&](ldoc::Track& track, int) {
        if (track.id != from_qt(trackId))
            return false;
        track.color = static_cast<std::uint32_t>(std::max(0, color));
        return true;
    });
}

void Edit::setTrackHeight(const QString& trackId, int height) {
    const Timeline* t = current();
    const ldoc::Track* track = t ? t->track(from_qt(trackId)) : nullptr;
    if (!track)
        return;
    ldoc::SetTrack edit = track_as_is(*track);
    edit.height = std::clamp(height, 24, 240);
    run(edit, QStringLiteral("track.height:%1").arg(trackId));
}

void Edit::setTrackHeights(const QString& kind, int height) {
    const bool audio = kind == QLatin1String("audio");
    changeTracks("Track heights", [&](ldoc::Track& track, int) {
        if ((track.kind == TrackKind::Audio) != audio)
            return false;
        track.height = std::clamp(height, 24, 240);
        return true;
    }, QStringLiteral("tracks.height"));
}

void Edit::insertTrack(const QString& kind, const QString& besideTrackId, bool above) {
    const Timeline* t = current();
    if (!t)
        return;
    const bool audio = kind == QLatin1String("audio");
    int n = 0;
    std::size_t at = t->tracks.size();
    for (std::size_t i = 0; i < t->tracks.size(); ++i) {
        const ldoc::Track& track = t->tracks[i];
        n += (track.kind == TrackKind::Audio) == audio;
        // Video counts up the screen and audio down it, so "above" is after one and before
        // the other.
        if (track.id == from_qt(besideTrackId))
            at = above != audio ? i + 1 : i;
    }
    ldoc::Track track;
    track.id = Id::generate();
    track.kind = audio ? TrackKind::Audio : TrackKind::Video;
    track.name = std::format("{} {}", audio ? "Audio" : "Video", n + 1);
    track.patched = false;
    run(ldoc::AddTrack{std::move(track), at});
}

void Edit::moveTrack(const QString& trackId, int by) {
    const Timeline* t = current();
    const Id id = from_qt(trackId);
    const ldoc::Track* moving = t ? t->track(id) : nullptr;
    if (!moving || by == 0)
        return;
    // Past the next track of the same kind, whatever lies between them in the file.
    const int step = by > 0 ? 1 : -1;
    const auto count = static_cast<int>(t->tracks.size());
    int at = 0;
    while (t->tracks[static_cast<std::size_t>(at)].id != id)
        ++at;
    for (int i = at + step; i >= 0 && i < count; i += step)
        if (t->tracks[static_cast<std::size_t>(i)].kind == moving->kind) {
            run(ldoc::MoveTrack{id, static_cast<std::size_t>(i)});
            return;
        }
}

void Edit::removeEmptyTracks() {
    const Timeline* t = current();
    if (!t)
        return;
    std::vector<ldoc::TimelineCommand> steps;
    // One of each kind stays, so there is still somewhere to put a clip.
    std::map<TrackKind, int> left;
    for (const ldoc::Track& track : t->tracks)
        ++left[track.kind];
    for (const ldoc::Track& track : t->tracks | std::views::reverse)
        if (track.clips.empty() && left[track.kind] > 1) {
            --left[track.kind];
            steps.push_back(ldoc::RemoveTrack{track.id});
        }
    if (!steps.empty())
        run(ldoc::make_timeline_batch(std::move(steps), "Delete empty tracks"));
}

// ---- transitions, speed, colour --------------------------------------------------------------

void Edit::addTransition(const QString& kind, const QString& only) {
    const Timeline* t = current();
    const auto parsed = ldoc::transition_kind_from_string(kind.toStdString());
    if (!t || !parsed)
        return;
    if (selection_.empty() && edges_.empty() && transition_.is_nil())
        selectNearestEdit();
    // Every end of every selected clip, or the cuts that are picked.
    std::vector<ClipEdge> ends = edges_;
    for (const Id& id : selection_) {
        ends.push_back({id, Edge::Head});
        ends.push_back({id, Edge::Tail});
    }
    if (!transition_.is_nil())
        ends.push_back({transition_, Edge::Head});
    const Frame length = std::max<Frame>(
        2, std::llround(preference("transitionSeconds").toDouble() * fps()));
    apply("Add transition", [&](Timeline& n) -> ldoc::Edited {
        bool any = false;
        for (const ClipEdge& e : ends) {
            const ldoc::ClipPlace place = ldoc::find_clip(n, e.clip);
            if (!place.clip || place.track->locked)
                continue;
            const bool audio = place.track->kind == TrackKind::Audio;
            if (!only.isEmpty() && audio != (only == QLatin1String("audio")))
                continue;
            const Frame cut = e.edge == Edge::Head ? place.clip->start : place.clip->end();
            ldoc::Clip* in = nullptr;
            ldoc::Clip* out = nullptr;
            for (ldoc::Clip& c : place.track->clips) {
                if (c.start == cut)
                    in = &c;
                if (c.end() == cut)
                    out = &c;
            }
            any = true;
            // Between two clips it is a transition; at a loose end it is a fade.
            if (in && out)
                in->transition = {audio ? ldoc::TransitionKind::CrossDissolve : *parsed,
                                  std::min({length, in->duration, out->duration}),
                                  ldoc::TransitionAlign::Centre};
            else if (in)
                in->fade_in = std::min(length, in->duration);
            else if (out)
                out->fade_out = std::min(length, out->duration);
        }
        if (!any)
            return std::unexpected("there is no cut there to put a transition on");
        return {};
    });
}

void Edit::setTransitionKind(const QString& kind) {
    const auto to = ldoc::transition_kind_from_string(kind.toStdString());
    if (!to || *to == ldoc::TransitionKind::Cut)
        return;
    editClips("Transition type", {transition_.is_nil() ? selected_clip_ : transition_},
              [&](ldoc::Clip& c) { c.transition.kind = *to; });
}

void Edit::setTransitionLength(int frames) {
    const Id id = transition_.is_nil() ? selected_clip_ : transition_;
    editClips("Transition length", {id}, [&](ldoc::Clip& c) {
        c.transition.duration = std::max(1, frames);
    }, QStringLiteral("transition.length:%1").arg(to_qt(id)));
}

void Edit::setTransitionAlign(const QString& align) {
    const auto how = ldoc::transition_align_from_string(align.toStdString());
    if (!how)
        return;
    editClips("Transition alignment", {transition_.is_nil() ? selected_clip_ : transition_},
              [&](ldoc::Clip& c) { c.transition.align = *how; });
}

void Edit::changeSpeed(double percent, bool ripple, bool reverse) {
    std::vector<Id> clips = selection_;
    if (clips.empty())
        if (const ldoc::Clip* clip = inspectedClip(TrackKind::Video))
            clips = withLinked({clip->id});
    const double speed = percent / 100.0 * (reverse ? -1.0 : 1.0);
    apply("Change speed", [&](Timeline& t) {
        return ldoc::set_speed(t, clips, speed, ripple, mediaLength());
    });
}

void Edit::resetSpeed() {
    std::vector<Id> clips = selection_;
    if (clips.empty())
        if (const ldoc::Clip* clip = inspectedClip(TrackKind::Video))
            clips = withLinked({clip->id});
    apply("Reset speed", [&](Timeline& t) -> ldoc::Edited {
        for (const Id& id : clips)
            if (const ldoc::ClipPlace place = ldoc::find_clip(t, id); place.clip)
                place.clip->ramp.clear();
        return ldoc::set_speed(t, clips, 1.0, false, mediaLength());
    });
}

void Edit::speedPoints(const std::string& label,
                       const std::function<ldoc::Edited(Timeline&, const Id&)>& change,
                       const QString& gesture) {
    const ldoc::Clip* clip = inspectedClip(TrackKind::Video);
    if (!clip)
        clip = inspectedClip(TrackKind::Audio);
    if (!clip)
        return;
    const Id picked = clip->id;
    apply(label, [&](Timeline& t) -> ldoc::Edited {
        // The sound with its picture, or the one runs away from the other.
        for (const Id& id : ldoc::with_links(t, {picked}))
            if (const auto r = change(t, id); !r)
                return r;
        return {};
    }, gesture);
}

void Edit::addSpeedPoint() {
    const Frame at = playhead();
    speedPoints("Add speed point", [&](Timeline& t, const Id& id) -> ldoc::Edited {
        const ldoc::Clip& c = *ldoc::find_clip(t, id).clip;
        if (!c.covers(at) || at == c.start)
            return std::unexpected("put the playhead inside the clip first");
        // At the speed it already runs there, so adding one changes nothing until it is set.
        double speed = c.speed;
        for (const ldoc::SpeedPoint& p : c.ramp)
            if (p.at <= at - c.start)
                speed = p.speed;
        return ldoc::set_ramp(t, id, at, speed);
    });
}

void Edit::setSpeedPoint(int frame, double percent) {
    speedPoints("Speed point", [&](Timeline& t, const Id& id) {
        return ldoc::set_ramp(t, id, frame, percent / 100.0);
    }, QStringLiteral("clip.ramp:%1").arg(frame));
}

void Edit::removeSpeedPoint(int frame) {
    speedPoints("Remove speed point", [&](Timeline& t, const Id& id) {
        return ldoc::clear_ramp(t, id, frame);
    });
}

void Edit::editClips(const std::string& label, const std::vector<Id>& clips,
                     const std::function<void(ldoc::Clip&)>& change, const QString& gesture) {
    if (clips.empty())
        return;
    apply(label, [&](Timeline& t) -> ldoc::Edited {
        for (const Id& id : clips) {
            const ldoc::ClipPlace place = ldoc::find_clip(t, id);
            if (!place.clip)
                continue;
            if (place.track->locked)
                return std::unexpected(
                    std::format("track '{}' is locked", place.track->name));
            change(*place.clip);
        }
        ldoc::tidy(t);
        return {};
    }, gesture);
}

void Edit::setClipColor(int color) {
    editClips("Clip colour", selection_, [&](ldoc::Clip& c) {
        c.color = static_cast<std::uint32_t>(std::max(0, color));
    });
}

void Edit::addFlag(int color) {
    editClips("Flag", selection_, [&](ldoc::Clip& c) {
        // The same colour again takes it off.
        const auto wanted = static_cast<std::uint32_t>(color);
        if (std::erase(c.flags, wanted) == 0)
            c.flags.push_back(wanted);
    });
}

void Edit::clearFlags() {
    editClips("Clear flags", selection_, [](ldoc::Clip& c) { c.flags.clear(); });
}

void Edit::renameClip(const QString& name) {
    if (!name.trimmed().isEmpty())
        editClips("Rename clip", selection_,
                  [&](ldoc::Clip& c) { c.name = name.trimmed().toStdString(); });
}

// ---- markers ---------------------------------------------------------------------------------

namespace {
QVariantMap marker_map(const ldoc::Marker& m, Frame at, const QString& clip) {
    return {{QStringLiteral("id"), to_qt(m.id)},
            {QStringLiteral("at"), static_cast<qlonglong>(at)},
            {QStringLiteral("name"), QString::fromStdString(m.name)},
            {QStringLiteral("note"), QString::fromStdString(m.note)},
            {QStringLiteral("color"), m.color},
            {QStringLiteral("duration"), static_cast<qlonglong>(m.duration)},
            {QStringLiteral("clip"), clip}};
}
} // namespace

QVariantList Edit::markers() const {
    const Timeline* t = current();
    if (!t)
        return {};
    QVariantList out;
    for (const ldoc::Marker& m : t->markers)
        out.append(marker_map(m, m.at, {}));
    for (const ldoc::Track& track : t->tracks)
        for (const ldoc::Clip& c : track.clips)
            for (const ldoc::Marker& m : c.markers)
                if (m.at < c.duration)
                    out.append(marker_map(m, c.start + m.at, QString::fromStdString(c.name)));
    std::ranges::stable_sort(out, {}, [](const QVariant& v) {
        return v.toMap().value(QStringLiteral("at")).toLongLong();
    });
    return out;
}

QVariantMap Edit::marker(const QString& id) const {
    for (const QVariant& v : markers())
        if (v.toMap().value(QStringLiteral("id")).toString() == id)
            return v.toMap();
    return {};
}

void Edit::changeMarker(const QString& id, const std::string& label,
                        const std::function<bool(ldoc::Marker&, const ldoc::Clip*)>& change,
                        const QString& gesture) {
    const Timeline* t = current();
    if (!t)
        return;
    const Id wanted = from_qt(id);
    for (const ldoc::Marker& m : t->markers) {
        if (m.id != wanted)
            continue;
        ldoc::Marker next = m;
        std::vector<ldoc::TimelineCommand> steps{ldoc::RemoveMarker{wanted}};
        if (change(next, nullptr))
            steps.push_back(ldoc::AddMarker{next});
        run(ldoc::make_timeline_batch(std::move(steps), label), gesture);
        return;
    }
    for (const ldoc::Track& track : t->tracks)
        for (const ldoc::Clip& c : track.clips)
            if (std::ranges::find(c.markers, wanted, &ldoc::Marker::id) != c.markers.end()) {
                editClips(label, {c.id}, [&](ldoc::Clip& clip) {
                    const auto it = std::ranges::find(clip.markers, wanted, &ldoc::Marker::id);
                    if (!change(*it, &clip))
                        clip.markers.erase(it);
                }, gesture);
                return;
            }
}

void Edit::setMarker(const QString& id, const QString& name, const QString& note, int color,
                     int duration) {
    changeMarker(id, "Modify marker", [&](ldoc::Marker& m, const ldoc::Clip*) {
        m.name = name.toStdString();
        m.note = note.toStdString();
        m.color = static_cast<std::uint32_t>(color);
        m.duration = std::max(0, duration);
        return true;
    });
}

void Edit::moveMarker(const QString& id, int frame) {
    changeMarker(id, "Move marker", [&](ldoc::Marker& m, const ldoc::Clip* clip) {
        m.at = std::max<Frame>(0, frame - (clip ? clip->start : 0));
        return true;
    }, QStringLiteral("marker.move:%1").arg(id));
}

void Edit::removeMarker(const QString& id) {
    changeMarker(id, "Delete marker", [](ldoc::Marker&, const ldoc::Clip*) { return false; });
}

void Edit::setMonitorVolume(double volume) {
    monitor_volume_ = std::clamp(volume, 0.0, 1.0);
    emit modeChanged();
}

void Edit::setMonitorMuted(bool on) {
    monitor_muted_ = on;
    emit modeChanged();
}

void Edit::setMarkerColor(int color) {
    marker_color_ = color;
    emit modeChanged();
}

void Edit::setFlagColor(int color) {
    flag_color_ = color;
    emit modeChanged();
}

bool Edit::insertHeld() const {
    const auto mods = QGuiApplication::keyboardModifiers();
    return mods & Qt::ControlModifier && mods & Qt::ShiftModifier;
}

void Edit::addMarkerAtPlayhead() {
    const Timeline* t = current();
    if (!t)
        return;
    ldoc::Marker m;
    m.id = Id::generate();
    m.color = static_cast<std::uint32_t>(marker_color_);
    m.name = std::format("Marker {}", markers().size() + 1);
    // On the picture if a picture is picked, so it goes where the picture goes.
    if (const ldoc::Clip* clip = findClip(selected_clip_); clip && clip->covers(t->playhead)) {
        m.at = t->playhead - clip->start;
        if (std::ranges::find(clip->markers, m.at, &ldoc::Marker::at) == clip->markers.end()) {
            editClips("Add marker", {clip->id}, [&](ldoc::Clip& c) {
                c.markers.push_back(m);
                std::ranges::sort(c.markers, {}, &ldoc::Marker::at);
            });
            return;
        }
    }
    for (const ldoc::Marker& there : t->markers)
        if (there.at == t->playhead) {
            // A second press on the same frame means the marker, not another on top of it.
            emit dialogRequested(QStringLiteral("marker"), to_qt(there.id));
            return;
        }
    m.at = t->playhead;
    run(ldoc::AddMarker{std::move(m)});
}

QVariantList Edit::editIndex() const {
    const Timeline* t = current();
    if (!t)
        return {};
    struct Row {
        Frame start;
        QVariantMap map;
    };
    std::vector<Row> rows;
    int video = 0;
    int audio = 0;
    for (const ldoc::Track& track : t->tracks) {
        const bool sound = track.kind == TrackKind::Audio;
        const int n = sound ? ++audio : ++video;
        for (const ldoc::Clip& c : track.clips)
            rows.push_back({c.start,
                            {{QStringLiteral("id"), to_qt(c.id)},
                             {QStringLiteral("trackId"), to_qt(track.id)},
                             {QStringLiteral("name"), QString::fromStdString(c.name)},
                             {QStringLiteral("track"),
                              QStringLiteral("%1%2").arg(sound ? QLatin1Char('A')
                                                               : QLatin1Char('V'))
                                  .arg(n)},
                             {QStringLiteral("start"), static_cast<int>(c.start)},
                             {QStringLiteral("startCode"), timecode(static_cast<int>(c.start))},
                             {QStringLiteral("endCode"), timecode(static_cast<int>(c.end()))},
                             {QStringLiteral("sourceCode"),
                              durationCode(static_cast<int>(c.source_in))},
                             {QStringLiteral("lengthCode"),
                              durationCode(static_cast<int>(c.duration))}}});
    }
    std::ranges::stable_sort(rows, {}, &Row::start);
    QVariantList out;
    for (const Row& r : rows)
        out.append(r.map);
    return out;
}

// ---- copy and paste --------------------------------------------------------------------------

QString Edit::clipboardSummary() const {
    return copied_.empty() ? QString{} : tr("%n clip(s)", nullptr, int(copied_.size()));
}

void Edit::copySelection() {
    const Timeline* t = current();
    if (!t || selection_.empty())
        return;
    copied_.clear();
    int video = 0;
    int audio = 0;
    for (const ldoc::Track& track : t->tracks) {
        const int lane = track.kind == TrackKind::Audio ? audio++ : video++;
        for (const ldoc::Clip& c : track.clips)
            if (isSelected(c.id))
                copied_.push_back({track.kind, lane, c});
    }
    emit clipboardChanged();
}

std::vector<ldoc::Placement> Edit::pasted(Timeline& t, Frame at) const {
    Frame first = std::numeric_limits<Frame>::max();
    for (const Copied& c : copied_)
        first = std::min(first, c.clip.start);
    std::map<Id, Id> links;
    std::vector<ldoc::Placement> out;
    for (const Copied& c : copied_) {
        ldoc::Clip clip = c.clip;
        clip.id = Id::generate();
        clip.start = at + c.clip.start - first;
        clip.transition = {};
        for (ldoc::Marker& m : clip.markers)
            m.id = Id::generate();
        for (ldoc::Effect& e : clip.effects)
            e.id = Id::generate();
        if (!clip.link.is_nil())
            clip.link = links.try_emplace(clip.link, Id::generate()).first->second;
        out.push_back({laneTrack(t, c.kind, c.lane), std::move(clip)});
    }
    return out;
}

Id Edit::laneTrack(Timeline& t, TrackKind kind, int lane) const {
    int n = 0;
    std::size_t after = kind == TrackKind::Video ? 0 : t.tracks.size();
    for (std::size_t i = 0; i < t.tracks.size(); ++i)
        if (t.tracks[i].kind == kind) {
            if (n++ == lane)
                return t.tracks[i].id;
            after = i + 1;
        }
    Id made;
    for (; n <= lane; ++n) {
        ldoc::Track track;
        track.id = made = Id::generate();
        track.kind = kind;
        track.name = std::format("{} {}", kind == TrackKind::Audio ? "Audio" : "Video", n + 1);
        track.patched = false;
        t.tracks.insert(t.tracks.begin() + static_cast<std::ptrdiff_t>(after++), track);
    }
    return made;
}

void Edit::paste(bool inserting) {
    const Timeline* t = current();
    if (!t || copied_.empty())
        return;
    const Frame at = t->in_point.value_or(t->playhead);
    Frame end = at;
    std::vector<Id> made;
    if (apply(inserting ? "Paste insert" : "Paste", [&](Timeline& n) -> ldoc::Edited {
            auto clips = pasted(n, at);
            for (const ldoc::Placement& p : clips) {
                end = std::max(end, p.clip.end());
                made.push_back(p.clip.id);
            }
            return inserting ? ldoc::insert(n, at, end - at, std::move(clips))
                             : ldoc::overwrite(n, std::move(clips));
        })) {
        setSelection(std::move(made));
        setPlayhead(static_cast<int>(end));
    }
}

void Edit::pasteAttributes(const QStringList& what) {
    if (copied_.empty() || selection_.empty())
        return;
    const auto wants = [&](const char* name) { return what.contains(QLatin1String(name)); };
    const auto from = [&](TrackKind kind) -> const ldoc::Clip* {
        const auto it = std::ranges::find(copied_, kind, &Copied::kind);
        return it == copied_.end() ? nullptr : &it->clip;
    };
    apply("Paste attributes", [&](Timeline& t) -> ldoc::Edited {
        for (const Id& id : selection_) {
            const ldoc::ClipPlace place = ldoc::find_clip(t, id);
            const ldoc::Clip* source = place.clip ? from(place.track->kind) : nullptr;
            if (!source)
                continue;
            ldoc::Clip& c = *place.clip;
            const auto take = [&](std::initializer_list<const char*> names) {
                for (const char* name : names) {
                    c.params.erase(name);
                    if (const auto it = source->params.find(name); it != source->params.end())
                        c.params.insert(*it);
                }
            };
            if (wants("transform")) {
                take({"zoom_x", "zoom_y", "pos_x", "pos_y", "rotation", "anchor_x", "anchor_y"});
                c.flip_x = source->flip_x;
                c.flip_y = source->flip_y;
            }
            if (wants("crop"))
                take({"crop_left", "crop_right", "crop_top", "crop_bottom", "crop_soft"});
            if (wants("composite")) {
                take({"opacity"});
                c.blend = source->blend;
            }
            if (wants("volume")) {
                take({"volume"});
                c.gain_db = source->gain_db;
            }
            if (wants("pan"))
                take({"pan"});
            if (wants("fades")) {
                c.fade_in = source->fade_in;
                c.fade_out = source->fade_out;
            }
            if (wants("effects")) {
                c.effects = source->effects;
                for (ldoc::Effect& e : c.effects)
                    e.id = Id::generate();
            }
        }
        ldoc::tidy(t);
        return {};
    });
}

// ---- compound clips --------------------------------------------------------------------------

std::shared_ptr<const Timeline> Edit::nested(const std::string& path) const {
    // One that is open is read from memory, unsaved edits and all, so a compound clip shows
    // what its tab shows.
    for (const auto& [id, file] : files_)
        if (file == path)
            if (const ldoc::TimelineHistory* h =
                    const_cast<ldoc::Workbench&>(bench_).timeline(id))
                return std::make_shared<const Timeline>(h->document());
    std::error_code ec;
    const auto stamp = static_cast<std::uint64_t>(
        std::filesystem::last_write_time(path, ec).time_since_epoch().count());
    if (ec)
        return nullptr;
    auto& [when, held] = nested_[path];
    if (held && when == stamp)
        return held;
    held = readTimeline(path);
    when = stamp;
    return held;
}

void Edit::compoundSelection(const QString& name) {
    const Timeline* t = current();
    if (!t || selection_.empty() || dir_.empty()) {
        emit notice(tr("Select the clips to make into a compound clip."));
        return;
    }
    Timeline inner;
    inner.id = Id::generate();
    inner.fps = t->fps;
    inner.width = t->width;
    inner.height = t->height;
    inner.name = name.trimmed().isEmpty()
                     ? std::format("Compound Clip {}", timelines().size() + 1)
                     : name.trimmed().toStdString();
    Frame first = std::numeric_limits<Frame>::max();
    Frame last = 0;
    Id video;
    Id audio;
    for (const ldoc::Track& track : t->tracks)
        for (const ldoc::Clip& c : track.clips)
            if (isSelected(c.id)) {
                first = std::min(first, c.start);
                last = std::max(last, c.end());
            }
    for (const ldoc::Track& track : t->tracks) {
        ldoc::Track lane;
        lane.id = Id::generate();
        lane.kind = track.kind;
        for (ldoc::Clip c : track.clips)
            if (isSelected(c.id)) {
                c.start -= first;
                lane.clips.push_back(std::move(c));
            }
        if (lane.clips.empty())
            continue;
        Id& lowest = track.kind == TrackKind::Audio ? audio : video;
        if (lowest.is_nil())
            lowest = track.id;
        const auto n = std::ranges::count(inner.tracks, track.kind, &ldoc::Track::kind) + 1;
        lane.name =
            std::format("{} {}", track.kind == TrackKind::Audio ? "Audio" : "Video", n);
        inner.tracks.push_back(std::move(lane));
    }
    ldoc::tidy(inner);
    const std::filesystem::path file = fileFor(inner.name);
    files_[inner.id] = file;
    const bool saved = write(inner);
    files_.erase(inner.id); // Not open, only made.
    if (!saved)
        return;
    std::vector<Id> made;
    apply("Compound clip", [&](Timeline& n) -> ldoc::Edited {
        if (const auto r = ldoc::lift(n, selection_); !r)
            return r;
        std::vector<ldoc::Placement> clips;
        for (const Id& track : {video, audio})
            if (!track.is_nil())
                clips.push_back(
                    {track, clipOf(QString::fromStdString(file.string()), first, 0,
                                   last - first)});
        if (clips.size() == 2)
            clips[0].clip.link = clips[1].clip.link = Id::generate();
        for (const auto& p : clips)
            made.push_back(p.clip.id);
        return ldoc::overwrite(n, std::move(clips));
    });
    setSelection(std::move(made));
    emit listChanged();
}

void Edit::decompose() {
    const Timeline* t = current();
    if (!t)
        return;
    std::vector<Id> clips;
    for (const Id& id : selection_)
        if (const ldoc::Clip* c = findClip(id); c && c->generator == "timeline")
            clips.push_back(id);
    if (clips.empty()) {
        emit notice(tr("Select a compound clip to take apart."));
        return;
    }
    std::vector<Id> made;
    apply("Decompose in place", [&](Timeline& n) -> ldoc::Edited {
        std::map<Id, Id> links;
        for (const Id& id : clips) {
            const ldoc::ClipPlace place = ldoc::find_clip(n, id);
            const ldoc::Clip outer = *place.clip;
            const TrackKind kind = place.track->kind;
            const auto inner = nested(outer.source);
            if (!inner)
                return std::unexpected("that compound clip's timeline cannot be read");
            int base = 0;
            for (const ldoc::Track& track : n.tracks) {
                if (track.id == place.track->id)
                    break;
                base += track.kind == kind;
            }
            if (const auto r = ldoc::lift(n, {id}); !r)
                return r;
            int lane = 0;
            std::vector<ldoc::Placement> back;
            for (const ldoc::Track& track : inner->tracks) {
                if (track.kind != kind)
                    continue;
                for (ldoc::Clip c : track.clips) {
                    // Only the part the compound clip was showing.
                    const Frame from = outer.source_in;
                    const Frame to = outer.source_in + outer.duration;
                    if (c.end() <= from || c.start >= to)
                        continue;
                    if (c.start < from)
                        c = ldoc::head_trimmed(std::move(c), from - c.start);
                    c.duration = std::min(c.duration, to - c.start);
                    c.start += outer.start - from;
                    c.id = Id::generate();
                    if (!c.link.is_nil())
                        c.link = links.try_emplace(c.link, Id::generate()).first->second;
                    made.push_back(c.id);
                    back.push_back({laneTrack(n, kind, base + lane), std::move(c)});
                }
                ++lane;
            }
            if (!back.empty())
                if (const auto r = ldoc::overwrite(n, std::move(back)); !r)
                    return r;
        }
        return {};
    });
    setSelection(std::move(made));
}

void Edit::openInTimeline() {
    for (const Id& id : selection_)
        if (const ldoc::Clip* c = findClip(id); c && c->generator == "timeline") {
            openTimeline(QString::fromStdString(c->source));
            return;
        }
}

// ---- moving about ----------------------------------------------------------------------------

bool Edit::goToTimecode(const QString& text) {
    const Timeline* t = current();
    if (!t)
        return false;
    QString digits = text.trimmed();
    const bool relative = digits.startsWith(QLatin1Char('+')) || digits.startsWith(QLatin1Char('-'));
    const int sign = digits.startsWith(QLatin1Char('-')) ? -1 : 1;
    if (relative)
        digits.remove(0, 1);
    digits.replace(QLatin1Char('.'), QLatin1Char(':')).replace(QLatin1Char(';'), QLatin1Char(':'));
    QStringList parts = digits.split(QLatin1Char(':'));
    // Typed without separators it is read from the right, two digits at a time: 1005 is ten
    // seconds and five frames.
    if (parts.size() == 1 && digits.size() > 2) {
        parts.clear();
        while (!digits.isEmpty()) {
            parts.prepend(digits.right(2));
            digits.chop(2);
        }
    }
    if (parts.size() > 4)
        return false;
    const auto per = static_cast<Frame>(fps() + 0.5);
    const Frame units[] = {1, per, per * 60, per * 3600};
    Frame frames = 0;
    for (qsizetype i = 0; i < parts.size(); ++i) {
        bool ok = false;
        const int value = parts[parts.size() - 1 - i].toInt(&ok);
        if (!ok || value < 0)
            return false;
        frames += value * units[i];
    }
    pause();
    if (relative)
        setPlayhead(static_cast<int>(t->playhead + sign * frames));
    else
        // Below the first timecode it can only have meant from the start.
        setPlayhead(static_cast<int>(frames >= t->first_timecode ? frames - t->first_timecode
                                                                 : frames));
    emit viewRequested(QStringLiteral("reveal"));
    return true;
}

void Edit::jump(bool forward, const std::vector<Frame>& stops) {
    const Timeline* t = current();
    if (!t)
        return;
    std::optional<Frame> best;
    for (const Frame at : stops)
        if (forward ? at > t->playhead && (!best || at < *best)
                    : at < t->playhead && (!best || at > *best))
            best = at;
    if (!best)
        return;
    pause();
    setPlayhead(static_cast<int>(*best));
    emit viewRequested(QStringLiteral("reveal"));
}

void Edit::playRange(Frame from, Frame to) {
    if (to <= from)
        return;
    pause();
    setPlayhead(static_cast<int>(std::max<Frame>(0, from)));
    play_range_ = {std::max<Frame>(0, from), to};
    setRate(1.0);
}

// ---- tabs ------------------------------------------------------------------------------------

QVariantList Edit::tabs() const {
    QVariantList out;
    for (const Id& id : tabs_) {
        const auto file = files_.find(id);
        const ldoc::TimelineHistory* h = const_cast<ldoc::Workbench&>(bench_).timeline(id);
        if (file == files_.end() || !h)
            continue;
        out.append(QVariantMap{
            {QStringLiteral("path"), QString::fromStdString(file->second.string())},
            {QStringLiteral("name"), QString::fromStdString(h->document().name)},
            {QStringLiteral("current"), id == open_}});
    }
    return out;
}

void Edit::closeTab(const QString& path) {
    const std::filesystem::path file{path.toStdString()};
    Id id;
    for (const auto& [known, at] : files_)
        if (at == file)
            id = known;
    if (id.is_nil())
        return;
    // Its history stays on the workbench, so opening it again carries on where it was.
    std::erase(tabs_, id);
    if (id == open_) {
        if (tabs_.empty())
            closeTimeline();
        else
            openTimeline(QString::fromStdString(files_.at(tabs_.back()).string()));
    }
    emit listChanged();
}

void Edit::renameTimeline(const QString& name) {
    if (!name.trimmed().isEmpty() && current()) {
        run(ldoc::SetTimelineName{name.trimmed().toStdString()});
        emit listChanged();
    }
}

void Edit::duplicateTimeline(const QString& path) {
    const auto original = nested(path.toStdString());
    if (!original)
        return;
    Timeline copy = *original;
    copy.id = Id::generate();
    copy.name += " copy";
    const std::filesystem::path file = fileFor(copy.name);
    files_[copy.id] = file;
    const bool saved = write(copy);
    files_.erase(copy.id);
    if (saved)
        emit listChanged();
}

QVariantMap Edit::timelineFacts(const QString& path) const {
    const std::filesystem::path file{path.toStdString()};
    const QString stem = QString::fromStdString(file.stem().string());
    const auto self = nested(file.string());
    QStringList users;
    for (const QVariant& row : timelines()) {
        const QVariantMap other = row.toMap();
        const std::filesystem::path at{other.value(QStringLiteral("id")).toString().toStdString()};
        const auto timeline = at == file ? nullptr : nested(at.string());
        if (timeline && std::ranges::any_of(timeline->tracks, [&](const ldoc::Track& t) {
                return std::ranges::any_of(t.clips, [&](const ldoc::Clip& c) {
                    return std::filesystem::path{c.source} == file;
                });
            }))
            users << other.value(QStringLiteral("name")).toString();
    }
    return {{QStringLiteral("name"), self ? QString::fromStdString(self->name) : stem},
            {QStringLiteral("file"), stem},
            {QStringLiteral("usedIn"), users}};
}

bool Edit::deleteTimeline(const QString& path) {
    const std::filesystem::path file{path.toStdString()};
    const auto known = std::ranges::find_if(files_, [&](const auto& f) { return f.second == file; });
    const Id id = known == files_.end() ? Id{} : known->first;
    const QString name = timelineFacts(path).value(QStringLiteral("name")).toString();
    // Written first, so that the one in the Trash is the one that was on screen.
    if (ldoc::TimelineHistory* h = bench_.timeline(id); h && h->dirty() && write(h->document()))
        h->note_saved();
    if (!QFile::moveToTrash(path)) {
        emit notice(tr("“%1” could not be moved to the Trash, so it was kept.").arg(name));
        return false;
    }
    if (!id.is_nil()) {
        closeTab(path);
        bench_.close_timeline(id);
        files_.erase(id);
    }
    nested_.erase(file.string());
    pool_timeline_.clear();
    touched(); // Another timeline may have had it inside.
    emit listChanged();
    emit notice(tr("“%1” is in the Trash.").arg(name));
    return true;
}

// ---- the keys --------------------------------------------------------------------------------

bool Edit::canPerform(const QString& action) const {
    if (!current())
        return false;
    static const QSet<QString> clips{
        "cut", "copy", "lift", "ripple-delete", "ripple-cut", "enable", "link", "compound",
        "decompose", "open-in-timeline", "swap-left", "swap-right", "clip-up", "clip-down",
        "duplicate", "flag", "deselect", "mark-selection", "fade-in", "fade-out"};
    if (action == QLatin1String("paste") || action == QLatin1String("paste-insert"))
        return !copied_.empty();
    if (action == QLatin1String("paste-attributes"))
        return !copied_.empty() && !selection_.empty();
    if (action == QLatin1String("lift") || action == QLatin1String("ripple-delete"))
        return !selection_.empty() || gap_ || !transition_.is_nil() ||
               (current()->in_point && current()->out_point);
    if (action == QLatin1String("undo"))
        return canUndo();
    if (action == QLatin1String("redo"))
        return canRedo();
    return !clips.contains(action) || !selection_.empty();
}

bool Edit::perform(const QString& action) {
    emit performed(action);
    using Do = void (*)(Edit&);
    static const QHash<QString, Do> table{
        {"undo", [](Edit& e) { e.undo(); }},
        {"redo", [](Edit& e) { e.redo(); }},
        // --- tools
        {"select-mode", [](Edit& e) { e.setTool(QStringLiteral("select")); }},
        {"trim-mode", [](Edit& e) { e.setTool(QStringLiteral("trim")); }},
        {"blade-mode", [](Edit& e) { e.setTool(QStringLiteral("blade")); }},
        {"range-mode", [](Edit& e) { e.setTool(QStringLiteral("range")); }},
        {"dynamic-trim", [](Edit& e) { e.setDynamicTrim(!e.dynamic_trim_); }},
        {"slip-slide", [](Edit& e) { e.setSlideMode(!e.slide_mode_); }},
        {"snapping", [](Edit& e) { e.setSnapping(!e.snapping_); }},
        {"linked-selection", [](Edit& e) { e.setLinkedSelection(!e.linked_selection_); }},
        // --- source edits
        {"insert", [](Edit& e) { e.editSource(QStringLiteral("insert")); }},
        {"overwrite", [](Edit& e) { e.editSource(QStringLiteral("overwrite")); }},
        {"replace", [](Edit& e) { e.editSource(QStringLiteral("replace")); }},
        {"place-on-top", [](Edit& e) { e.editSource(QStringLiteral("place-on-top")); }},
        {"ripple-overwrite", [](Edit& e) { e.editSource(QStringLiteral("ripple-overwrite")); }},
        {"fit-to-fill", [](Edit& e) { e.editSource(QStringLiteral("fit-to-fill")); }},
        {"append", [](Edit& e) { e.editSource(QStringLiteral("append")); }},
        // --- cutting
        {"razor", [](Edit& e) { e.razorAtPlayhead(); }},
        {"split",
         [](Edit& e) {
             const auto clips = e.selection_;
             e.apply("Split clip",
                     [&](Timeline& t) { return ldoc::split(t, t.playhead, clips); });
         }},
        {"join",
         [](Edit& e) {
             e.apply("Join clips", [&](Timeline& t) -> ldoc::Edited {
                 // At the picked cut, or at the one nearest the playhead.
                 Frame at = t.playhead;
                 if (!e.edges_.empty()) {
                     const ldoc::Clip* c = e.findClip(e.edges_.front().clip);
                     at = e.edges_.front().edge == Edge::Head ? c->start : c->end();
                 } else if (const auto points = ldoc::edit_points(t); !points.empty()) {
                     at = *std::ranges::min_element(
                         points, {}, [&](Frame p) { return std::abs(p - t.playhead); });
                 }
                 return ldoc::join(t, at);
             });
         }},
        {"lift",
         [](Edit& e) {
             if (!e.transition_.is_nil())
                 e.editClips("Delete transition", {e.transition_},
                             [](ldoc::Clip& c) { c.transition = {}; });
             else if (!e.selection_.empty())
                 e.removeSelectedClip();
             else if (const Timeline* t = e.current(); t->in_point && t->out_point)
                 e.apply("Lift range", [](Timeline& n) {
                     return ldoc::extract(n, *n.in_point, *n.out_point, false);
                 });
         }},
        {"ripple-delete",
         [](Edit& e) {
             if (!e.transition_.is_nil())
                 e.editClips("Delete transition", {e.transition_},
                             [](ldoc::Clip& c) { c.transition = {}; });
             else if (e.gap_)
                 e.apply("Close gap", [&](Timeline& n) {
                     return ldoc::close_gap(n, e.gap_->first, e.gap_->second);
                 });
             else if (!e.selection_.empty())
                 e.rippleDeleteSelectedClip();
             else if (const Timeline* t = e.current(); t->in_point && t->out_point) {
                 const Frame from = *t->in_point;
                 if (e.apply("Extract range", [](Timeline& n) {
                         return ldoc::extract(n, *n.in_point, *n.out_point, true);
                     })) {
                     e.clearRange();
                     e.setPlayhead(static_cast<int>(from));
                 }
             }
         }},
        {"close-gaps",
         [](Edit& e) {
             e.apply("Close gaps", [](Timeline& t) { return ldoc::close_gaps(t); });
         }},
        // --- clipboard
        {"cut",
         [](Edit& e) {
             e.copySelection();
             e.removeSelectedClip();
         }},
        {"ripple-cut",
         [](Edit& e) {
             e.copySelection();
             e.rippleDeleteSelectedClip();
         }},
        {"copy", [](Edit& e) { e.copySelection(); }},
        {"paste", [](Edit& e) { e.paste(false); }},
        {"paste-insert", [](Edit& e) { e.paste(true); }},
        {"paste-attributes",
         [](Edit& e) {
             if (e.canPerform(QStringLiteral("paste-attributes")))
                 emit e.dialogRequested(QStringLiteral("attributes"), {});
         }},
        {"duplicate",
         [](Edit& e) {
             const auto held = e.copied_;
             e.copySelection();
             e.paste(false);
             e.copied_ = held;
             emit e.clipboardChanged();
         }},
        // --- selection
        {"select-all",
         [](Edit& e) {
             std::vector<Id> all;
             for (const ldoc::Track& track : e.current()->tracks)
                 if (!track.locked)
                     for (const ldoc::Clip& c : track.clips)
                         all.push_back(c.id);
             e.setSelection(std::move(all));
         }},
        {"deselect", [](Edit& e) { e.setSelection({}); }},
        {"select-edit", [](Edit& e) { e.selectNearestEdit(); }},
        {"select-clip", [](Edit& e) { e.selectNearestClip(); }},
        {"edit-type", [](Edit& e) { e.cycleEdges(); }},
        {"edit-side",
         [](Edit& e) {
             e.trim_side_ = e.trim_side_ == QLatin1String("both")    ? QStringLiteral("video")
                            : e.trim_side_ == QLatin1String("video") ? QStringLiteral("audio")
                                                                     : QStringLiteral("both");
             emit e.modeChanged();
             if (!e.edges_.empty())
                 e.selectNearestEdit();
         }},
        {"select-forward", [](Edit& e) { e.selectFrom(true, false); }},
        {"select-forward-all", [](Edit& e) { e.selectFrom(true, true); }},
        {"select-backward", [](Edit& e) { e.selectFrom(false, false); }},
        {"select-backward-all", [](Edit& e) { e.selectFrom(false, true); }},
        {"link",
         [](Edit& e) {
             const Timeline& t = *e.current();
             const auto clips = ldoc::with_links(t, e.selection_);
             const Id first = clips.empty() ? Id{} : e.findClip(clips.front())->link;
             const bool linked = !first.is_nil() && std::ranges::all_of(clips, [&](const Id& id) {
                 return e.findClip(id)->link == first;
             });
             const Id link = linked ? Id{} : Id::generate();
             e.editClips(linked ? "Unlink clips" : "Link clips", clips,
                         [&](ldoc::Clip& c) { c.link = link; });
         }},
        // --- clips
        {"enable",
         [](Edit& e) {
             const bool any = std::ranges::any_of(
                 e.selection_, [&](const Id& id) { return e.findClip(id)->enabled; });
             e.editClips(any ? "Disable clip" : "Enable clip", e.selection_,
                         [&](ldoc::Clip& c) { c.enabled = !any; });
         }},
        {"swap-left", [](Edit& e) { e.swapSelected(-1); }},
        {"swap-right", [](Edit& e) { e.swapSelected(1); }},
        {"clip-up", [](Edit& e) { e.moveLanes(1); }},
        {"clip-down", [](Edit& e) { e.moveLanes(-1); }},
        {"flag", [](Edit& e) { e.addFlag(e.flag_color_); }},
        {"clear-flags", [](Edit& e) { e.clearFlags(); }},
        {"compound", [](Edit& e) { emit e.dialogRequested(QStringLiteral("compound"), {}); }},
        {"decompose", [](Edit& e) { e.decompose(); }},
        {"open-in-timeline", [](Edit& e) { e.openInTimeline(); }},
        {"rename", [](Edit& e) { emit e.dialogRequested(QStringLiteral("rename"), {}); }},
        {"change-speed", [](Edit& e) { emit e.dialogRequested(QStringLiteral("speed"), {}); }},
        {"speed-point", [](Edit& e) { e.addSpeedPoint(); }},
        {"clear-speed-points", [](Edit& e) { e.resetSpeed(); }},
        {"freeze",
         [](Edit& e) {
             if (const ldoc::Clip* clip = e.inspectedClip(TrackKind::Video)) {
                 const Id id = clip->id;
                 e.apply("Freeze frame",
                         [&](Timeline& t) { return ldoc::freeze(t, id, t.playhead); });
             }
         }},
        {"fade-in", [](Edit& e) { e.fadeToPlayhead(true); }},
        {"fade-out", [](Edit& e) { e.fadeToPlayhead(false); }},
        {"volume-up", [](Edit& e) { e.stepVolume(1.0); }},
        {"volume-down", [](Edit& e) { e.stepVolume(-1.0); }},
        // --- transitions
        {"transition", [](Edit& e) { e.addTransition(usual_transition()); }},
        {"transition-video",
         [](Edit& e) { e.addTransition(usual_transition(), QStringLiteral("video")); }},
        {"transition-audio",
         [](Edit& e) { e.addTransition(usual_transition(), QStringLiteral("audio")); }},
        // --- trimming
        {"nudge-left", [](Edit& e) { e.nudge(-1); }},
        {"nudge-right", [](Edit& e) { e.nudge(1); }},
        {"nudge-left-more", [](Edit& e) { e.nudge(-5); }},
        {"nudge-right-more", [](Edit& e) { e.nudge(5); }},
        {"trim-start", [](Edit& e) { e.trimTo(Edge::Head); }},
        {"trim-end", [](Edit& e) { e.trimTo(Edge::Tail); }},
        {"extend-edit",
         [](Edit& e) {
             if (e.edges_.empty())
                 e.selectNearestEdit();
             if (e.edges_.empty())
                 return;
             const ldoc::Clip* c = e.findClip(e.edges_.front().clip);
             const Frame cut = e.edges_.front().edge == Edge::Head ? c->start : c->end();
             e.apply("Extend edit", [&](Timeline& t) {
                 return e.moveEdges(t, e.edges_, t.playhead - cut,
                                    e.tool_ == QLatin1String("trim"));
             });
         }},
        // --- marks
        {"mark-in",
         [](Edit& e) {
             e.viewer_ == QLatin1String("source") ? e.setSourceIn(int(e.source_position_))
                                                  : e.setInPoint();
         }},
        {"mark-out",
         [](Edit& e) {
             e.viewer_ == QLatin1String("source") ? e.setSourceOut(int(e.source_position_) + 1)
                                                  : e.setOutPoint();
         }},
        {"clear-in",
         [](Edit& e) {
             if (e.viewer_ == QLatin1String("source"))
                 e.setSourceIn(0);
             else
                 e.run(ldoc::SetTimelineRange{std::nullopt, e.current()->out_point});
         }},
        {"clear-out",
         [](Edit& e) {
             if (e.viewer_ == QLatin1String("source"))
                 e.clearSourceOut();
             else
                 e.run(ldoc::SetTimelineRange{e.current()->in_point, std::nullopt});
         }},
        {"clear-range",
         [](Edit& e) {
             e.viewer_ == QLatin1String("source") ? e.clearSourceRange() : e.clearRange();
         }},
        {"mark-clip",
         [](Edit& e) {
             if (const ldoc::Clip* c = e.inspectedClip(TrackKind::Video))
                 e.run(ldoc::SetTimelineRange{c->start, c->end()});
             else if (const ldoc::Clip* a = e.inspectedClip(TrackKind::Audio))
                 e.run(ldoc::SetTimelineRange{a->start, a->end()});
         }},
        {"mark-selection",
         [](Edit& e) {
             if (const auto span = e.selectedSpan())
                 e.run(ldoc::SetTimelineRange{span->first, span->second});
         }},
        {"go-in",
         [](Edit& e) {
             if (e.viewer_ == QLatin1String("source"))
                 emit e.sourceRequested(QStringLiteral("go-in"));
             else if (e.current()->in_point) {
                 e.pause();
                 e.setPlayhead(static_cast<int>(*e.current()->in_point));
             }
         }},
        {"go-out",
         [](Edit& e) {
             if (e.viewer_ == QLatin1String("source"))
                 emit e.sourceRequested(QStringLiteral("go-out"));
             else if (e.current()->out_point) {
                 e.pause();
                 e.setPlayhead(static_cast<int>(*e.current()->out_point) - 1);
             }
         }},
        {"marker", [](Edit& e) { e.addMarkerAtPlayhead(); }},
        {"modify-marker",
         [](Edit& e) {
             if (const QString id = e.markerNear(); !id.isEmpty())
                 emit e.dialogRequested(QStringLiteral("marker"), id);
         }},
        {"delete-marker",
         [](Edit& e) {
             if (const QString id = e.markerNear(); !id.isEmpty())
                 e.removeMarker(id);
         }},
        // --- transport
        {"reverse", [](Edit& e) { e.drive(QStringLiteral("reverse"), &Edit::reverse); }},
        {"stop", [](Edit& e) { e.drive(QStringLiteral("stop"), &Edit::pause); }},
        {"forward", [](Edit& e) { e.drive(QStringLiteral("forward"), &Edit::forward); }},
        {"play", [](Edit& e) { e.drive(QStringLiteral("toggle"), &Edit::togglePlay); }},
        {"fast-reverse",
         [](Edit& e) {
             for (int i = 0; i < 2; ++i)
                 e.drive(QStringLiteral("reverse"), &Edit::reverse);
         }},
        {"fast-forward",
         [](Edit& e) {
             for (int i = 0; i < 2; ++i)
                 e.drive(QStringLiteral("forward"), &Edit::forward);
         }},
        {"play-around",
         [](Edit& e) {
             const auto side =
                 static_cast<Frame>(preference("playAroundSeconds").toDouble() * e.fps());
             const Frame at = e.playhead();
             e.playRange(at - side, at + side);
         }},
        {"play-in-out",
         [](Edit& e) {
             const Timeline& t = *e.current();
             e.playRange(t.in_point.value_or(0), t.out_point.value_or(t.duration()));
         }},
        {"loop", [](Edit& e) { e.setLooping(!e.looping_); }},
        {"step-left", [](Edit& e) { e.stepOrAsk(-1); }},
        {"step-right", [](Edit& e) { e.stepOrAsk(1); }},
        {"second-left", [](Edit& e) { e.stepOrAsk(-usual_jump(e.fps())); }},
        {"second-right", [](Edit& e) { e.stepOrAsk(usual_jump(e.fps())); }},
        {"previous-edit",
         [](Edit& e) {
             e.stepEdit(false);
             emit e.viewRequested(QStringLiteral("reveal"));
         }},
        {"next-edit",
         [](Edit& e) {
             e.stepEdit(true);
             emit e.viewRequested(QStringLiteral("reveal"));
         }},
        {"clip-first",
         [](Edit& e) {
             if (const ldoc::Clip* c = e.inspectedClip(TrackKind::Video)) {
                 e.pause();
                 e.setPlayhead(static_cast<int>(c->start));
             }
         }},
        {"clip-last",
         [](Edit& e) {
             if (const ldoc::Clip* c = e.inspectedClip(TrackKind::Video)) {
                 e.pause();
                 e.setPlayhead(static_cast<int>(c->end() - 1));
             }
         }},
        {"previous-marker", [](Edit& e) { e.jump(false, e.markerStops()); }},
        {"next-marker", [](Edit& e) { e.jump(true, e.markerStops()); }},
        {"previous-key", [](Edit& e) { e.jump(false, e.keyStops()); }},
        {"next-key", [](Edit& e) { e.jump(true, e.keyStops()); }},
        {"previous-gap", [](Edit& e) { e.jump(false, e.gapStops()); }},
        {"next-gap", [](Edit& e) { e.jump(true, e.gapStops()); }},
        {"start",
         [](Edit& e) {
             if (e.viewer_ == QLatin1String("source"))
                 emit e.sourceRequested(QStringLiteral("start"));
             else {
                 e.goToStart();
                 emit e.viewRequested(QStringLiteral("reveal"));
             }
         }},
        {"end",
         [](Edit& e) {
             if (e.viewer_ == QLatin1String("source"))
                 emit e.sourceRequested(QStringLiteral("end"));
             else {
                 e.goToEnd();
                 emit e.viewRequested(QStringLiteral("reveal"));
             }
         }},
        {"match-frame", [](Edit& e) { e.matchFrame(); }},
        // --- the view
        {"zoom-in", [](Edit& e) { emit e.viewRequested(QStringLiteral("zoom-in")); }},
        {"zoom-out", [](Edit& e) { emit e.viewRequested(QStringLiteral("zoom-out")); }},
        {"zoom-fit", [](Edit& e) { emit e.viewRequested(QStringLiteral("zoom-fit")); }},
        {"viewer-toggle", [](Edit& e) { emit e.viewRequested(QStringLiteral("viewer-toggle")); }},
        {"full-screen", [](Edit& e) { emit e.viewRequested(QStringLiteral("full-screen")); }},
        // --- tracks and timelines
        {"add-video-track", [](Edit& e) { e.addTrack(QStringLiteral("video")); }},
        {"add-audio-track", [](Edit& e) { e.addTrack(QStringLiteral("audio")); }},
        {"delete-empty-tracks", [](Edit& e) { e.removeEmptyTracks(); }},
        {"deliver", [](Edit& e) { emit e.dialogRequested(QStringLiteral("deliver"), {}); }},
    };

    // "video-destination-3", "lock-2" and their kind: a verb and a track's number.
    const qsizetype dash = action.lastIndexOf(QLatin1Char('-'));
    bool numbered = false;
    const int number = action.mid(dash + 1).toInt(&numbered);
    const Do found = numbered ? nullptr : table.value(action);
    if (!numbered && !found)
        return false;
    // A clip can be looked through and marked before there is anywhere to put it.
    if (!current() && !(viewer_ == QLatin1String("source") && (drivesSource(action) || action == QLatin1String("viewer-toggle")))) {
        emit notice(tr("Open a timeline first."));
        return true;
    }
    if (found) {
        found(*this);
        return true;
    }
    const QString verb = action.left(dash);
    if (verb == QLatin1String("video-destination"))
        setTrackNumber(QStringLiteral("destination"), TrackKind::Video, number);
    else if (verb == QLatin1String("audio-destination"))
        setTrackNumber(QStringLiteral("destination"), TrackKind::Audio, number);
    else if (verb == QLatin1String("lock"))
        setTrackNumber(QStringLiteral("locked"), TrackKind::Video, number);
    else if (verb == QLatin1String("auto-select"))
        setTrackNumber(QStringLiteral("autoSelect"), TrackKind::Video, number);
    else
        return false;
    return true;
}

void Edit::drive(const QString& source, void (Edit::*otherwise)()) {
    if (viewer_ == QLatin1String("source"))
        emit sourceRequested(source);
    else
        (this->*otherwise)();
}

void Edit::stepOrAsk(int frames) {
    if (viewer_ == QLatin1String("source"))
        emit sourceRequested(QStringLiteral("step:%1").arg(frames));
    else
        step(frames);
}

std::vector<Id> Edit::targets(TrackKind kind) const {
    std::vector<Id> out;
    if (const Timeline* t = current())
        for (const ldoc::Track& track : t->tracks)
            if (track.kind == kind && !track.locked && track.auto_select)
                out.push_back(track.id);
    return out;
}

void Edit::selectNearestClip() {
    const Timeline* t = current();
    const ldoc::Clip* best = nullptr;
    Frame distance = 0;
    for (const TrackKind kind : {TrackKind::Video, TrackKind::Audio}) {
        for (const Id& id : targets(kind))
            for (const ldoc::Clip& c : t->track(id)->clips) {
                const Frame d = c.covers(t->playhead) ? 0
                                : c.start > t->playhead ? c.start - t->playhead
                                                        : t->playhead - c.end() + 1;
                if (!best || d < distance) {
                    best = &c;
                    distance = d;
                }
            }
        if (best)
            break;
    }
    if (best)
        setSelection(withLinked({best->id}));
}

void Edit::selectFrom(bool forward, bool all) {
    const Timeline* t = current();
    // On the tracks that have something selected, or with nothing selected the destination.
    std::set<Id> lanes;
    for (const Id& id : selection_)
        lanes.insert(ldoc::track_of(*t, id)->id);
    if (lanes.empty())
        lanes = {destination(*t, TrackKind::Video), destination(*t, TrackKind::Audio)};
    std::vector<Id> out;
    for (const ldoc::Track& track : t->tracks) {
        if (track.locked || (!all && !lanes.contains(track.id)))
            continue;
        for (const ldoc::Clip& c : track.clips)
            if (forward ? c.end() > t->playhead : c.start <= t->playhead)
                out.push_back(c.id);
    }
    setSelection(std::move(out));
}

void Edit::swapSelected(int towards) {
    if (selected_clip_.is_nil())
        return;
    apply(towards < 0 ? "Swap clips towards left" : "Swap clips towards right",
          [&](Timeline& t) { return ldoc::swap_clip(t, selected_clip_, towards); });
}

void Edit::moveLanes(int up) {
    if (selection_.empty())
        return;
    const bool audio = isAudioClip(selection_.front());
    apply(up > 0 ? "Move clips up" : "Move clips down", [&](Timeline& t) {
        // Up is a higher video track and a lower-numbered audio one.
        return ldoc::move_clips(t, selection_, 0, audio ? -up : up,
                                audio ? TrackKind::Audio : TrackKind::Video);
    });
}

void Edit::trimTo(Edge edge) {
    const Timeline* t = current();
    const Frame at = t->playhead;
    Frame went = 0;
    if (apply(edge == Edge::Head ? "Trim start" : "Trim end", [&](Timeline& n) -> ldoc::Edited {
            const auto r = ldoc::trim_to(n, at, edge, mediaLength());
            if (!r)
                return std::unexpected(r.error());
            went = *r;
            return {};
        }) &&
        edge == Edge::Head)
        // The same picture is still under it.
        setPlayhead(static_cast<int>(at - went));
}

void Edit::fadeToPlayhead(bool head) {
    const Frame at = playhead();
    editClips(head ? "Fade in to playhead" : "Fade out from playhead", selection_,
              [&](ldoc::Clip& c) {
                  if (!c.covers(at))
                      return;
                  (head ? c.fade_in : c.fade_out) = head ? at - c.start : c.end() - at;
              });
}

void Edit::stepVolume(double db) {
    std::vector<Id> clips;
    for (const Id& id : selection_)
        if (isAudioClip(id))
            clips.push_back(id);
    editClips("Clip volume", clips, [&](ldoc::Clip& c) {
        ldoc::Channel& volume = c.params["volume"];
        volume.constant = std::clamp(volume.constant + db, -100.0, 30.0);
        for (ldoc::Keyframe& k : volume.keys)
            k.value = std::clamp(k.value + db, -100.0, 30.0);
        if (volume.keys.empty() && volume.constant == 0.0)
            c.params.erase("volume");
    });
}

std::optional<std::pair<Frame, Frame>> Edit::selectedSpan() const {
    std::optional<std::pair<Frame, Frame>> span;
    for (const Id& id : selection_) {
        const ldoc::Clip* c = findClip(id);
        if (!span)
            span = {c->start, c->end()};
        span->first = std::min(span->first, c->start);
        span->second = std::max(span->second, c->end());
    }
    return span;
}

QString Edit::markerNear() const {
    QString best;
    Frame distance = 0;
    for (const QVariant& v : markers()) {
        const QVariantMap m = v.toMap();
        const Frame d = std::abs(m.value(QStringLiteral("at")).toLongLong() - playhead());
        // One a second away is another place, not the one being pointed at.
        if (d <= static_cast<Frame>(fps()) && (best.isEmpty() || d < distance)) {
            best = m.value(QStringLiteral("id")).toString();
            distance = d;
        }
    }
    return best;
}

std::vector<Frame> Edit::markerStops() const {
    std::vector<Frame> out;
    for (const QVariant& v : markers())
        out.push_back(v.toMap().value(QStringLiteral("at")).toLongLong());
    return out;
}

std::vector<Frame> Edit::keyStops() const {
    std::vector<Frame> out;
    for (const TrackKind kind : {TrackKind::Video, TrackKind::Audio})
        if (const ldoc::Clip* c = inspectedClip(kind))
            for (const auto& [name, channel] : c->params)
                for (const ldoc::Keyframe& k : channel.keys)
                    if (k.at >= 0 && k.at < c->duration)
                        out.push_back(c->start + k.at);
    return out;
}

std::vector<Frame> Edit::gapStops() const {
    std::vector<Frame> out;
    const Timeline* t = current();
    for (const Id& id : targets(TrackKind::Video)) {
        Frame at = 0;
        for (const ldoc::Clip& c : t->track(id)->clips) {
            if (c.start > at)
                out.push_back(at);
            at = c.end();
        }
    }
    return out;
}

void Edit::matchFrame() {
    if (viewer_ == QLatin1String("source")) {
        // The other way about: find this source where it is used, showing this frame.
        const Timeline* t = current();
        for (const ldoc::Track& track : t->tracks)
            for (const ldoc::Clip& c : track.clips)
                if (c.source == source_path_.toStdString())
                    for (Frame at = c.start; at < c.end(); ++at)
                        if (c.source_at(at) == source_position_) {
                            setPlayhead(static_cast<int>(at));
                            emit viewRequested(QStringLiteral("reveal"));
                            return;
                        }
        return;
    }
    const ldoc::Clip* clip = inspectedClip(TrackKind::Video);
    if (!clip)
        clip = inspectedClip(TrackKind::Audio);
    if (!clip || clip->source.empty())
        return;
    const Frame at = clip->source_at(playhead());
    openSource(QString::fromStdString(clip->source));
    emit sourceRequested(QStringLiteral("seek:%1").arg(at));
}

} // namespace munkicast::ui
