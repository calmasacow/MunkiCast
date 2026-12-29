// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Where the Edit page and the media pool meet: a clip of the pool's as something to be cut in,
// and what the timelines have to say about the pool's files.

#include "edit.hpp"
#include "preferences.hpp"

#include "assetcache.hpp"
#include "clipart.hpp"
#include "editconvert.hpp"
#include "media.hpp"

#include <QFileInfo>

#include <lcore/atomic_file.hpp>
#include <ldoc/edits.hpp>
#include <ldoc/json.hpp>

#include <algorithm>
#include <cmath>

namespace munkicast::ui {

using ldoc::Frame;
using ldoc::Id;
using ldoc::Timeline;
using ldoc::TrackKind;

Media* Edit::media() const {
    auto* engine = qmlEngine(this);
    return engine ? engine->singletonInstance<Media*>("MunkiCast", "Media") : nullptr;
}

void Edit::openSource(const QString& key) {
    if (key.isEmpty())
        return;
    const Media* pool = media();
    source_key_ = key;
    source_path_ = pool ? pool->fileOf(key) : key;
    source_in_ = 0;
    source_out_ = 0;
    source_position_ = 0;
    if (const ldoc::PoolClip* said = pool ? pool->said(key) : nullptr) {
        source_in_ = static_cast<Frame>(std::lround(said->in.value_or(0.0) * fps()));
        source_out_ = static_cast<Frame>(std::lround(said->out.value_or(0.0) * fps()));
    }
    // Asking for the artwork is also what measures the file, and `sourceMap` needs that
    // length to know where the out point is.
    if (art_) {
        art_->request(source_path_, false);
        art_->request(source_path_, true);
    }
    emit sourceChanged();
}

void Edit::closeSource() {
    if (source_path_.isEmpty())
        return;
    source_key_.clear();
    source_path_.clear();
    source_in_ = source_out_ = source_position_ = 0;
    emit sourceChanged();
}

void Edit::seekSource(double seconds) {
    emit sourceRequested(QStringLiteral("seek:%1").arg(std::lround(seconds * fps())));
}

void Edit::refreshSource() {
    if (source_path_.isEmpty())
        return;
    const Media* pool = media();
    if (pool && pool->holds(source_key_)) {
        const ldoc::PoolClip* said = pool->said(source_key_);
        const auto frames = [this](const std::optional<double>& at) {
            return static_cast<Frame>(std::lround(at.value_or(0.0) * fps()));
        };
        source_in_ = said ? frames(said->in) : 0;
        source_out_ = said ? frames(said->out) : 0;
    }
    emit sourceChanged();
}

void Edit::keepMarks() {
    Media* pool = media();
    if (!pool)
        return;
    const ldoc::PoolClip* said = pool->said(source_key_);
    // The start of a file is not an in point. The start of a part of one is.
    const bool part = said && said->subclip();
    pool->setMarks(source_key_, source_in_ > 0 || part ? double(source_in_) / fps() : -1.0,
                   source_out_ > 0 ? double(source_out_) / fps() : -1.0);
}

void Edit::markSource() {
    if (Media* pool = media(); pool && !source_key_.isEmpty()) {
        if (!pool->holds(source_key_)) {
            emit notice(tr("Add this file to a bin first: markers are kept with the pool."));
            return;
        }
        pool->addMarker(source_key_, double(source_position_) / fps());
    }
}

void Edit::subclipSource() {
    Media* pool = media();
    if (!pool || source_path_.isEmpty())
        return;
    const Frame out = source_out_ > source_in_ ? source_out_ : sourceFrames(source_path_);
    if (source_in_ == 0 && source_out_ == 0) {
        emit notice(tr("Mark an in or an out point first."));
        return;
    }
    if (!pool->addSubclip(source_key_, double(source_in_) / fps(), double(out) / fps()).isEmpty())
        emit notice(tr("Made a subclip of what was marked."));
}

std::optional<Edit::Incoming> Edit::fromPool(const QString& key) const {
    const Media* pool = media();
    Incoming in;
    in.key = key;
    in.path = pool ? pool->fileOf(key) : key;
    const Probe& probe = probed(in.path);
    in.video = !probe.size.isEmpty();
    in.audio = !probe.audio_codec.isEmpty();
    if (!in.video && !in.audio)
        return std::nullopt;
    const int frames = sourceFrames(in.path);
    // A still has no length to take, so it gets the one in Preferences.
    Frame out = frames > 0 && Media::kindOf(in.path) != QLatin1String("still")
                    ? frames
                    : Frame(std::lround(preference("stillSeconds").toDouble() * fps()));
    if (const ldoc::PoolClip* said = pool ? pool->said(key) : nullptr) {
        in.in = static_cast<Frame>(std::lround(said->in.value_or(0.0) * fps()));
        if (said->out)
            out = std::min<Frame>(out, static_cast<Frame>(std::lround(*said->out * fps())));
    }
    in.length = out - in.in;
    if (in.length <= 0)
        return std::nullopt;
    return in;
}

ldoc::Frame Edit::dragLength() const {
    Frame length = drag_out_ - drag_in_;
    for (const QString& key : drag_rest_)
        if (const auto more = fromPool(key))
            length += more->length;
    return length;
}

void Edit::beginFileDrag(const QString& key, const QStringList& rest) {
    if (key.isEmpty() || key == drag_key_)
        return;
    const auto what = fromPool(key);
    if (!what)
        return;
    drag_key_ = key;
    drag_rest_ = rest;
    drag_rest_.removeAll(key);
    drag_path_ = what->path;
    drag_in_ = what->in;
    drag_out_ = what->in + what->length;
    drag_video_ = what->video;
    drag_audio_ = what->audio;
    emit dragPayloadChanged();
}

bool Edit::placeClips(const QStringList& keys, const QString& how) {
    const Timeline* t = current();
    if (!t) {
        emit notice(tr("Open a timeline first."));
        return false;
    }
    std::vector<Incoming> clips;
    Frame length = 0;
    for (const QString& key : keys)
        if (auto one = fromPool(key)) {
            length += one->length;
            clips.push_back(std::move(*one));
        }
    if (clips.empty()) {
        emit notice(tr("There is nothing in those clips that can go on a timeline."));
        return false;
    }
    const Id video = destination(*t, TrackKind::Video);
    const Id audio = destination(*t, TrackKind::Audio);
    const bool inserting = how == QLatin1String("insert");
    Frame land = 0;
    const bool made = apply(
        std::format("{} {} clip{}", inserting ? "Insert" : "Append", clips.size(),
                    clips.size() == 1 ? "" : "s"),
        [&](Timeline& next) -> ldoc::Edited {
            const Frame from = inserting ? next.playhead : next.duration();
            Frame at = from;
            std::vector<ldoc::Placement> all;
            for (Incoming& one : clips) {
                one.at = at;
                at += one.length;
                std::ranges::move(place(one, video, audio), std::back_inserter(all));
            }
            land = at;
            if (all.empty())
                return std::unexpected(std::string{
                    "there is no destination track that is unlocked: choose one on the track "
                    "headers"});
            return inserting ? ldoc::insert(next, from, length, std::move(all))
                             : ldoc::overwrite(next, std::move(all));
        });
    if (made)
        setPlayhead(static_cast<int>(land));
    return made;
}

QString Edit::timelineFromClips(const QStringList& keys, const QString& name) {
    // The shape of the first picture among them. Sound alone gets the one in Preferences.
    const QString rate = preference("timelineRate").toString();
    int num = rate.section(QLatin1Char('/'), 0, 0).toInt();
    int den = rate.section(QLatin1Char('/'), 1).toInt();
    int width = preference("timelineWidth").toInt();
    int height = preference("timelineHeight").toInt();
    const Media* pool = media();
    for (const MediaItem& item : pool ? pool->items() : QVector<MediaItem>{}) {
        if (!keys.contains(item.key) || item.kind != QLatin1String("video") ||
            item.probe.fps <= 0.0)
            continue;
        const double hz = item.probe.fps;
        const int whole = static_cast<int>(std::lround(hz));
        const bool ntsc = std::abs(hz - whole * 1000.0 / 1001.0) < std::abs(hz - whole);
        num = std::clamp(whole, 1, 240) * (ntsc ? 1000 : 1);
        den = ntsc ? 1001 : 1;
        // Even, which every encoder it will be exported by insists on.
        width = std::max(2, item.probe.width / 2 * 2);
        height = std::max(2, item.probe.height / 2 * 2);
        break;
    }
    const QString made = createTimeline(name, num, den, width, height);
    if (!made.isEmpty()) {
        placeClips(keys, QStringLiteral("append"));
        setPlayhead(0);
    }
    return made;
}

// ---- what the timelines say about the pool --------------------------------------------------

QHash<QString, QVector<QPair<double, double>>> Edit::mediaUse() const {
    QHash<QString, QVector<QPair<double, double>>> out;
    for (const QVariant& row : timelines()) {
        const auto timeline =
            nested(row.toMap().value(QStringLiteral("id")).toString().toStdString());
        if (!timeline || timeline->fps.hz() <= 0.0)
            continue;
        const double fps = timeline->fps.hz();
        for (const ldoc::Track& track : timeline->tracks)
            for (const ldoc::Clip& c : track.clips) {
                if (!c.is_media() || c.source.empty())
                    continue;
                auto& uses = out[QString::fromStdString(c.source)];
                const double a = double(c.source_in) / fps;
                const QPair<double, double> use{a, a + double(c.duration) * std::abs(c.speed) / fps};
                // A picture and its sound are one use of a shot and not two.
                if (!uses.contains(use))
                    uses.push_back(use);
            }
    }
    return out;
}

QStringList Edit::missingMedia() const {
    QStringList out;
    const auto use = mediaUse();
    for (auto it = use.begin(); it != use.end(); ++it)
        if (!QFileInfo::exists(it.key()))
            out << it.key();
    return out;
}

void Edit::relinkAll(const QHash<QString, QString>& moved) {
    const auto relinked = [&](Timeline& t) {
        bool any = false;
        for (ldoc::Track& track : t.tracks)
            for (ldoc::Clip& c : track.clips) {
                const auto it = moved.constFind(QString::fromStdString(c.source));
                if (it == moved.constEnd())
                    continue;
                const std::string was = QFileInfo(it.key()).fileName().toStdString();
                if (c.name == was)
                    c.name = QFileInfo(*it).fileName().toStdString();
                c.source = it->toStdString();
                any = true;
            }
        return any;
    };
    for (const QVariant& row : timelines()) {
        const std::filesystem::path path{
            row.toMap().value(QStringLiteral("id")).toString().toStdString()};
        const auto open = std::ranges::find_if(files_, [&](const auto& f) {
            return f.second == path && bench_.timeline(f.first);
        });
        if (open != files_.end()) {
            ldoc::TimelineHistory* h = bench_.timeline(open->first);
            Timeline next = h->document();
            if (relinked(next))
                if (const auto command =
                        ldoc::timeline_change(h->document(), next, "Relink clips"))
                    static_cast<void>(h->run(*command));
            continue;
        }
        const auto text = lc::read_file(path);
        auto read = text ? ldoc::timeline_from_json(*text)
                         : std::expected<ldoc::SubdocFile<Timeline>, std::string>(
                               std::unexpected(text.error()));
        if (!read || !relinked(read->document))
            continue;
        if (const auto done = lc::write_atomic(path, ldoc::timeline_to_json(read->document)); !done)
            emit notice(tr("%1 could not be saved: %2")
                            .arg(QString::fromStdString(path.stem().string()),
                                 QString::fromStdString(done.error())));
    }
    saveAll();
    probes_.clear();
    seconds_.clear();
    settle();
}

bool Edit::drivesSource(const QString& verb) {
    static const QSet<QString> verbs{
        "reverse",     "stop",       "forward",     "play",         "fast-reverse", "fast-forward",
        "step-left",   "step-right", "second-left", "second-right", "start",        "end",
        "mark-in",     "mark-out",   "clear-in",    "clear-out",    "clear-range",  "go-in",
        "go-out"};
    return verbs.contains(verb);
}

} // namespace munkicast::ui
