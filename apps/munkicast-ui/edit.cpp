// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "edit.hpp"
#include "preferences.hpp"

#include "deliver.hpp"
#include "media.hpp"

#include "editengine.hpp"

#include <QCoreApplication>

#include <QCursor>
#include <QGuiApplication>
#include <QMediaDevices>

#include "assetcache.hpp"
#include "clipart.hpp"
#include "document.hpp"
#include "editconvert.hpp"

#include <QDateTime>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTimer>

#include <lcomp/filters.hpp>
#include <ldoc/json.hpp>
#include <ldoc/project_io.hpp>
#include <lcore/atomic_file.hpp>

#include <algorithm>
#include <cmath>
#include <format>

namespace munkicast::ui {
namespace {

/// One parameter as QML sees it.
///
/// The same conversion `filters.cpp` does for a source's effects, because a clip's effect is
/// the same `ldoc::Effect` and has to arrive in QML looking the same. Shapes with no QML
/// equivalent come back empty rather than stringified: a value that cannot make the round
/// trip should not look as though it did.
QVariant param_variant(const ldoc::ParamValue& v) {
    return std::visit(
        [](const auto& held) -> QVariant {
            using T = std::decay_t<decltype(held)>;
            if constexpr (std::is_same_v<T, std::string>)
                return QString::fromStdString(held);
            else if constexpr (std::is_same_v<T, std::int64_t>)
                return QVariant::fromValue(static_cast<qlonglong>(held));
            else if constexpr (std::is_same_v<T, double> || std::is_same_v<T, bool>)
                return held;
            else
                return {};
        },
        v);
}

QVariantMap params_map(const ldoc::ParamMap& params) {
    QVariantMap out;
    for (const auto& [key, value] : params)
        out.insert(QString::fromStdString(key), param_variant(value));
    return out;
}

QVariantList effects_list(const std::vector<ldoc::Effect>& effects) {
    QVariantList out;
    for (const ldoc::Effect& e : effects) {
        out.append(QVariantMap{{QStringLiteral("id"), to_qt(e.id)},
                               {QStringLiteral("type"), QString::fromStdString(e.type)},
                               {QStringLiteral("name"), QString::fromStdString(e.name)},
                               {QStringLiteral("enabled"), e.enabled},
                               {QStringLiteral("params"), params_map(e.params)}});
    }
    return out;
}

inline QString from_sv(std::string_view sv) {
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

QVariantMap clip_map(const ldoc::Clip& clip) {
    return QVariantMap{
        {QStringLiteral("id"), to_qt(clip.id)},
        {QStringLiteral("source"), QString::fromStdString(clip.source)},
        {QStringLiteral("name"), QString::fromStdString(clip.name)},
        {QStringLiteral("start"), static_cast<qlonglong>(clip.start)},
        {QStringLiteral("duration"), static_cast<qlonglong>(clip.duration)},
        {QStringLiteral("sourceIn"), static_cast<qlonglong>(clip.source_in)},
        {QStringLiteral("gainDb"), clip.gain_db},
        {QStringLiteral("enabled"), clip.enabled},
        {QStringLiteral("linked"), !clip.link.is_nil()},
        {QStringLiteral("color"), clip.color},
        {QStringLiteral("generator"), QString::fromStdString(clip.generator)},
        {QStringLiteral("speed"), clip.speed},
        {QStringLiteral("hasEffects"), clip.has_effects()},
        {QStringLiteral("effects"), effects_list(clip.effects)},
        {QStringLiteral("transition"), from_sv(to_string(clip.transition.kind))},
        {QStringLiteral("transitionFrames"),
         static_cast<qlonglong>(clip.transition.real() ? clip.transition.duration : 0)},
        {QStringLiteral("transitionAlign"), from_sv(to_string(clip.transition.align))},
        // How far the wedge reaches back before the cut. Derived once here rather than in the
        // painter, so the drawing and any future render cannot disagree about it.
        {QStringLiteral("transitionLead"),
         static_cast<qlonglong>(clip.transition.real() ? clip.transition.lead() : 0)},
    };
}

} // namespace

Edit* Edit::create(QQmlEngine* engine, QJSEngine*) {
    auto* e = new Edit;
    if (engine) {
        // Asking the engine for it creates it if it does not exist yet, so the order these
        // singletons are first touched in does not matter.
        e->document_ = engine->singletonInstance<Document*>("MunkiCast", "Document");
        e->art_ = engine->singletonInstance<ClipArt*>("MunkiCast", "ClipArt");
        e->preferences_ = engine->singletonInstance<Preferences*>("MunkiCast", "Preferences");
        if (e->preferences_) {
            const auto follow = [e] {
                e->setSnapping(preference("snapping").toBool());
                e->setLinkedSelection(preference("linkedSelection").toBool());
                if (e->engine_)
                    e->engine_->setSpeaker(preference("editSpeaker").toString());
            };
            follow();
            connect(e->preferences_, &Preferences::changed, e, follow);
        }
        if (e->document_) {
            // The project folder, not the show collection: timelines live in the project's
            // Timelines/ folder, and switching collections inside one project keeps them.
            connect(e->document_, &Document::projectChanged, e, [e] {
                const std::filesystem::path dir{e->document_->openProjectPath().toStdString()};
                if (dir != e->dir_)
                    e->setProject(dir);
            });
            connect(e->document_, &Document::saving, e, &Edit::saveAll);
            // Quitting keeps timeline edits too, as closing any editor does.
            connect(qApp, &QCoreApplication::aboutToQuit, e, &Edit::saveAll);
            // A QML singleton is created the first time something asks for it, which may be
            // long after the project was opened. Seeding it here is what stops it starting
            // with no project in a session that already has one.
            const QString open = e->document_->openProjectPath();
            if (!open.isEmpty())
                e->setProject(std::filesystem::path{open.toStdString()});
        }
    }
    return e;
}

Edit::Edit(QObject* parent) : QObject(parent) {
    connect(this, &Edit::changed, this, &Edit::feedEngine);
    connect(this, &Edit::previewChanged, this, &Edit::feedEngine);
    connect(this, &Edit::playheadChanged, this, [this] {
        if (engine_)
            engine_->show(playhead());
    });
    for (const auto signal : {&Edit::changed, &Edit::previewChanged, &Edit::selectionChanged})
        connect(this, signal, this, [this] {
            inspected_stale_ = true;
            emit inspectorChanged();
        });
    // The mixer's strips are as much the tracks as they are the meters.
    connect(this, &Edit::changed, this, &Edit::levelsChanged);
    connect(this, &Edit::modeChanged, this, [this] {
        if (engine_)
            engine_->setVolume(monitor_muted_ ? 0.0 : monitor_volume_);
    });
}

void Edit::touched() {
    // Before the signal, not on hearing it: a QML binding hears a signal ahead of every
    // connection made in C++, and would be handed the timeline as it was.
    timeline_stale_ = true;
    summary_stale_ = true;
    inspected_stale_ = true;
    engine_timeline_.reset();
    ++revision_;
    emit changed();
}

std::filesystem::path Edit::timelinesDir() const { return dir_ / "Timelines"; }

std::filesystem::path Edit::fileFor(const std::string& name) const {
    // The name is typed by the operator, so it is made safe to be a file name: no folders, no
    // hidden file, nothing a file manager refuses.
    std::string safe;
    for (const char c : name)
        safe += std::string_view{"/\\:*?\"<>|"}.find(c) == std::string_view::npos ? c : '_';
    while (!safe.empty() && (safe.front() == '.' || safe.front() == ' '))
        safe.erase(safe.begin());
    if (safe.empty())
        safe = "Timeline";
    std::filesystem::path path = timelinesDir() / (safe + ".mtime");
    for (int n = 2; std::filesystem::exists(path); ++n)
        path = timelinesDir() / std::format("{} ({}).mtime", safe, n);
    return path;
}

bool Edit::write(const ldoc::Timeline& timeline) {
    const auto file = files_.find(timeline.id);
    if (file == files_.end())
        return false;
    // Checked before it reaches the disk: a timeline the loader would refuse is a file that
    // cannot be reopened.
    std::string error;
    if (const auto bad = timeline.validate())
        error = *bad;
    else if (const auto r = lc::write_atomic(file->second, ldoc::timeline_to_json(timeline)); !r)
        error = r.error();
    if (error.empty())
        return true;
    emit notice(tr("The timeline could not be saved: %1").arg(QString::fromStdString(error)));
    return false;
}

ldoc::TimelineHistory* Edit::history() {
    return open_.is_nil() ? nullptr : bench_.timeline(open_);
}

const ldoc::TimelineHistory* Edit::history() const {
    return open_.is_nil() ? nullptr : bench_.timeline(open_);
}

QVariantMap Edit::timeline() const {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return {};
    // Several panels read this on every change and each read builds the whole tree, so it is
    // built once per change. The playhead is not a change; it is put right on the way out.
    if (!timeline_stale_) {
        timeline_cache_[QStringLiteral("playhead")] =
            static_cast<qlonglong>(h->document().playhead);
        return timeline_cache_;
    }
    const ldoc::Timeline& t = h->document();

    QVariantList tracks;
    tracks.reserve(static_cast<qsizetype>(t.tracks.size()));
    // V1, V2, A1, A2 ... numbered per kind from the bottom up, which is the order every NLE
    // names them in and the order the timeline draws them.
    int video_n = 0;
    int audio_n = 0;
    for (const ldoc::Track& track : t.tracks) {
        QVariantList clips;
        clips.reserve(static_cast<qsizetype>(track.clips.size()));
        for (const ldoc::Clip& clip : track.clips)
            clips.append(clip_map(clip));
        const bool is_audio = track.kind == ldoc::TrackKind::Audio;
        const int n = is_audio ? ++audio_n : ++video_n;
        tracks.append(QVariantMap{
            {QStringLiteral("id"), to_qt(track.id)},
            {QStringLiteral("name"), QString::fromStdString(track.name)},
            {QStringLiteral("shortName"), QStringLiteral("%1%2")
                                              .arg(is_audio ? QStringLiteral("A")
                                                            : QStringLiteral("V"))
                                              .arg(n)},
            {QStringLiteral("kind"), from_sv(to_string(track.kind))},
            {QStringLiteral("enabled"), track.enabled},
            {QStringLiteral("locked"), track.locked},
            {QStringLiteral("muted"), track.muted},
            {QStringLiteral("solo"), track.solo},
            {QStringLiteral("patched"), track.patched},
            {QStringLiteral("armed"), track.armed},
            {QStringLiteral("autoSelect"), track.auto_select},
            {QStringLiteral("color"), track.color},
            {QStringLiteral("height"), track.height},
            {QStringLiteral("gainDb"), track.gain_db},
            {QStringLiteral("pan"), track.pan},
            {QStringLiteral("audible"), t.audible(track)},
            {QStringLiteral("clips"), clips},
        });
    }

    QVariantList markers;
    for (const ldoc::Marker& m : t.markers) {
        markers.append(QVariantMap{{QStringLiteral("id"), to_qt(m.id)},
                                   {QStringLiteral("at"), static_cast<qlonglong>(m.at)},
                                   {QStringLiteral("name"), QString::fromStdString(m.name)},
                                   {QStringLiteral("color"), m.color}});
    }

    timeline_stale_ = false;
    timeline_cache_ = QVariantMap{
        {QStringLiteral("id"), to_qt(t.id)},
        {QStringLiteral("name"), QString::fromStdString(t.name)},
        {QStringLiteral("firstTimecode"), static_cast<qlonglong>(t.first_timecode)},
        {QStringLiteral("fps"), t.fps.hz()},
        {QStringLiteral("width"), t.width},
        {QStringLiteral("height"), t.height},
        {QStringLiteral("playhead"), static_cast<qlonglong>(t.playhead)},
        {QStringLiteral("duration"), static_cast<qlonglong>(t.duration())},
        // -1 rather than absent: QML reads a missing key as undefined, and the panel compares
        // these against a number.
        {QStringLiteral("inPoint"),
         t.in_point ? static_cast<qlonglong>(*t.in_point) : qlonglong{-1}},
        {QStringLiteral("outPoint"),
         t.out_point ? static_cast<qlonglong>(*t.out_point) : qlonglong{-1}},
        {QStringLiteral("tracks"), tracks},
        {QStringLiteral("markers"), markers},
        {QStringLiteral("masterGainDb"), t.master_gain_db},
    };
    return timeline_cache_;
}

QVariantMap Edit::timelineSummary() const {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return {};
    if (!summary_stale_) {
        summary_cache_[QStringLiteral("playhead")] =
            static_cast<qlonglong>(h->document().playhead);
        return summary_cache_;
    }
    const ldoc::Timeline& t = h->document();
    QVariantList tracks;
    tracks.reserve(static_cast<qsizetype>(t.tracks.size()));
    int video_n = 0;
    int audio_n = 0;
    for (const ldoc::Track& track : t.tracks) {
        const bool is_audio = track.kind == ldoc::TrackKind::Audio;
        const int n = is_audio ? ++audio_n : ++video_n;
        tracks.append(QVariantMap{
            {QStringLiteral("id"), to_qt(track.id)},
            {QStringLiteral("name"), QString::fromStdString(track.name)},
            {QStringLiteral("shortName"), QStringLiteral("%1%2")
                                              .arg(is_audio ? QStringLiteral("A")
                                                            : QStringLiteral("V"))
                                              .arg(n)},
            {QStringLiteral("kind"), QString::fromStdString(std::string{to_string(track.kind)})},
            {QStringLiteral("enabled"), track.enabled},
            {QStringLiteral("locked"), track.locked},
            {QStringLiteral("muted"), track.muted},
            {QStringLiteral("solo"), track.solo},
            {QStringLiteral("patched"), track.patched},
            {QStringLiteral("armed"), track.armed},
            {QStringLiteral("autoSelect"), track.auto_select},
            {QStringLiteral("color"), track.color},
            {QStringLiteral("height"), track.height},
            {QStringLiteral("gainDb"), track.gain_db},
            {QStringLiteral("pan"), track.pan},
            {QStringLiteral("audible"), t.audible(track)},
            {QStringLiteral("clipCount"), static_cast<int>(track.clips.size())},
        });
    }
    summary_stale_ = false;
    summary_cache_ = QVariantMap{
        {QStringLiteral("id"), to_qt(t.id)},
        {QStringLiteral("name"), QString::fromStdString(t.name)},
        {QStringLiteral("firstTimecode"), static_cast<qlonglong>(t.first_timecode)},
        {QStringLiteral("fps"), t.fps.hz()},
        {QStringLiteral("width"), t.width},
        {QStringLiteral("height"), t.height},
        {QStringLiteral("playhead"), static_cast<qlonglong>(t.playhead)},
        {QStringLiteral("duration"), static_cast<qlonglong>(t.duration())},
        {QStringLiteral("inPoint"),
         t.in_point ? static_cast<qlonglong>(*t.in_point) : qlonglong{-1}},
        {QStringLiteral("outPoint"),
         t.out_point ? static_cast<qlonglong>(*t.out_point) : qlonglong{-1}},
        {QStringLiteral("tracks"), tracks},
        {QStringLiteral("masterGainDb"), t.master_gain_db},
    };
    return summary_cache_;
}

QVariantMap Edit::clipDetails(const QString& id) const {
    const ldoc::Clip* clip = findClip(from_qt(id));
    return clip ? clip_map(*clip) : QVariantMap{};
}

QVariantList Edit::timelines() const {
    QVariantList rows;
    if (dir_.empty())
        return rows;
    const auto open = files_.find(open_);
    std::vector<std::filesystem::path> found;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(timelinesDir(), ec))
        if (entry.path().extension() == ".mtime")
            found.push_back(entry.path());
    std::sort(found.begin(), found.end());
    for (const auto& path : found)
        rows.append(QVariantMap{
            {QStringLiteral("id"), QString::fromStdString(path.string())},
            {QStringLiteral("name"), QString::fromStdString(path.stem().string())},
            {QStringLiteral("open"), open != files_.end() && open->second == path}});
    return rows;
}

QString Edit::selectedClip() const {
    return to_qt(selected_clip_);
}

QVariantMap Edit::selectedClipDetails() const {
    const ldoc::TimelineHistory* h = history();
    if (!h || selected_clip_.is_nil())
        return {};
    const ldoc::Track* track = h->document().track(selected_track_);
    if (!track)
        return {};
    const ldoc::Clip* clip = track->clip(selected_clip_);
    if (!clip)
        return {};
    QVariantMap out = clip_map(*clip);
    out.insert(QStringLiteral("track"), QString::fromStdString(track->name));
    out.insert(QStringLiteral("trackId"), to_qt(track->id));
    return out;
}

bool Edit::canUndo() const {
    const ldoc::TimelineHistory* h = history();
    return h && h->can_undo();
}

bool Edit::canRedo() const {
    const ldoc::TimelineHistory* h = history();
    return h && h->can_redo();
}

QString Edit::undoDescription() const {
    const ldoc::TimelineHistory* h = history();
    return h ? QString::fromStdString(h->undo_description()) : QString{};
}

QString Edit::redoDescription() const {
    const ldoc::TimelineHistory* h = history();
    return h ? QString::fromStdString(h->redo_description()) : QString{};
}

bool Edit::dirty() const {
    const ldoc::TimelineHistory* h = history();
    return h && h->dirty();
}

void Edit::setProject(const std::filesystem::path& dir) {
    // Closing a project closes its documents: their undo stacks belong to work that is no
    // longer open, and keeping them would let an undo reach into a project that has gone.
    // Written first, to the project they belong to: switching away must not drop edits.
    saveAll();
    bench_.clear();
    files_.clear();
    open_ = {};
    tabs_.clear();
    pool_timeline_.clear();
    nested_.clear();
    copied_.clear();
    preview_.reset();
    setSelection({});
    dir_ = dir;
    closeSource();
    touched();
    emit listChanged();
    emit selectionChanged();
}

QString Edit::createTimeline(const QString& name, int fpsNum, int fpsDen, int width,
                             int height, int videoTracks, int audioTracks) {
    if (dir_.empty()) {
        emit notice(tr("Open a project before making a timeline."));
        return {};
    }
    // The dialog is a trust boundary of sorts: a typed size or a hand-made call can say
    // anything, and the document refuses to load a timeline it cannot draw.
    if (fpsNum <= 0 || fpsDen <= 0 || width <= 0 || height <= 0 || width > 16384 ||
        height > 16384) {
        emit notice(tr("That timeline format is not one that can be made."));
        return {};
    }
    ldoc::Timeline t;
    t.id = ldoc::Id::generate();
    t.name = name.trimmed().isEmpty() ? tr("Timeline").toStdString() : name.trimmed().toStdString();
    t.fps = ldoc::Fps{fpsNum, fpsDen};
    t.width = width;
    t.height = height;
    // An hour in, as every editing room starts one: there is somewhere to put what comes
    // before the programme, and a timecode can be told from a duration at a glance.
    t.first_timecode = 3600 * static_cast<ldoc::Frame>(t.fps.hz() + 0.5);
    // At least one of each: a timeline with no tracks has nowhere to put the first clip, and
    // the operator would make one before doing anything. Video listed bottom-first.
    const auto add = [&](ldoc::TrackKind kind, const char* prefix, int count) {
        for (int i = 1; i <= std::clamp(count, 1, 32); ++i) {
            ldoc::Track track;
            track.id = ldoc::Id::generate();
            track.name = std::format("{} {}", prefix, i);
            track.kind = kind;
            t.tracks.push_back(std::move(track));
        }
    };
    add(ldoc::TrackKind::Video, "Video", videoTracks);
    add(ldoc::TrackKind::Audio, "Audio", audioTracks);

    const std::filesystem::path file = fileFor(t.name);
    files_[t.id] = file;
    if (!write(t)) {
        files_.erase(t.id);
        return {};
    }

    const QString id = to_qt(t.id);
    bench_.open_timeline(std::move(t));
    preview_.reset();
    open_ = from_qt(id);
    tabs_.push_back(open_);
    setSelection({});
    emit playheadChanged();
    touched();
    emit listChanged();
    return id;
}

void Edit::openTimeline(const QString& path) {
    const std::filesystem::path file{path.toStdString()};
    // Already open: switch to it and keep its stack exactly where it was left. Reading the file
    // again here would discard undo history for work that is still in progress.
    ldoc::Id wanted;
    for (const auto& [id, at] : files_)
        if (at == file)
            wanted = id;
    if (wanted.is_nil()) {
        const auto text = lc::read_file(file);
        auto loaded = text ? ldoc::timeline_from_json(*text)
                           : std::expected<ldoc::SubdocFile<ldoc::Timeline>, std::string>(
                                 std::unexpected(text.error()));
        if (!loaded) {
            emit notice(tr("That timeline could not be opened: %1")
                            .arg(QString::fromStdString(loaded.error())));
            return;
        }
        wanted = loaded->document.id;
        // ponytail: a copied .mtime keeps its id, so it opens as the original. Re-id on load if
        // operators start duplicating timelines in the file manager.
        if (!bench_.timeline(wanted)) {
            bringHome(loaded->document);
            files_[wanted] = file;
            bench_.open_timeline(std::move(loaded->document));
        }
    }
    pause();
    preview_.reset();
    open_ = wanted;
    if (std::ranges::find(tabs_, wanted) == tabs_.end())
        tabs_.push_back(wanted);
    setSelection({});
    touched();
    emit listChanged();
    emit playheadChanged();
}

void Edit::bringHome(ldoc::Timeline& timeline) const {
    if (dir_.empty())
        return;
    std::error_code none;
    std::map<std::string, std::string> moved;
    for (ldoc::Track& track : timeline.tracks)
        for (ldoc::Clip& clip : track.clips) {
            if (clip.source.empty())
                continue;
            const auto [at, fresh] = moved.try_emplace(clip.source, clip.source);
            const std::filesystem::path was{clip.source};
            if (fresh && !std::filesystem::exists(was, none)) {
                // The longest end of the old path that names something in this project, down to
                // a folder and a file. A name alone could be anybody's.
                std::vector<std::filesystem::path> parts(was.begin(), was.end());
                for (std::size_t from = 1; from + 2 <= parts.size(); ++from) {
                    std::filesystem::path here = dir_;
                    for (std::size_t i = from; i < parts.size(); ++i)
                        here /= parts[i];
                    if (std::filesystem::exists(here, none)) {
                        at->second = here.generic_string();
                        break;
                    }
                }
            }
            clip.source = at->second;
        }
}

bool Edit::offline(const QString& path) const {
    // Asked from paint, once for every clip: a disk is not to be asked that often.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    auto& [when, missing] = missing_[path];
    if (now - when > 3000) {
        when = now;
        missing = !QFileInfo::exists(path);
    }
    return missing;
}

void Edit::relink(const QString& path) {
    const ldoc::Clip* clip = inspectedClip(ldoc::TrackKind::Video);
    if (!clip)
        clip = inspectedClip(ldoc::TrackKind::Audio);
    if (!clip || !clip->is_media() || path.isEmpty())
        return;
    const std::string was = clip->source;
    const QFileInfo to(path);
    apply("Relink clips", [&](ldoc::Timeline& t) -> ldoc::Edited {
        // Every clip made from that file: they all lost it together.
        for (ldoc::Track& track : t.tracks)
            for (ldoc::Clip& c : track.clips)
                if (c.source == was) {
                    if (c.name == std::filesystem::path{was}.filename().string())
                        c.name = to.fileName().toStdString();
                    c.source = to.absoluteFilePath().toStdString();
                }
        return {};
    });
}

void Edit::closeTimeline() {
    pause();
    preview_.reset();
    std::erase(tabs_, open_);
    open_ = {};
    setSelection({});
    touched();
    emit listChanged();
    emit playheadChanged();
}

void Edit::saveAll() {
    if (dir_.empty())
        return;
    for (const ldoc::Id& id : bench_.open_timelines()) {
        ldoc::TimelineHistory* h = bench_.timeline(id);
        if (!h || !h->dirty())
            continue;
        if (write(h->document()))
            h->note_saved();
    }
    touched();
}

void Edit::save() {
    ldoc::TimelineHistory* h = history();
    if (!h || dir_.empty())
        return;
    if (!write(h->document()))
        return;
    h->note_saved();
    touched();
}

void Edit::run(const ldoc::TimelineCommand& command, const QString& gesture) {
    ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const auto applied = gesture.isEmpty() ? h->run(command)
                                           : h->run(command, gesture.toStdString());
    if (!applied) {
        emit notice(QString::fromStdString(applied.error()));
        return;
    }
    settle();
}

void Edit::undo() {
    ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    // In the middle of a drag, undo is the drag: nothing has been made yet to take back.
    if (preview_) {
        cancelPreview();
        return;
    }
    if (const auto r = h->undo(); !r) {
        emit notice(QString::fromStdString(r.error()));
        return;
    }
    settle();
}

void Edit::redo() {
    ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    if (const auto r = h->redo(); !r) {
        emit notice(QString::fromStdString(r.error()));
        return;
    }
    settle();
}

void Edit::endGesture() {
    if (ldoc::TimelineHistory* h = history())
        h->end_gesture();
}

void Edit::setPlayhead(int frame) {
    ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const ldoc::Frame at = std::max(0, frame);
    if (h->document().playhead == at)
        return;
    // Not a command: where the operator is looking is not something they undo, and a stack full
    // of cursor moves is one that cannot reach the edit underneath them. Written straight to
    // the document, which is why `SubHistory` exposes it as the one mutable piece.
    const_cast<ldoc::Timeline&>(h->document()).playhead = at;
    if (preview_)
        preview_->playhead = at;
    emit playheadChanged();
    // Building the inspector again takes longer than a frame lasts. It waits for the stop.
    if (rate_ == 0.0)
        inspectUnderPlayhead();
}

void Edit::inspectUnderPlayhead() {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const ldoc::Frame at = h->document().playhead;
    // Only rebuild the inspector when scrubbing changes which clip is inspected, whether it sits
    // under the playhead, or when the inspected clip has animated parameters.
    const ldoc::Clip* video = inspectedClip(ldoc::TrackKind::Video);
    const ldoc::Clip* audio = inspectedClip(ldoc::TrackKind::Audio);
    const ldoc::Clip* clip = video ? video : audio;
    const ldoc::Id vid = video ? video->id : ldoc::Id{};
    const ldoc::Id aid = audio ? audio->id : ldoc::Id{};
    const bool under = clip && clip->covers(at);
    const auto animated = [](const ldoc::Clip* c) {
        return c && std::ranges::any_of(c->params, [](const auto& p) { return p.second.animated(); });
    };
    if (inspected_stale_ || vid != last_inspected_video_ || aid != last_inspected_audio_ ||
        under != last_inspected_under_ || animated(video) || animated(audio)) {
        inspected_stale_ = true;
        emit inspectorChanged();
    }
}

int Edit::playhead() const {
    const ldoc::TimelineHistory* h = history();
    return h ? static_cast<int>(h->document().playhead) : 0;
}

double Edit::fps() const {
    const ldoc::TimelineHistory* h = history();
    return h ? h->document().fps.hz() : 30.0;
}

QString Edit::timecode(int frame) const {
    const ldoc::TimelineHistory* h = history();
    const ldoc::Frame first = h ? h->document().first_timecode : 0;
    return durationCode(static_cast<int>(std::max(0, frame) + first));
}

QString Edit::durationCode(int frame) const {
    const double rate = fps();
    if (rate <= 0.0)
        return QStringLiteral("00:00:00:00");
    const auto f = static_cast<qint64>(std::max(0, frame));
    const auto per = static_cast<qint64>(rate + 0.5);
    const qint64 total = f / per;
    return QStringLiteral("%1:%2:%3:%4")
        .arg(total / 3600, 2, 10, QLatin1Char('0'))
        .arg((total % 3600) / 60, 2, 10, QLatin1Char('0'))
        .arg(total % 60, 2, 10, QLatin1Char('0'))
        .arg(f % per, 2, 10, QLatin1Char('0'));
}

void Edit::addTrack(const QString& kind) {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const bool audio = kind == QLatin1String("audio");

    // Numbered after the ones already there of the same kind, so a second video track is V2
    // whatever order the tracks were made in.
    int n = 0;
    for (const ldoc::Track& t : h->document().tracks) {
        if ((t.kind == ldoc::TrackKind::Audio) == audio)
            ++n;
    }

    ldoc::Track track;
    track.id = ldoc::Id::generate();
    track.kind = audio ? ldoc::TrackKind::Audio : ldoc::TrackKind::Video;
    track.name = (audio ? "Audio " : "Video ") + std::to_string(n + 1);
    run(ldoc::AddTrack{std::move(track), h->document().tracks.size()});
}

QString Edit::clipArt(const QString& source, bool audio) const {
    if (source.isEmpty())
        return {};
    // Asking is also what queues the build, so a clip that scrolls into view starts its own
    // artwork. Both calls are cheap once it is cached.
    art_->request(source, audio);
    return art_->source(source, audio);
}

int Edit::sourceFrames(const QString& source) const {
    const ldoc::TimelineHistory* h = history();
    if (source.isEmpty())
        return 0;
    // No timeline yet is still a file with a length: counted at the rate `timecode` falls
    // back to, so the Source viewer's clock and scrub bar work before any sequence exists.
    // Returning 0 here made every seek clamp to the start and the timecode never move.
    const double fps = h ? h->document().fps.hz() : 30.0;
    if (fps <= 0.0)
        return 0;

    return static_cast<int>(seconds(source) * fps);
}

void Edit::selectClip(const QString&, const QString& clipId) {
    const ldoc::Id clip = from_qt(clipId);
    setSelection(clip.is_nil() ? std::vector<ldoc::Id>{} : withLinked({clip}));
}

void Edit::removeSelectedClip() {
    if (!selection_.empty())
        apply("Lift", [this](ldoc::Timeline& t) { return ldoc::lift(t, selection_); });
}

void Edit::appendMedia(const QString& path, const QString& trackId) {
    ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const ldoc::Track* track = h->document().track(from_qt(trackId));
    if (!track) {
        emit notice(tr("Choose a track to put that on."));
        return;
    }
    if (track->locked) {
        emit notice(tr("Track '%1' is locked.").arg(QString::fromStdString(track->name)));
        return;
    }

    // The length is the file's own, in this timeline's frames. A file that cannot be probed
    // gets the usual length of a still rather than nothing: a clip of unknown length is still an edit the
    // operator can trim, and a refusal here would stop them working over a probe failure.
    const double seconds = probed(path).duration;
    const double fps = h->document().fps.hz();
    const auto frames = static_cast<ldoc::Frame>(
        seconds > 0.0 ? seconds * fps : preference("stillSeconds").toDouble() * fps);

    ldoc::Clip clip;
    clip.id = ldoc::Id::generate();
    clip.source = path.toStdString();
    clip.name = QFileInfo(path).fileName().toStdString();
    // Appended after the last clip on the track, which is what "add this next" means and never
    // overlaps anything already there.
    clip.start = track->clips.empty() ? 0 : track->clips.back().end();
    clip.duration = std::max<ldoc::Frame>(1, frames);
    run(ldoc::AddClip{track->id, std::move(clip)});
}

QVariantMap Edit::clipUnderPlayheadMap() const {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return {};
    const ldoc::Timeline& t = h->document();
    const double fps = t.fps.hz();

    // The topmost video track that has a clip there, searched from the top down, which is the
    // order the picture is layered in.
    for (auto it = t.tracks.rbegin(); it != t.tracks.rend(); ++it) {
        if (it->kind != ldoc::TrackKind::Video || !it->enabled)
            continue;
        const ldoc::Clip* clip = it->clip_at(t.playhead);
        if (!clip)
            continue;
        QVariantMap out = clip_map(*clip);
        // Where in the *file* that frame is, which is what the monitor seeks to.
        out.insert(QStringLiteral("sourceSeconds"),
                   fps > 0.0 ? static_cast<double>(clip->source_at(t.playhead)) / fps : 0.0);

        // Inside a transition, the shot being mixed *from* and how far through the mix the
        // playhead is. There is no compositor here, so the monitor cannot blend the two --
        // but it can show the right one and say how far along it is, which is the difference
        // between a dissolve that looks like a hard cut and one an editor can time.
        const ldoc::Clip* outgoing = nullptr;
        double progress = -1.0;
        if (clip->transition.real()) {
            const ldoc::Frame from = clip->start - clip->transition.lead();
            const ldoc::Frame to = from + clip->transition.duration;
            if (t.playhead >= from && t.playhead < to) {
                progress = static_cast<double>(t.playhead - from) /
                           static_cast<double>(clip->transition.duration);
                // The clip the cut is coming out of: the one that ends where this begins.
                for (const ldoc::Clip& earlier : it->clips) {
                    if (earlier.end() == clip->start)
                        outgoing = &earlier;
                }
            }
        }
        // The file the next cut will need. The monitor opens it on a second player while
        // this one is still running, so a cut is a swap rather than a load -- which is where
        // the hitch at every edit came from.
        const ldoc::Clip* next = nullptr;
        for (const ldoc::Clip& later : it->clips) {
            if (later.start >= clip->end() && (!next || later.start < next->start))
                next = &later;
        }
        out.insert(QStringLiteral("nextSource"),
                   next ? QString::fromStdString(next->source) : QString{});
        out.insert(QStringLiteral("nextSourceSeconds"),
                   next && fps > 0.0 ? static_cast<double>(next->source_in) / fps : 0.0);

        out.insert(QStringLiteral("inTransition"), progress >= 0.0);
        out.insert(QStringLiteral("transitionProgress"), progress < 0.0 ? 0.0 : progress);
        out.insert(QStringLiteral("outgoingName"),
                   outgoing ? QString::fromStdString(outgoing->name) : QString{});
        return out;
    }
    return {};
}

// ---- track headers -----------------------------------------------------------------------

void Edit::toggleTrack(const QString& trackId, const QString& flag) {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const ldoc::Track* track = h->document().track(from_qt(trackId));
    if (!track)
        return;

    // SetTrack carries the whole value, so every field starts from the current one: a setter
    // that forgot a field would quietly reset it.
    ldoc::SetTrack edit = track_as_is(*track);
    if (flag == QLatin1String("enabled"))
        edit.enabled = !track->enabled;
    else if (flag == QLatin1String("locked"))
        edit.locked = !track->locked;
    else if (flag == QLatin1String("muted"))
        edit.muted = !track->muted;
    else if (flag == QLatin1String("solo"))
        edit.solo = !track->solo;
    else if (flag == QLatin1String("patched"))
        edit.patched = !track->patched;
    else if (flag == QLatin1String("armed"))
        edit.armed = !track->armed;
    else if (flag == QLatin1String("autoSelect"))
        edit.auto_select = !track->auto_select;
    else
        return;
    run(edit);
}

void Edit::setTrackGain(const QString& trackId, double db) {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const ldoc::Track* track = h->document().track(from_qt(trackId));
    if (!track)
        return;
    ldoc::SetTrack edit = track_as_is(*track);
    edit.gain_db = db;
    run(edit, QStringLiteral("track.gain:%1").arg(trackId));
}

void Edit::setTrackPan(const QString& trackId, double pan) {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const ldoc::Track* track = h->document().track(from_qt(trackId));
    if (!track)
        return;
    ldoc::SetTrack edit = track_as_is(*track);
    edit.pan = std::clamp(pan, -1.0, 1.0);
    run(edit, QStringLiteral("track.pan:%1").arg(trackId));
}

void Edit::setTrackAutomation(const QString& trackId, const QString& mode) {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const ldoc::Track* track = h->document().track(from_qt(trackId));
    if (!track)
        return;
    const auto parsed = ldoc::automation_mode_from_string(mode.toStdString());
    if (!parsed) {
        emit notice(tr("There is no automation mode called '%1'.").arg(mode));
        return;
    }
    ldoc::SetTrack edit = track_as_is(*track);
    edit.automation = *parsed;
    run(edit);
}

void Edit::renameTrack(const QString& trackId, const QString& name) {
    const ldoc::TimelineHistory* h = history();
    if (!h || name.trimmed().isEmpty())
        return;
    const ldoc::Track* track = h->document().track(from_qt(trackId));
    if (!track)
        return;
    ldoc::SetTrack edit = track_as_is(*track);
    edit.name = name.trimmed().toStdString();
    run(edit);
}

void Edit::removeTrack(const QString& trackId) {
    run(ldoc::RemoveTrack{from_qt(trackId)});
}

void Edit::setMasterGain(double db) {
    run(ldoc::SetMasterGain{db}, QStringLiteral("timeline.master"));
}

double Edit::masterGain() const {
    const ldoc::TimelineHistory* h = history();
    return h ? h->document().master_gain_db : 0.0;
}

// ---- edit operations ---------------------------------------------------------------------

void Edit::rippleDeleteSelectedClip() {
    if (!selection_.empty())
        apply("Ripple delete",
              [this](ldoc::Timeline& t) { return ldoc::ripple_delete(t, selection_); });
}

void Edit::razorAtPlayhead() {
    apply("Cut at the playhead",
          [at = playhead()](ldoc::Timeline& t) { return ldoc::split(t, at); });
}

QVariantMap Edit::sourceMap() const {
    if (source_path_.isEmpty())
        return {};
    const int frames = sourceFrames(source_path_);
    const ldoc::TimelineHistory* h = history();
    const double fps = h ? h->document().fps.hz() : 30.0;
    const ldoc::Frame out = source_out_ > source_in_ ? source_out_ : frames;
    const Media* pool = media();
    return QVariantMap{
        {QStringLiteral("key"), source_key_},
        {QStringLiteral("path"), source_path_},
        {QStringLiteral("name"),
         pool ? pool->nameOf(source_key_) : QFileInfo(source_path_).fileName()},
        {QStringLiteral("kind"), Media::kindOf(source_path_)},
        {QStringLiteral("markers"), pool ? pool->markersOf(source_key_) : QVariantList{}},
        {QStringLiteral("fps"), fps},
        {QStringLiteral("frames"), frames},
        {QStringLiteral("in"), static_cast<qlonglong>(source_in_)},
        {QStringLiteral("out"), static_cast<qlonglong>(out)},
        {QStringLiteral("rangeFrames"), static_cast<qlonglong>(std::max<ldoc::Frame>(0, out - source_in_))},
        {QStringLiteral("inSeconds"), fps > 0.0 ? source_in_ / fps : 0.0},
        {QStringLiteral("seconds"), fps > 0.0 ? frames / fps : 0.0},
    };
}

void Edit::setSourceIn(int frame) {
    if (source_path_.isEmpty())
        return;
    source_in_ = std::max(0, frame);
    // An in at or past the out clears the out rather than refusing: the operator is marking a
    // new range, and making them clear the old one first is a step for nothing.
    if (source_out_ > 0 && source_out_ <= source_in_)
        source_out_ = 0;
    keepMarks();
    emit sourceChanged();
}

void Edit::setSourceOut(int frame) {
    if (source_path_.isEmpty())
        return;
    source_out_ = std::max(0, frame);
    if (source_out_ <= source_in_)
        source_in_ = 0;
    keepMarks();
    emit sourceChanged();
}

void Edit::clearSourceOut() {
    source_out_ = 0;
    keepMarks();
    emit sourceChanged();
}

void Edit::setSourcePosition(int frame) {
    if (frame == source_position_)
        return;
    source_position_ = std::max(0, frame);
    emit sourcePositionChanged();
}

void Edit::clearSourceRange() {
    source_in_ = 0;
    source_out_ = 0;
    keepMarks();
    emit sourceChanged();
}

QVariantMap Edit::dragPayload() const {
    if (drag_path_.isEmpty())
        return {};
    return QVariantMap{
        {QStringLiteral("path"), drag_path_},
        {QStringLiteral("name"), QFileInfo(drag_path_).fileName()},
        {QStringLiteral("frames"), static_cast<qlonglong>(drag_out_ - drag_in_)},
        {QStringLiteral("video"), drag_video_},
        {QStringLiteral("audio"), drag_audio_},
    };
}

void Edit::beginSourceDrag(bool video, bool audio) {
    if (source_path_.isEmpty())
        return;
    const int frames = sourceFrames(source_path_);
    const ldoc::Frame out = source_out_ > source_in_ ? source_out_ : frames;
    if (out <= source_in_)
        return;

    const Probe& probe = probed(source_path_);
    // Only offer the halves the file actually has: dragging "audio only" from a silent file
    // would put an empty clip on an audio track, which is a lie about what is in the edit.
    const bool wants_video = video && !probe.size.isEmpty();
    const bool wants_audio = audio && !probe.audio_codec.isEmpty();
    if (!wants_video && !wants_audio)
        return;

    // Snapshotted now, not read at the drop: an operator who nudges the in point mid-drag
    // means to place what they picked up.
    drag_path_ = source_path_;
    drag_key_ = source_key_;
    drag_rest_.clear();
    drag_in_ = source_in_;
    drag_out_ = out;
    drag_video_ = wants_video;
    drag_audio_ = wants_audio;
    emit dragPayloadChanged();
}

void Edit::cancelSourceDrag() {
    if (drag_path_.isEmpty())
        return;
    drag_path_.clear();
    drag_key_.clear();
    drag_rest_.clear();
    drag_video_ = false;
    drag_audio_ = false;
    emit dragPayloadChanged();
}

bool Edit::dropOnTimeline(const QString& trackId, int frame, bool overwrite) {
    const ldoc::Timeline* t = current();
    if (!t || drag_path_.isEmpty())
        return false;
    const ldoc::Id track = from_qt(trackId);
    const ldoc::Frame at = std::max(0, frame);
    const ldoc::Frame length = dragLength();
    const std::string name = QFileInfo(drag_path_).fileName().toStdString();
    const bool made = apply(
        std::format("{} '{}'", overwrite ? "Overwrite" : "Insert", name),
        [&](ldoc::Timeline& next) -> ldoc::Edited {
            const ldoc::Track* over = next.track(track);
            if (!over)
                return std::unexpected("there is no such track");
            if (over->locked)
                return std::unexpected(std::format("track '{}' is locked", over->name));
            auto placements = dragPlacements(next, track, at);
            if (placements.empty())
                return std::unexpected(std::format(
                    "that cannot go on {} track",
                    over->kind == ldoc::TrackKind::Video ? "a video" : "an audio"));
            return overwrite ? ldoc::overwrite(next, std::move(placements))
                             : ldoc::insert(next, at, length, std::move(placements));
        });
    cancelSourceDrag();
    return made;
}

void Edit::addClipEffect(const QString& type) {
    const ldoc::Clip* clip = selectedClip_();
    if (!clip)
        return;
    const auto& catalog = lcomp::filter_catalog();
    const auto found = std::find_if(catalog.begin(), catalog.end(), [&](const auto& info) {
        return QString::fromStdString(info.type) == type;
    });
    if (found == catalog.end()) {
        emit notice(tr("There is no effect called '%1'.").arg(type));
        return;
    }

    std::vector<ldoc::Effect> effects = clip->effects;
    ldoc::Effect added;
    added.id = ldoc::Id::generate();
    added.type = found->type;
    added.name = found->name;
    effects.push_back(std::move(added));
    run(ldoc::SetClip{selected_track_, selected_clip_, clip->name, clip->gain_db,
                      std::move(effects)});
}

void Edit::changeEffects(const QString& id, const std::function<bool(std::vector<ldoc::Effect>&,
                                                                    std::size_t)>& change,
                         const QString& gesture) {
    const ldoc::Timeline* t = current();
    const ldoc::Id wanted = from_qt(id);
    if (!t || wanted.is_nil())
        return;
    // Found by the effect, not by what is selected: the inspector shows the sound's effects
    // while it is the picture that is picked.
    for (const ldoc::Track& track : t->tracks)
        for (const ldoc::Clip& clip : track.clips)
            for (std::size_t i = 0; i < clip.effects.size(); ++i) {
                if (clip.effects[i].id != wanted)
                    continue;
                if (track.locked) {
                    emit notice(
                        tr("Track '%1' is locked.").arg(QString::fromStdString(track.name)));
                    return;
                }
                std::vector<ldoc::Effect> effects = clip.effects;
                if (change(effects, i))
                    run(ldoc::SetClip{track.id, clip.id, clip.name, clip.gain_db,
                                      std::move(effects)},
                        gesture);
                return;
            }
}

void Edit::removeClipEffect(const QString& id) {
    changeEffects(id, [](std::vector<ldoc::Effect>& all, std::size_t at) {
        all.erase(all.begin() + std::ptrdiff_t(at));
        return true;
    });
}

void Edit::toggleClipEffect(const QString& id) {
    changeEffects(id, [](std::vector<ldoc::Effect>& all, std::size_t at) {
        all[at].enabled = !all[at].enabled;
        return true;
    });
}

void Edit::moveClipEffect(const QString& id, int by) {
    changeEffects(id, [by](std::vector<ldoc::Effect>& all, std::size_t at) {
        const auto to = std::ptrdiff_t(at) + by;
        if (to < 0 || to >= std::ptrdiff_t(all.size()))
            return false;
        std::swap(all[at], all[std::size_t(to)]);
        return true;
    });
}

void Edit::setClipEffectParam(const QString& id, const QString& key, const QVariant& value) {
    if (key.isEmpty())
        return;
    // Coalesced per effect and key, so dragging a slider is one undo step rather than one
    // per pixel -- the same rule every other continuous control here follows.
    changeEffects(id, [&](std::vector<ldoc::Effect>& all, std::size_t at) {
        ldoc::ParamValue& to = all[at].params[key.toStdString()];
        switch (value.typeId()) {
        case QMetaType::Bool:
            to = value.toBool();
            break;
        case QMetaType::Int:
        case QMetaType::UInt:
        case QMetaType::LongLong:
        case QMetaType::ULongLong:
            to = static_cast<std::int64_t>(value.toLongLong());
            break;
        case QMetaType::Double:
        case QMetaType::Float:
            to = value.toDouble();
            break;
        default:
            to = value.toString().toStdString();
            break;
        }
        return true;
    }, QStringLiteral("clip.effect:%1:%2").arg(id, key));
}

const ldoc::Clip* Edit::selectedClip_() const {
    if (selected_clip_.is_nil())
        return nullptr;
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return nullptr;
    const ldoc::Track* track = h->document().track(selected_track_);
    return track ? track->clip(selected_clip_) : nullptr;
}

QVariantList Edit::effectCatalogue() const {
    QVariantList out;
    for (const auto& info : lcomp::filter_catalog()) {
        out.push_back(QVariantMap{{QStringLiteral("type"), QString::fromStdString(info.type)},
                                  {QStringLiteral("name"), QString::fromStdString(info.name)},
                                  {QStringLiteral("audio"), info.audio}});
    }
    return out;
}

void Edit::setInPoint() {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const ldoc::Timeline& t = h->document();
    // An in point at or after the out clears the out rather than being refused: the operator
    // is marking a new range, and making them clear the old one first is a step for nothing.
    const auto out = t.out_point && *t.out_point > t.playhead ? t.out_point
                                                              : std::optional<ldoc::Frame>{};
    run(ldoc::SetTimelineRange{t.playhead, out});
}

void Edit::setOutPoint() {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const ldoc::Timeline& t = h->document();
    const auto in = t.in_point && *t.in_point < t.playhead ? t.in_point
                                                           : std::optional<ldoc::Frame>{};
    run(ldoc::SetTimelineRange{in, t.playhead});
}

void Edit::clearRange() {
    run(ldoc::SetTimelineRange{std::nullopt, std::nullopt});
}

// ---- transport ---------------------------------------------------------------------------

void Edit::setRate(double rate) {
    const ldoc::TimelineHistory* h = history();
    if (!h) {
        rate_ = 0.0;
        emit transportChanged();
        return;
    }
    const bool was_playing = rate_ != 0.0;
    rate_ = rate;
    if (rate_ == 0.0) {
        play_range_.reset();
        if (transport_)
            transport_->stop();
        meters_.clear();
        if (engine_)
            engine_->run(h->document().playhead, 0.0);
        // A dynamic trim is over when the picture stops, and that is when it is made.
        if (trimming_from_) {
            trimming_from_.reset();
            commitPreview();
        }
        inspectUnderPlayhead();
    } else {
        if (!was_playing)
            inspecting_at_ = h->document().playhead;
        // Where and when this run started, so the playhead is computed from the clock rather
        // than accumulated from timer ticks -- which drift, and drift more under load.
        started_frame_ = h->document().playhead;
        started_.start();
        screenful_.invalidate();
        engine()->run(started_frame_, rate_);
        if (!transport_) {
            transport_ = new QTimer(this);
            // Faster than any timeline's frame rate, so the playhead lands on the right frame
            // rather than on the nearest tick of a coarser timer.
            transport_->setInterval(8);
            connect(transport_, &QTimer::timeout, this, [this] {
                // A viewer on screen says when. This is for when there is none, or it is hidden.
                if (!screenful_.isValid() || screenful_.elapsed() > 100)
                    tick(false);
            });
        }
        transport_->start();
    }
    emit transportChanged();
}

void Edit::screenful() {
    screenful_.start();
    tick(true);
}

void Edit::tick(bool on_screen) {
    ldoc::TimelineHistory* h = history();
    if (!h || rate_ == 0.0) {
        setRate(0.0);
        return;
    }
    const ldoc::Timeline& t = h->document();
    const double fps = t.fps.hz();
    if (fps <= 0.0)
        return;

    const double elapsed = double(started_.nsecsElapsed()) / 1e9;
    const double due = static_cast<double>(started_frame_) + elapsed * fps * rate_ + 1e-6;
    auto at = static_cast<ldoc::Frame>(std::floor(due));
    // A frame lasts about as long as a screenful, and neither comes exactly on time. Going only by
    // the clock, one screenful would skip a frame and the next show the same one twice. The one
    // that would be skipped is shown instead, up to a frame and a half late.
    if (on_screen && rate_ > 0.0 && rate_ <= 1.0 && !trimming_from_ && at == t.playhead + 2 &&
        due < static_cast<double>(at) + 0.5)
        --at;

    if (trimming_from_) {
        // What is selected follows the playhead for as long as it runs.
        const ldoc::Frame by = at - *trimming_from_;
        preview("Dynamic trim", [&](ldoc::Timeline& n) -> ldoc::Edited {
            if (!edges_.empty())
                return moveEdges(n, edges_, by, tool_ == QLatin1String("trim"));
            const auto went = slide_mode_ ? ldoc::slide(n, selection_, by, mediaLength())
                                          : ldoc::slip(n, selection_, by, mediaLength());
            if (!went)
                return std::unexpected(went.error());
            return {};
        });
        setPlayhead(static_cast<int>(std::max<ldoc::Frame>(at, 0)));
        return;
    }

    // Playback stops at the end of what was asked for: the range being played, or the
    // timeline. Looping goes round again from where that began.
    const ldoc::Frame first = play_range_ ? play_range_->first : 0;
    const ldoc::Frame last = play_range_ ? play_range_->second : t.duration();
    if ((at >= last && rate_ > 0.0) || (at <= first && rate_ < 0.0)) {
        if (looping_ && last > first) {
            const auto range = play_range_;
            setPlayhead(static_cast<int>(rate_ > 0.0 ? first : last));
            setRate(rate_);
            play_range_ = range;
            return;
        }
        at = rate_ > 0.0 ? last : first;
        setRate(0.0);
    }
    setPlayhead(static_cast<int>(std::max<ldoc::Frame>(at, 0)));
    readMeters();
}

void Edit::play() {
    if (rate_ != 0.0)
        return;
    // From the end it can only mean from the start.
    if (const ldoc::Timeline* t = current(); t && t->playhead >= t->duration())
        setPlayhead(0);
    setRate(1.0);
}

void Edit::pause() {
    setRate(0.0);
}

void Edit::togglePlay() {
    rate_ == 0.0 ? play() : pause();
}

void Edit::step(int frames) {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    pause();
    setPlayhead(static_cast<int>(h->document().playhead + frames));
}

double Edit::shuttleRate(double current, int direction) const {
    if (direction == 0)
        return 0.0;
    // J and L again go faster, as they do everywhere: 1, 2, 4, 8, 16, 32. Pressing the opposite
    // one returns to normal speed in that direction rather than slowing through the gears.
    // ponytail: 32x ceiling; Premiere goes to 64x, raise kMax if anyone asks.
    constexpr double kMax = 32.0;
    const bool same_way = current != 0.0 && (current > 0) == (direction > 0);
    const double speed = same_way ? std::min(std::abs(current) * 2.0, kMax) : 1.0;
    return direction > 0 ? speed : -speed;
}

void Edit::shuttle(int direction) {
    if (direction == 0) {
        pause();
        return;
    }
    if (dynamic_trim_ && !trimming_from_ && (!edges_.empty() || !selection_.empty())) {
        // From the cut itself, so what is on screen is what is being trimmed.
        if (!edges_.empty()) {
            const ldoc::Clip* clip = findClip(edges_.front().clip);
            setPlayhead(static_cast<int>(
                edges_.front().edge == ldoc::Edge::Head ? clip->start : clip->end()));
        }
        trimming_from_ = playhead();
    }
    const auto range = play_range_;
    setRate(shuttleRate(rate_, direction));
    play_range_ = range;
}

void Edit::setDragCursor(bool on) {
    // An override, not a MouseArea's cursorShape: the pointer is grabbed by the item the drag
    // began on, and the shape follows whatever is under it -- the closed hand dropped back to
    // an arrow the moment it crossed into another panel.
    if (on == drag_cursor_)
        return;
    drag_cursor_ = on;
    if (on)
        QGuiApplication::setOverrideCursor(Qt::ClosedHandCursor);
    else
        QGuiApplication::restoreOverrideCursor();
}

void Edit::goToStart() {
    pause();
    setPlayhead(0);
}

void Edit::goToEnd() {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    pause();
    setPlayhead(static_cast<int>(h->document().duration()));
}

void Edit::stepEdit(bool forward) {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;
    const ldoc::Timeline& t = h->document();
    const ldoc::Frame at = t.playhead;

    // Every cut on every track, which is what an editor walks between: the nearest one in the
    // direction asked for, or the end of the sequence.
    ldoc::Frame best = forward ? t.duration() : 0;
    bool found = false;
    for (const ldoc::Track& track : t.tracks) {
        for (const ldoc::Clip& clip : track.clips) {
            for (const ldoc::Frame edge : {clip.start, clip.end()}) {
                if (forward ? (edge > at && (!found || edge < best))
                            : (edge < at && (!found || edge > best))) {
                    best = edge;
                    found = true;
                }
            }
        }
    }
    pause();
    setPlayhead(static_cast<int>(best));
}

EditEngine* Edit::engine() {
    if (!engine_) {
        engine_ = new EditEngine(this);
        engine_->setSpeaker(preference("editSpeaker").toString());
        engine_->setVolume(monitor_muted_ ? 0.0 : monitor_volume_);
        feedEngine();
        engine_->show(playhead());
    }
    return engine_;
}

NestedTimelines Edit::inside(const ldoc::Timeline& timeline) const {
    NestedTimelines found;
    const std::function<void(const ldoc::Timeline&)> gather = [&](const ldoc::Timeline& in) {
        for (const ldoc::Track& track : in.tracks)
            for (const ldoc::Clip& c : track.clips)
                if (c.generator == "timeline" && !found.contains(c.source))
                    if (const auto inner = nested(c.source)) {
                        found.emplace(c.source, inner);
                        gather(*inner);
                    }
    };
    gather(timeline);
    return found;
}

QVariantList Edit::speakers() const {
    QVariantList out;
    for (const QAudioDevice& there : QMediaDevices::audioOutputs())
        out.append(QVariantMap{{QStringLiteral("id"), QString::fromUtf8(there.id())},
                               {QStringLiteral("name"), there.description()}});
    return out;
}

QAudioDevice Edit::speaker(const QString& id) const { return speaker_by_id(id); }

QVariantList Edit::deliveryFormats() const {
    QVariantList out;
    for (const DeliveryFormat& f : delivery_formats())
        out.append(QVariantMap{{QStringLiteral("id"), QLatin1String(f.id)},
                               {QStringLiteral("title"), tr(f.title)},
                               {QStringLiteral("suffix"), QLatin1String(f.suffix)}});
    return out;
}

QString Edit::deliver(const QVariantMap& options) {
    const ldoc::Timeline* t = current();
    auto* media = qmlEngine(this) ? qmlEngine(this)->singletonInstance<Media*>("MunkiCast", "Media")
                                  : nullptr;
    if (!t || !media)
        return {};
    if (t->duration() <= 0) {
        emit notice(tr("There is nothing on this timeline to export."));
        return {};
    }
    for (const ldoc::Track& track : t->tracks)
        for (const ldoc::Clip& clip : track.clips)
            if (const QString path = QString::fromStdString(clip.source);
                track.enabled && clip.enabled && clip.is_media() && offline(path)) {
                emit notice(tr("%1 is offline. Relink it, or switch the clip off, and export again.")
                                .arg(QFileInfo(path).fileName()));
                return {};
            }
    Delivery plan;
    plan.timeline = *t;
    for (const auto& [path, timeline] : inside(*t))
        plan.nested.emplace(path, *timeline);
    plan.format = options.value(QStringLiteral("format"), QStringLiteral("h264")).toString();
    plan.encoder = options.value(QStringLiteral("encoder")).toString();
    if (const int tall = options.value(QStringLiteral("height")).toInt(); tall > 0) {
        plan.height = tall;
        plan.width = int(std::lround(double(tall) * t->width / std::max(1, t->height)));
    }
    if (options.value(QStringLiteral("range")).toBool()) {
        plan.in = t->in_point.value_or(0);
        plan.out = t->out_point.value_or(t->duration());
    }
    QString name = options.value(QStringLiteral("name")).toString().trimmed();
    name.remove(QRegularExpression(QStringLiteral("[/\\\\:*?\"<>|]")));
    if (name.isEmpty())
        name = QString::fromStdString(t->name);
    return media->enqueueTimeline(std::move(plan), name);
}

void Edit::feedEngine() {
    if (!engine_)
        return;
    const ldoc::Timeline* t = shown();
    if (!t) {
        engine_->setTimeline(nullptr, {});
        return;
    }
    const Media* pool = media();
    const bool use_proxies = pool && pool->proxies();
    std::shared_ptr<const ldoc::Timeline> seen;
    if (!use_proxies) {
        if (preview_) {
            seen = preview_;
        } else {
            if (!engine_timeline_)
                engine_timeline_ = std::make_shared<ldoc::Timeline>(*t);
            seen = engine_timeline_;
        }
    } else {
        auto copy = std::make_shared<ldoc::Timeline>(*t);
        for (ldoc::Track& track : copy->tracks)
            for (ldoc::Clip& c : track.clips)
                if (c.is_media())
                    c.source = pool->playPath(QString::fromStdString(c.source)).toStdString();
        seen = std::move(copy);
    }
    NestedTimelines nests = inside(*t);
    if (use_proxies && !nests.empty()) {
        for (auto& [path, inner] : nests) {
            auto copy = std::make_shared<ldoc::Timeline>(*inner);
            for (ldoc::Track& track : copy->tracks)
                for (ldoc::Clip& c : track.clips)
                    if (c.is_media())
                        c.source =
                            pool->playPath(QString::fromStdString(c.source)).toStdString();
            inner = std::move(copy);
        }
    }
    engine_->setTimeline(std::move(seen), std::move(nests));
}

void Edit::readMeters() {
    const ldoc::Timeline* t = current();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // As often as a screen shows it and no more: every reading redraws every strip.
    if (!t || !engine_ || now - metered_ms_ < 30)
        return;
    const double fall = std::min(1.0, double(now - metered_ms_) / 1000.0) * 24.0;
    metered_ms_ = now;
    const std::vector<lcut::Level> heard = engine_->levels();
    meters_.resize(t->tracks.size() + 1);
    const auto db = [](float v) { return v > 1e-5F ? 20.0 * std::log10(double(v)) : -100.0; };
    for (std::size_t i = 0; i < meters_.size(); ++i) {
        Meter& m = meters_[i];
        const lcut::Level level = heard.size() == meters_.size() ? heard[i] : lcut::Level{};
        // Up at once and down slowly, which is what lets a peak be read at all.
        m.left = std::max(db(level.left), m.left - fall);
        m.right = std::max(db(level.right), m.right - fall);
        const double top = std::max(m.left, m.right);
        if (top >= m.peak || now - m.peak_ms > 1500) {
            m.peak = top;
            m.peak_ms = now;
        }
    }
    emit levelsChanged();
}

QVariantMap Edit::masterLevel() const {
    const Meter m = meters_.empty() ? Meter{} : meters_.back();
    return {{QStringLiteral("left"), m.left},
            {QStringLiteral("right"), m.right},
            {QStringLiteral("peak"), m.peak}};
}

QVariantList Edit::levels() const {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return {};
    const ldoc::Timeline& t = h->document();

    QVariantList out;
    for (std::size_t i = 0; i < t.tracks.size(); ++i) {
        const ldoc::Track& track = t.tracks[i];
        if (track.kind != ldoc::TrackKind::Audio)
            continue;
        const Meter m = meters_.size() == t.tracks.size() + 1 ? meters_[i] : Meter{};
        out.append(QVariantMap{
            {QStringLiteral("track"), to_qt(track.id)},
            {QStringLiteral("name"), QString::fromStdString(track.name)},
            {QStringLiteral("db"), std::max({m.left, m.right, -60.0})},
            {QStringLiteral("left"), m.left},
            {QStringLiteral("right"), m.right},
            {QStringLiteral("peak"), m.peak},
            {QStringLiteral("gain"), track.gain_db},
            {QStringLiteral("pan"), track.pan},
            {QStringLiteral("automation"),
             QString::fromStdString(std::string{to_string(track.automation)})},
            {QStringLiteral("muted"), track.muted},
            {QStringLiteral("solo"), track.solo},
            {QStringLiteral("audible"), t.audible(track)}});
    }
    return out;
}

void Edit::appendToFirstTrack(const QString& path) {
    const ldoc::TimelineHistory* h = history();
    if (!h)
        return;

    // A file with no picture is audio; anything else has a picture. Most recordings have
    // both, and both halves are laid down together -- a clip whose sound stays behind on the
    // original file is not what dropping a recording on a timeline means.
    const Probe& probe = probed(path);
    const bool has_video = !probe.size.isEmpty();

    const ldoc::Track* video = nullptr;
    const ldoc::Track* audio = nullptr;
    for (const ldoc::Track& track : h->document().tracks) {
        if (track.locked)
            continue;
        if (!video && track.kind == ldoc::TrackKind::Video)
            video = &track;
        if (!audio && track.kind == ldoc::TrackKind::Audio)
            audio = &track;
    }

    if (has_video && video)
        appendMedia(path, to_qt(video->id));
    // The audio half only when the file has one: a silent clip on an audio track is a lie
    // about what is in the edit.
    if (!probe.audio_codec.isEmpty() && audio)
        appendMedia(path, to_qt(audio->id));

    if ((has_video && !video) || (!has_video && !audio))
        emit notice(tr("There is no unlocked %1 track to put that on.")
                        .arg(has_video ? tr("video") : tr("audio")));
}

} // namespace munkicast::ui
