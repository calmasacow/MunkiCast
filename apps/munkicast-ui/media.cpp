// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "media.hpp"

#include "deliver.hpp"

#include "assetcache.hpp"
#include "document.hpp"
#include "edit.hpp"
#include "preferences.hpp"

#include <QDateTime>
#include <QCoreApplication>
#include <QDir>
#include <QCryptographicHash>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>

#include <lcore/ulid.hpp>
#include <lcut/media.hpp>

#include <algorithm>
#include <cmath>

namespace munkicast::ui {
namespace {

/// What the pool lists. Anything else in the folder is someone else's file and not shown, because
/// a listed row that cannot be played or exported is worse than a missing one.
const QStringList& video_suffixes() {
    static const QStringList k{"mp4", "mov", "mkv", "webm", "avi",  "flv", "m4v",
                               "mpg", "mpeg", "ts", "mxf",  "wmv", "m2ts", "mts"};
    return k;
}
const QStringList& audio_suffixes() {
    static const QStringList k{"wav", "flac", "mp3", "aac", "m4a", "ogg", "opus", "aif", "aiff"};
    return k;
}
const QStringList& still_suffixes() {
    static const QStringList k{"png", "jpg", "jpeg", "webp", "gif", "bmp", "tiff", "tif"};
    return k;
}

struct Preset {
    const char* name;
    const char* suffix;
    /// Empty means "remux": copy both streams into a new container, which is the fast path and
    /// the one that loses nothing.
    const char* video;
    const char* audio;
    /// What to ask `card_encoder` for. Empty where there is nothing to ask.
    const char* card;
};

/// Deliberately short. Every entry here is one somebody asked for by name; a list of forty
/// codec permutations is a list nobody reads, and the recipe for an unusual target belongs in
/// the encoder flow where it can be seen.
constexpr std::array kPresets = {
    Preset{"Remux to MP4", "mp4", "", "", ""},
    Preset{"Remux to MKV", "mkv", "", "", ""},
    Preset{"H.264 MP4", "mp4", "libx264", "aac", "h264"},
    Preset{"HEVC MP4", "mp4", "libx265", "aac", "hevc"},
    Preset{"ProRes MOV", "mov", "prores_ks", "pcm_s16le", "prores"},
    Preset{"Audio only (WAV)", "wav", "", "pcm_s16le", ""},
};

const Preset* preset_named(const QString& name) {
    for (const Preset& p : kPresets) {
        if (name == QLatin1String(p.name))
            return &p;
    }
    return nullptr;
}

/// How finely an encoder on the card is asked to work. `constant` is NVIDIA's and Intel's constant
/// quality, where less is better, and `apple` is VideoToolbox's, where more is.
QStringList on_card(const QString& encoder, const char* preset, const char* constant,
                    const char* apple) {
    if (encoder.endsWith(QLatin1String("_nvenc")))
        return {"-c:v", encoder, "-preset", preset, "-rc", "vbr", "-cq", constant};
    if (encoder.endsWith(QLatin1String("_qsv")))
        return {"-c:v", encoder, "-global_quality:v", constant};
    return {"-c:v", encoder, "-q:v", apple};
}

/// Decoded on the card as well, where there is one. FFmpeg goes on without if it cannot be.
QStringList decoded_on_card(const QString& encoder) {
#ifdef Q_OS_WIN
    // "auto" tries DXVA2 first, and FFmpeg 9.1 was seen to crash when that could not open the card.
    constexpr auto kIntel = "d3d11va";
#else
    constexpr auto kIntel = "auto";
#endif
    return encoder.isEmpty()                           ? QStringList{}
           : encoder.endsWith(QLatin1String("_nvenc")) ? QStringList{"-hwaccel", "cuda"}
           : encoder.endsWith(QLatin1String("_qsv"))   ? QStringList{"-hwaccel", kIntel}
                                                       : QStringList{"-hwaccel", "videotoolbox"};
}

QString human_size(qint64 bytes) {
    constexpr qint64 kKib = 1024;
    if (bytes < kKib)
        return Media::tr("%1 B").arg(bytes);
    const double kib = static_cast<double>(bytes) / kKib;
    if (kib < kKib)
        return Media::tr("%1 KiB").arg(kib, 0, 'f', 0);
    const double mib = kib / kKib;
    if (mib < kKib)
        return Media::tr("%1 MiB").arg(mib, 0, 'f', 1);
    return Media::tr("%1 GiB").arg(mib / kKib, 0, 'f', 2);
}

QString human_duration(double seconds) {
    if (seconds <= 0.0)
        return QString{};
    const auto total = static_cast<qint64>(seconds + 0.5);
    const qint64 h = total / 3600;
    const qint64 m = (total % 3600) / 60;
    const qint64 s = total % 60;
    return h > 0 ? QStringLiteral("%1:%2:%3")
                       .arg(h)
                       .arg(m, 2, 10, QLatin1Char('0'))
                       .arg(s, 2, 10, QLatin1Char('0'))
                 : QStringLiteral("%1:%2").arg(m).arg(s, 2, 10, QLatin1Char('0'));
}

} // namespace

Media* Media::create(QQmlEngine* engine, QJSEngine*) {
    auto* m = new Media;
    if (engine) {
        if (auto* p = engine->singletonInstance<Preferences*>("MunkiCast", "Preferences")) {
            m->preferences_ = p;
            m->proxies_ = p->editPage().value(QStringLiteral("proxies")).toBool();
            m->auto_advance_ = p->editPage().value(QStringLiteral("autoAdvance"), true).toBool();
        }
        if (auto* document = engine->singletonInstance<Document*>("MunkiCast", "Document")) {
            // The *project's* directory, not the collection's. The pool is the project's own
            // folders -- Clips, Recordings, Graphics -- and a collection is one show inside
            // it, so following `projectOpened` pointed the pool at a scene collection and
            // left it with no bins at all. With no project there is no pool: timelines have
            // nowhere to go, and bins that look usable say otherwise.
            const auto follow = [m, document] {
                m->setProjectDirectory(document->openProjectPath());
            };
            connect(document, &Document::projectChanged, m, follow);
            connect(document, &Document::saving, m, [m] { m->flushSave(true); });
            connect(document, &Document::changed, m,
                    [m, document] { m->followLive(document->projectForBindings()); });
            // Created lazily, so it can miss the signal for a project already open.
            follow();
            m->followLive(document->projectForBindings());
        }
        // What is on a timeline has been used. Not at once: a trim is a hundred changes.
        if (auto* edit = engine->singletonInstance<Edit*>("MunkiCast", "Edit")) {
            const auto later = [m] {
                if (!m->rescan_.isActive())
                    m->rescan_.start();
            };
            connect(edit, &Edit::changed, m, later);
            connect(edit, &Edit::listChanged, m, later);
            connect(m, &Media::currentChanged, edit, &Edit::openSource);
            connect(m, &Media::saidChanged, edit, &Edit::refreshSource);
            connect(m, &Media::optionsChanged, edit, &Edit::refeed);
            later();
        }
    }
    if (qApp)
        connect(qApp, &QCoreApplication::aboutToQuit, m, [m] { m->flushSave(true); });
    return m;
}

Media::Media(QObject* parent) : QAbstractListModel(parent) {
    // Four lightweight in-process prober threads keep metadata probing fast on large shoots
    // without spawning external ffprobe processes.
    for (int i = 0; i < 4; ++i)
        probe_workers_.emplace_back([this] { runProbeWorker(); });
    save_thread_ = std::thread([this] { runSaveWorker(); });

    save_timer_.setSingleShot(true);
    save_timer_.setInterval(80);
    connect(&save_timer_, &QTimer::timeout, this, &Media::dispatchSave);

    // A recording that finishes, or a file dropped into one of the project's folders from a
    // file manager, appears without being asked for. Debounced so a batch copy triggers one
    // directory scan instead of hundreds.
    watcher_debounce_.setSingleShot(true);
    watcher_debounce_.setInterval(120);
    connect(&watcher_debounce_, &QTimer::timeout, this, [this] {
        refreshProxies();
        scan(true, false);
        invalidateMetaCaches();
        emit binsChanged();
    });
    connect(&watcher_, &QFileSystemWatcher::directoryChanged, this, [this] {
        watcher_debounce_.start();
    });
    rescan_.setSingleShot(true);
    rescan_.setInterval(400);
    // Timeline edits only change clip usage counts, never what files sit on disk.
    connect(&rescan_, &QTimer::timeout, this, [this] { scan(false, true); });
}

Media::~Media() {
    if (running_) {
        running_->kill();
        running_->waitForFinished(2000);
    }
    // Flush any coalesced Media.json changes synchronously before tearing down threads so no
    // operator edit is ever lost on quit.
    flushSave(true);
    {
        const std::scoped_lock lock(save_mutex_);
        save_stopping_ = true;
    }
    save_cv_.notify_all();
    if (save_thread_.joinable())
        save_thread_.join();

    probe_stopping_.store(true, std::memory_order_relaxed);
    probe_cv_.notify_all();
    for (std::thread& worker : probe_workers_) {
        if (worker.joinable())
            worker.join();
    }
}

int Media::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : count();
}

QVariant Media::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= items_.size())
        return {};
    const MediaItem& item = items_[index.row()];
    const auto note = [&](const char* field) {
        const auto it = item.said.notes.find(field);
        return it == item.said.notes.end() ? QString{} : QString::fromStdString(it->second);
    };
    switch (role) {
    case PathRole:       return item.path;
    case KeyRole:        return item.key;
    case NameRole:       return item.name;
    case FolderRole:     return item.folder;
    case KindRole:       return item.kind;
    case SizeRole:       return item.bytes > 0 ? human_size(item.bytes) : QString{};
    case ModifiedRole:
        return item.offline ? QString{}
                            : QDateTime::fromSecsSinceEpoch(item.modified)
                                  .toString(QStringLiteral("yyyy-MM-dd hh:mm"));
    case DurationRole:   return human_duration(item.seconds());
    case SecondsRole:    return item.probe.seconds;
    case ResolutionRole:
        return item.probe.width > 0
                   ? QStringLiteral("%1x%2").arg(item.probe.width).arg(item.probe.height)
                   : QString{};
    case FpsRole:
        return item.probe.fps > 0.0 ? QString::number(std::round(item.probe.fps * 1000) / 1000)
                                    : QString{};
    case CodecRole:      return item.probe.codec;
    case AudioCodecRole: return item.probe.audioCodec;
    case TimecodeRole:   return item.probe.timecode;
    case ProbedRole:     return item.probed;
    case PickedRole:     return picked_.contains(item.key);
    case OfflineRole:    return item.offline;
    case UsedRole:       return item.used;
    case RatingRole:     return item.said.rating;
    case GoodRole:       return item.said.good;
    case RejectedRole:   return item.said.rejected;
    case ColorRole:      return item.said.color;
    case KeywordsRole: {
        QStringList words;
        for (const std::string& w : item.said.keywords)
            words << QString::fromStdString(w);
        return words.join(QStringLiteral(", "));
    }
    case SubclipRole:    return item.said.subclip();
    case MarkedRole:     return item.said.in.has_value() || item.said.out.has_value();
    case SyncedRole:     return !item.said.sound.empty();
    case ProxyRole:      return !proxyOf(item.path).isEmpty();
    case DescriptionRole: return note("description");
    case CommentsRole:   return note("comments");
    case SceneRole:      return note("scene");
    case ShotRole:       return note("shot");
    case TakeRole:       return note("take");
    case CameraRole:     return note("camera");
    case InRole:         return item.said.in.value_or(0.0);
    case OutRole:        return item.said.out.value_or(item.probe.seconds);
    default:             return {};
    }
}

QHash<int, QByteArray> Media::roleNames() const {
    return {
        {PathRole, "path"},         {KeyRole, "key"},           {NameRole, "name"},
        {FolderRole, "folder"},     {KindRole, "kind"},         {SizeRole, "size"},
        {ModifiedRole, "modified"}, {DurationRole, "duration"}, {SecondsRole, "seconds"},
        {ResolutionRole, "resolution"}, {FpsRole, "fps"},       {CodecRole, "codec"},
        {AudioCodecRole, "audioCodec"}, {TimecodeRole, "timecode"}, {ProbedRole, "probed"},
        {PickedRole, "picked"},     {OfflineRole, "offline"},   {UsedRole, "used"},
        {RatingRole, "rating"},     {GoodRole, "good"},         {RejectedRole, "rejected"},
        {ColorRole, "clipColor"},   {KeywordsRole, "keywords"}, {SubclipRole, "subclip"},
        {MarkedRole, "marked"},     {SyncedRole, "synced"},     {ProxyRole, "proxy"},
        {DescriptionRole, "description"}, {CommentsRole, "comments"}, {SceneRole, "scene"},
        {ShotRole, "shot"},         {TakeRole, "take"},         {CameraRole, "camera"},
        {InRole, "inSeconds"},      {OutRole, "outSeconds"},
    };
}

void Media::setProjectDirectory(const QString& dir) {
    if (dir == projectDir_ && !dir.isEmpty()) {
        refresh();
        return;
    }
    // Persist any pending changes for the outgoing project before switching away.
    flushSave(true);
    ++project_gen_;
    {
        const std::scoped_lock lock(probe_mutex_);
        probe_queue_.clear();
        probe_done_.clear();
    }
    probe_queued_.clear();
    projectDir_ = dir;
    // The pool starts at its root: a new project's first sight of the pool is its bins.
    open_bin_.clear();
    closed_.clear();
    filter_.clear();
    rules_.clear();
    picked_.clear();
    looked_.clear();
    syncing_.clear();
    used_.clear();
    counts_.clear();
    disk_files_.clear();
    disk_index_.clear();
    folder_of_.clear();
    keys_for_path_.clear();
    proxy_cache_.clear();
    existing_proxies_.clear();
    proxies_scanned_ = false;
    invalidateMetaCaches();
    setWorking({});
    setCurrent({});
    loadPool();
    refreshProxies();
    scan(true, true);
    lookAtLive();
    emit filterChanged();
    // The pool is a different project's now, so every bin in it changed. Without this the
    // Media Pool panel kept whatever list it last read -- which, on a shell that opened its
    // project after the panel was built, was no list at all.
    invalidateMetaCaches();
    emit binsChanged();
    emit selectedChanged();
}

QString Media::kindOf(const QString& path) {
    const qsizetype slash = std::max(path.lastIndexOf(QLatin1Char('/')),
                                     path.lastIndexOf(QLatin1Char('\\')));
    const qsizetype dot = path.lastIndexOf(QLatin1Char('.'));
    if (dot <= slash + 1 || dot + 1 >= path.size())
        return {};
    const QString suffix = path.mid(dot + 1).toLower();
    return video_suffixes().contains(suffix)   ? QStringLiteral("video")
           : audio_suffixes().contains(suffix) ? QStringLiteral("audio")
           : still_suffixes().contains(suffix) ? QStringLiteral("still")
                                               : QString{};
}

QStringList Media::mediaSuffixes() const {
    return video_suffixes() + audio_suffixes() + still_suffixes();
}

void Media::refresh() {
    refreshProxies();
    scan(true, true);
    lookAtLive();
}

const MediaProbe* Media::knownProbe(const QString& path) const {
    const auto it = seen_.constFind(path);
    return it != seen_.constEnd() && it->probed ? &it->probe : nullptr;
}

void Media::probeNext() {
    std::vector<ProbeRequest> batch;
    const auto enqueue = [&](const MediaItem& item) {
        if (item.probed || item.offline || item.path.isEmpty() || probe_queued_.contains(item.path))
            return;
        if (const auto live = live_files_.constFind(item.path);
            live != live_files_.constEnd() && !live->seen)
            return; // What is learned of it is kept with its size, which is still being asked.
        probe_queued_.insert(item.path);
        seen_[item.path] = {item.bytes, item.modified, false, {}};
        batch.push_back({item.path, item.bytes, item.modified, project_gen_});
    };
    for (const QString& path : std::as_const(looked_))
        enqueue(itemFor(inner(path), path, nullptr));
    // What is on screen first, and then everything else: a smart bin asks about all of it.
    for (const MediaItem& item : std::as_const(items_))
        enqueue(item);
    for (const QString& key : std::as_const(order_))
        if (const auto it = all_.constFind(key); it != all_.constEnd())
            enqueue(*it);
    if (batch.empty())
        return;
    {
        const std::scoped_lock lock(probe_mutex_);
        // Workers pop from the back, so append in reverse priority order.
        for (auto it = batch.rbegin(); it != batch.rend(); ++it)
            probe_queue_.push_back(std::move(*it));
    }
    probe_cv_.notify_all();
}

void Media::runProbeWorker() {
    for (;;) {
        ProbeRequest req;
        {
            std::unique_lock lock(probe_mutex_);
            probe_cv_.wait(lock, [this] {
                return probe_stopping_.load(std::memory_order_relaxed) || !probe_queue_.empty();
            });
            if (probe_stopping_.load(std::memory_order_relaxed))
                return;
            req = std::move(probe_queue_.back());
            probe_queue_.pop_back();
            ++probe_active_;
        }

        const lcut::ProbeInfo info = lcut::probe(req.path.toStdString());
        MediaProbe found;
        if (!info.codec.empty() || !info.audio_codec.empty() || info.seconds > 0.0) {
            found.width = info.width;
            found.height = info.height;
            found.seconds = info.seconds;
            found.fps = info.fps;
            found.codec = QString::fromStdString(info.codec);
            found.audioCodec = QString::fromStdString(info.audio_codec);
            found.channels = info.channels;
            found.sampleRate = info.sample_rate;
            found.timecode = QString::fromStdString(info.timecode);
            found.shot = QString::fromStdString(info.shot);
            if (Media::kindOf(req.path) == QLatin1String("still"))
                found.seconds = found.fps = 0.0;
        }

        bool schedule = false;
        {
            const std::scoped_lock lock(probe_mutex_);
            --probe_active_;
            probe_done_.push_back(
                {std::move(req.path), req.bytes, req.modified, std::move(found), req.gen});
            if (!probe_delivery_scheduled_) {
                probe_delivery_scheduled_ = true;
                schedule = true;
            }
        }
        if (schedule && !probe_stopping_.load(std::memory_order_relaxed)) {
            QMetaObject::invokeMethod(this, &Media::applyPendingProbes, Qt::QueuedConnection);
        }
    }
}

void Media::applyPendingProbes() {
    std::vector<ProbeResult> batch;
    bool all_idle = false;
    {
        const std::scoped_lock lock(probe_mutex_);
        batch.swap(probe_done_);
        probe_delivery_scheduled_ = false;
        all_idle = probe_queue_.empty() && probe_active_ == 0;
    }
    if (batch.empty())
        return;

    bool selected_touched = false;
    int first_changed = count();
    int last_changed = -1;
    int changed_count = 0;
    QVector<int> changed_rows;
    changed_rows.reserve(int(batch.size()));

    for (const ProbeResult& res : batch) {
        if (res.gen != project_gen_)
            continue;
        probe_queued_.remove(res.path);
        Seen& seen = seen_[res.path];
        seen.bytes = res.bytes;
        seen.modified = res.modified;
        seen.probed = true;
        seen.probe = res.found;

        selected_touched = selected_touched || looked_.contains(res.path);
        const auto keys_it = keys_for_path_.constFind(res.path);
        if (keys_it == keys_for_path_.constEnd())
            continue;
        for (const QString& key : *keys_it) {
            if (const auto all_it = all_.find(key);
                all_it != all_.end() && all_it->bytes == res.bytes &&
                all_it->modified == res.modified) {
                all_it->probed = true;
                all_it->probe = res.found;
            }
            if (const auto row_it = row_of_key_.constFind(key); row_it != row_of_key_.constEnd()) {
                const int row = *row_it;
                if (row >= 0 && row < items_.size() && items_[row].bytes == res.bytes &&
                    items_[row].modified == res.modified) {
                    items_[row].probed = true;
                    items_[row].probe = res.found;
                    first_changed = std::min(first_changed, row);
                    last_changed = std::max(last_changed, row);
                    ++changed_count;
                    if (changed_rows.size() <= 16)
                        changed_rows.push_back(row);
                    if (key == current_)
                        selected_touched = true;
                }
            }
        }
    }

    if (changed_count > 0) {
        if (changed_rows.size() <= 16) {
            for (const int row : std::as_const(changed_rows))
                emit dataChanged(index(row), index(row));
        } else {
            emit dataChanged(index(first_changed), index(last_changed));
        }
    }
    if (selected_touched)
        emit selectedChanged();

    // The bins that ask how long or how big are filled again once probing finishes, without
    // re-reading the disk.
    if (all_idle)
        rebuildView(true);
}

QVariantMap Media::selectedItem() const {
    const QString key = looked_.isEmpty() ? current_ : looked_.back();
    const auto it = all_.constFind(key);
    if (it == all_.constEnd() && looked_.isEmpty())
        return {};
    const MediaItem item =
        it != all_.constEnd() ? *it : itemFor(inner(key), fileOf(key), nullptr);
    const QFileInfo sound(soundOf(item.key));
    return QVariantMap{
        {QStringLiteral("key"), item.key},
        {QStringLiteral("path"), item.path},
        {QStringLiteral("name"), item.name},
        {QStringLiteral("file"), QFileInfo(item.path).fileName()},
        {QStringLiteral("folder"), item.folder},
        {QStringLiteral("kind"), item.kind},
        {QStringLiteral("offline"), item.offline},
        {QStringLiteral("used"), item.used},
        {QStringLiteral("subclip"), item.said.subclip()},
        {QStringLiteral("size"), item.bytes > 0 ? human_size(item.bytes) : QString{}},
        {QStringLiteral("modified"),
         item.offline ? QString{}
                      : QDateTime::fromSecsSinceEpoch(item.modified)
                            .toString(QStringLiteral("yyyy-MM-dd hh:mm:ss"))},
        {QStringLiteral("shot"), QDateTime::fromString(item.probe.shot, Qt::ISODateWithMs)
                                     .toLocalTime()
                                     .toString(QStringLiteral("yyyy-MM-dd hh:mm:ss"))},
        {QStringLiteral("timecode"), item.probe.timecode},
        {QStringLiteral("duration"), human_duration(item.seconds())},
        {QStringLiteral("seconds"), item.probe.seconds},
        {QStringLiteral("resolution"),
         item.probe.width > 0
             ? QStringLiteral("%1x%2").arg(item.probe.width).arg(item.probe.height)
             : QString{}},
        {QStringLiteral("codec"), item.probe.codec},
        {QStringLiteral("audioCodec"), item.probe.audioCodec},
        {QStringLiteral("channels"), item.probe.channels},
        {QStringLiteral("sampleRate"), item.probe.sampleRate},
        {QStringLiteral("frameRate"),
         item.probe.fps > 0.0 ? QStringLiteral("%1 fps").arg(item.probe.fps, 0, 'f', 3)
                              : QString{}},
        {QStringLiteral("probed"), item.probed},
        {QStringLiteral("sound"), sound.fileName()},
        {QStringLiteral("proxy"), !proxyOf(item.path).isEmpty()},
        {QStringLiteral("markers"), markersOf(item.key)},
    };
}

void Media::setAutoAdvance(bool on) {
    if (on == auto_advance_)
        return;
    auto_advance_ = on;
    if (preferences_)
        preferences_->setEditPage(QStringLiteral("autoAdvance"), on);
    emit optionsChanged();
}

void Media::setProxies(bool on) {
    if (on == proxies_)
        return;
    proxies_ = on;
    if (preferences_)
        preferences_->setEditPage(QStringLiteral("proxies"), on);
    emit optionsChanged();
}

// ---- small copies ------------------------------------------------------------------------

/// How much of a small copy's name says which file it is of.
static constexpr int kProxyStem = 24;

void Media::refreshProxies() {
    existing_proxies_.clear();
    proxy_cache_.clear();
    proxies_scanned_ = true;
    if (projectDir_.isEmpty())
        return;
    const QDir dir(QStringLiteral("%1/CacheMedia/Proxies").arg(projectDir_));
    if (!dir.exists())
        return;
    // One made again with other settings has another name; the newest is the one to use.
    for (const QString& name : dir.entryList({"*.mp4", "*.mov"}, QDir::Files, QDir::Time | QDir::Reversed))
        existing_proxies_.insert(name.left(kProxyStem), name);
}

QString Media::proxyPath(const QString& path) const {
    if (projectDir_.isEmpty() || path.isEmpty())
        return {};
    // Named for the file as it is now, so a proxy of what used to be there is never found.
    const auto it = all_.constFind(path);
    qint64 bytes = 0;
    qint64 modified = 0;
    if (it != all_.constEnd()) {
        if (it->offline)
            return {};
        bytes = it->bytes;
        modified = it->modified;
    } else {
        const QFileInfo info(path);
        bytes = info.size();
        modified = info.lastModified().toSecsSinceEpoch();
    }
    if (const auto cached = proxy_cache_.constFind(path);
        cached != proxy_cache_.constEnd() && cached->bytes == bytes &&
        cached->modified == modified) {
        return cached->fullPath;
    }
    const QByteArray stamp = path.toUtf8() + '\n' + QByteArray::number(bytes) + '\n' +
                             QByteArray::number(modified);
    const QByteArray sum = QCryptographicHash::hash(stamp, QCryptographicHash::Sha256).toHex();
    const QString stem = QString::fromLatin1(sum.left(kProxyStem));
    const QString fullPath = QStringLiteral("%1/CacheMedia/Proxies/%2").arg(projectDir_, stem);
    proxy_cache_.insert(path, {bytes, modified, stem, fullPath});
    return fullPath;
}

QString Media::proxyOf(const QString& path) const {
    // Fast path: when the project has no generated proxies at all, avoid hashing and statting
    // inside model roles and timeline engine feeds.
    if (projectDir_.isEmpty() || (proxies_scanned_ && existing_proxies_.isEmpty()))
        return {};
    const QString at = proxyPath(path);
    if (at.isEmpty())
        return {};
    const auto made = existing_proxies_.constFind(at.right(kProxyStem));
    return made != existing_proxies_.constEnd()
               ? QStringLiteral("%1/CacheMedia/Proxies/%2").arg(projectDir_, *made)
               : QString{};
}

QString Media::proxyFormat() const {
    return preferences_ && preferences_->editPage().value(QStringLiteral("proxyFormat")) ==
                               QLatin1String("prores")
               ? QStringLiteral("prores")
               : QStringLiteral("h264");
}

int Media::proxyHeight() const {
    const QVariant held = preferences_ ? preferences_->editPage().value(QStringLiteral("proxyHeight"))
                                       : QVariant{};
    return held.isValid() ? std::clamp(held.toInt(), 0, 4320) : 540;
}

void Media::setProxyFormat(const QString& format) {
    if (preferences_)
        preferences_->setEditPage(QStringLiteral("proxyFormat"), format);
    emit optionsChanged();
}

void Media::setProxyHeight(int height) {
    if (preferences_)
        preferences_->setEditPage(QStringLiteral("proxyHeight"), height);
    emit optionsChanged();
}

QUrl Media::playUrl(const QString& path) const { return QUrl::fromLocalFile(playPath(path)); }

QString Media::playPath(const QString& path) const {
    const QString small = proxies_ ? proxyOf(path) : QString{};
    return small.isEmpty() ? path : small;
}

void Media::addJob(ExportJob job) {
    if (std::ranges::any_of(queue_, [&](const ExportJob& j) {
            return j.kind == job.kind && j.about == job.about && !j.kind.isEmpty() &&
                   (j.state == QLatin1String("Queued") || j.state == QLatin1String("Running"));
        }))
        return;
    job.id = QString::fromStdString(lc::Ulid::generate().to_string());
    job.state = QStringLiteral("Queued");
    queue_.push_back(std::move(job));
    emit queueChanged();
    startNextJob();
}

void Media::makeProxies() {
    int asked = 0;
    const int height = proxyHeight();
    // H.264 at 540 was the only kind there was, and has the plain name.
    const QString ending = proxyFormat() == QLatin1String("prores")
                               ? QStringLiteral("-%1.mov").arg(height)
                           : height == 540 ? QStringLiteral(".mp4")
                                           : QStringLiteral("-%1.mp4").arg(height);
    for (const QString& key : pickedKeys()) {
        const MediaItem item = all_.value(key);
        if (item.kind != QLatin1String("video") || item.offline ||
            proxyOf(item.path) == proxyPath(item.path) + ending)
            continue;
        ExportJob job;
        job.kind = QStringLiteral("proxy");
        job.source = job.about = item.path;
        job.preset = tr("Proxy");
        job.destination = proxyPath(item.path) + ending;
        job.height = height;
        QDir().mkpath(QFileInfo(job.destination).path());
        addJob(std::move(job));
        ++asked;
    }
    if (!asked)
        emit notice(tr("Every clip picked has a proxy like that, or is not a video."));
    else
        setProxies(true);
}

void Media::findScenes(const QString& key) {
    const MediaItem item = all_.value(key);
    if (item.kind != QLatin1String("video") || item.offline) {
        emit notice(tr("Scenes are found in a video."));
        return;
    }
    ExportJob job;
    job.kind = QStringLiteral("scenes");
    job.source = job.about = item.path;
    job.preset = tr("Find scenes");
    addJob(std::move(job));
}

void Media::finishScenes(const ExportJob& job) {
    if (!holds(job.about))
        return; // Another project is open by now.
    const double length = job.seconds > 0.0 ? job.seconds : running_duration_;
    std::vector<double> cuts{0.0};
    // Two cuts closer than this are one: a flash, or a dissolve seen twice.
    for (const double at : job.scenes)
        if (at - cuts.back() >= 0.5 && at < length - 0.2)
            cuts.push_back(at);
    cuts.push_back(length);
    const QString name = QFileInfo(job.about).completeBaseName();
    if (cuts.size() < 3) {
        emit notice(tr("%1 is one scene from end to end.").arg(name));
        return;
    }
    const std::string file = inner(job.about);
    ldoc::PoolCommand command;
    command.label = "Find scenes";
    command.bins = pool_.document().bins;
    ldoc::PoolBin into;
    into.id = ldoc::Id::generate();
    const QString title = tr("%1 scenes").arg(name);
    QString free = title;
    for (int n = 2; nameTaken(free, {}, {}); ++n)
        free = QStringLiteral("%1 (%2)").arg(title).arg(n);
    into.name = free.toStdString();
    for (std::size_t i = 0; i + 1 < cuts.size(); ++i) {
        ldoc::PoolClip part;
        part.file = file;
        part.name = tr("%1 scene %2").arg(name).arg(i + 1).toStdString();
        part.in = cuts[i];
        part.out = cuts[i + 1];
        const std::string made = file + "#" + ldoc::Id::generate().to_string();
        command.clips[made] = std::move(part);
        into.items.push_back(made);
    }
    command.bins->push_back(into);
    if (change(std::move(command)))
        emit notice(tr("Found %1 scenes in %2.").arg(cuts.size() - 1).arg(name));
}

QStringList Media::presets() const {
    QStringList names;
    for (const Preset& p : kPresets)
        names << QString::fromLatin1(p.name);
    return names;
}

QVariantList Media::queue() const {
    QVariantList rows;
    for (const ExportJob& job : queue_) {
        rows.append(QVariantMap{{QStringLiteral("id"), job.id},
                                {QStringLiteral("name"), QFileInfo(job.source).fileName()},
                                {QStringLiteral("destination"), job.destination},
                                {QStringLiteral("preset"), job.preset},
                                {QStringLiteral("state"), job.state},
                                {QStringLiteral("progress"), job.progress},
                                {QStringLiteral("error"), job.error}});
    }
    return rows;
}

QString Media::freeDestination(const QString& name, const QString& suffix) const {
    const QDir exports(QDir(projectDir_).filePath(QStringLiteral("Exports")));
    QDir().mkpath(exports.path());
    // Never silently overwrite: an export that replaces last week's master because the names
    // matched is not something the operator can get back. Nor what is queued to be made.
    const auto taken = [&](const QString& path) {
        return QFileInfo::exists(path) ||
               std::any_of(queue_.begin(), queue_.end(), [&](const ExportJob& job) {
                   return job.destination == path && (job.state == QLatin1String("Queued") ||
                                                      job.state == QLatin1String("Running"));
               });
    };
    QString destination = exports.filePath(name + QLatin1Char('.') + suffix);
    for (int n = 2; taken(destination); ++n)
        destination = exports.filePath(QStringLiteral("%1 (%2).%3").arg(name).arg(n).arg(suffix));
    return destination;
}

QString Media::enqueueTimeline(Delivery delivery, const QString& name) {
    const DeliveryFormat* format = delivery_format(delivery.format);
    if (!format)
        return {};
    if (projectDir_.isEmpty()) {
        emit notice(tr("Open a project before exporting; its Exports folder is where the file "
                       "would go."));
        return {};
    }
    ExportJob job;
    job.id = QString::fromStdString(lc::Ulid::generate().to_string());
    job.destination = freeDestination(name, QLatin1String(format->suffix));
    job.source = job.destination;
    job.preset = tr(format->title);
    job.state = QStringLiteral("Queued");
    job.seconds = delivery.seconds();
    delivery.destination = job.destination + QStringLiteral(".part");
    job.plan = delivery.destination + QStringLiteral(".json");
    QFile plan(job.plan);
    const QByteArray text = delivery.json();
    if (!plan.open(QIODevice::WriteOnly) || plan.write(text) != text.size()) {
        emit notice(tr("The export could not be written into the project's Exports folder."));
        return {};
    }
    plan.close();
    const QString id = job.id;
    queue_.push_back(std::move(job));
    emit queueChanged();
    startNextJob();
    return id;
}

void Media::enqueue(const QString& sourcePath, const QString& preset) {
    const Preset* recipe = preset_named(preset);
    if (!recipe) {
        emit notice(tr("There is no export preset called '%1'.").arg(preset));
        return;
    }
    if (projectDir_.isEmpty()) {
        emit notice(tr("Open a project before exporting; its Exports folder is where the file "
                       "would go."));
        return;
    }
    const QString destination = freeDestination(QFileInfo(sourcePath).completeBaseName(),
                                                QLatin1String(recipe->suffix));

    ExportJob job;
    job.id = QString::fromStdString(lc::Ulid::generate().to_string());
    job.source = sourcePath;
    job.destination = destination;
    job.preset = preset;
    job.state = QStringLiteral("Queued");
    queue_.push_back(std::move(job));
    emit queueChanged();
    startNextJob();
}

void Media::enqueuePicked(const QString& preset) {
    QStringList files; // Two parts of one file are still one file.
    for (const QString& key : pickedKeys())
        if (const QString file = fileOf(key); !files.contains(file))
            files << file;
    for (const QString& file : std::as_const(files))
        enqueue(file, preset);
}

void Media::cancelJob(const QString& id) {
    for (ExportJob& job : queue_) {
        if (job.id != id)
            continue;
        if (job.state == QLatin1String("Queued")) {
            job.state = QStringLiteral("Cancelled");
            if (!job.plan.isEmpty())
                QFile::remove(job.plan);
            emit queueChanged();
            return;
        }
        if (job.state == QLatin1String("Running") && running_) {
            // terminate() first: ffmpeg closes its output file on SIGTERM, so the partial is a
            // readable file rather than a truncated one, and it is removed either way.
            job.cancelled = true;
#ifdef Q_OS_WIN
            // Neither has a window to be told by. An export of a timeline looks at its standard
            // input, and takes its own ffmpeg with it.
            if (!job.plan.isEmpty())
                running_->write("q");
            else
                running_->kill();
#else
            running_->terminate();
#endif
            if (!running_->waitForFinished(3000))
                running_->kill();
        }
        return;
    }
}

void Media::clearFinished() {
    const auto was = queue_.size();
    queue_.erase(std::remove_if(queue_.begin(), queue_.end(),
                                [](const ExportJob& job) {
                                    return job.state != QLatin1String("Queued") &&
                                           job.state != QLatin1String("Running");
                                }),
                 queue_.end());
    if (queue_.size() != was)
        emit queueChanged();
}

/// What ffmpeg is told to turn one file into another.
static QStringList conversion(const Preset& recipe, const QString& source,
                              const QString& destination) {
    const QString card =
        recipe.card[0] != '\0' ? card_encoder(QLatin1String(recipe.card)) : QString{};

    QStringList args{QStringLiteral("-hide_banner"), QStringLiteral("-y")};
    args << decoded_on_card(card) << QStringLiteral("-i") << source;

    const bool audio_only = QLatin1String(recipe.suffix) == QLatin1String("wav");
    if (audio_only) {
        args << QStringLiteral("-vn");
    } else if (recipe.video[0] == '\0') {
        // Remux: the streams are copied, which is why this takes seconds rather than minutes.
        args << QStringLiteral("-c:v") << QStringLiteral("copy");
    } else {
        const bool prores = QLatin1String(recipe.card) == QLatin1String("prores");
        if (card.isEmpty() || prores)
            args << QStringLiteral("-c:v") << (card.isEmpty() ? QString::fromLatin1(recipe.video) : card);
        if (prores)
            args << QStringLiteral("-profile:v") << QStringLiteral("3");
        else if (!card.isEmpty())
            args << on_card(card, "p5", "21", "61");
        else
            args << QStringLiteral("-crf") << QStringLiteral("21")
                 << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p");
    }

    if (QLatin1String(recipe.card) == QLatin1String("hevc"))
        args << QStringLiteral("-tag:v") << QStringLiteral("hvc1"); // Or no Mac shows a picture.

    if (recipe.audio[0] == '\0')
        args << QStringLiteral("-c:a") << QStringLiteral("copy");
    else
        args << QStringLiteral("-c:a") << QString::fromLatin1(recipe.audio);

    if (QLatin1String(recipe.suffix) == QLatin1String("mp4"))
        args << QStringLiteral("-movflags") << QStringLiteral("+faststart");

    // The container is named rather than inferred: the file being written ends in `.part`,
    // which ffmpeg has never heard of, so without this nothing is written at all.
    args << QStringLiteral("-f")
         << (QLatin1String(recipe.suffix) == QLatin1String("mkv")
                 ? QStringLiteral("matroska")
                 : QString::fromLatin1(recipe.suffix))
         << QStringLiteral("-progress") << QStringLiteral("pipe:1")
         << QStringLiteral("-nostats") << destination;
    return args;
}

/// Small enough to play without trying, with a frame to start from twice a second so that it can
/// be scrubbed. Every frame of the original is in it at the time it had, so a cut made on one is
/// the same cut on the other.
static QStringList small_copy(const QString& source, const QString& destination, bool prores,
                              int height) {
    const QString card = card_encoder(prores ? QStringLiteral("prores") : QStringLiteral("h264"));
    QStringList args = QStringList{"-hide_banner", "-nostdin", "-y"} +
                       (prores && card.isEmpty() ? QStringList{} : decoded_on_card(card));
    args << "-i" << source << "-map" << "0:v:0" << "-map" << "0:a?" << "-vf"
         << QStringLiteral("scale=-2:'min(%1,ih)',format=%2")
                .arg(height > 0 ? QString::number(height) : QStringLiteral("trunc(ih/2)*2"),
                     !prores          ? QStringLiteral("yuv420p")
                     : card.isEmpty() ? QStringLiteral("yuv422p10le")
                                      : QStringLiteral("p210le"))
         << "-fps_mode" << "passthrough";
    if (prores)
        // Profile 0 is the one Apple named Proxy.
        args << "-c:v" << (card.isEmpty() ? QStringLiteral("prores_ks") : card) << "-profile:v" << "0"
             << "-c:a" << "pcm_s16le" << "-f" << "mov";
    else
        args << "-g" << "15"
             << (card.isEmpty() ? QStringList{"-c:v", "libx264", "-preset", "veryfast", "-crf", "25"}
                                : on_card(card, "p3", "27", "50"))
             << "-c:a" << "aac" << "-b:a" << "160k" << "-movflags" << "+faststart" << "-f" << "mp4";
    return args << "-progress" << "pipe:1" << "-nostats" << destination;
}

/// Print when the picture becomes another picture. Judged small: a cut is a cut at any size.
static QStringList scene_search(const QString& source) {
    return {"-hide_banner", "-nostdin", "-i", source, "-map", "0:v:0", "-vf",
            "scale=320:-2,select='gt(scene,0.3)',metadata=print:file=-", "-progress", "pipe:1",
            "-nostats", "-f", "null", "-"};
}

void Media::startNextJob() {
    if (running_)
        return;
    const auto next = std::find_if(queue_.begin(), queue_.end(), [](const ExportJob& job) {
        return job.state == QLatin1String("Queued");
    });
    if (next == queue_.end())
        return;

    const Preset* recipe = preset_named(next->preset);
    const bool timeline = !next->plan.isEmpty();
    const bool proxy = next->kind == QLatin1String("proxy");
    const bool scenes = next->kind == QLatin1String("scenes");
    if (!recipe && !timeline && !proxy && !scenes) {
        next->state = QStringLiteral("Failed");
        next->error = tr("unknown preset");
        emit queueChanged();
        return;
    }

    next->state = QStringLiteral("Running");
    running_id_ = next->id;
    running_destination_ = next->destination;
    running_partial_ = next->destination + QStringLiteral(".part");
    running_duration_ = next->seconds;
    if (const auto it = all_.constFind(next->source); it != all_.constEnd())
        running_duration_ = it->probe.seconds;
    // Not in the table, or not probed yet: ask directly, so the progress bar is a real fraction
    // rather than a spinner. One blocking probe at the start of a job that will run for minutes.
    if (running_duration_ <= 0.0 && !timeline)
        running_duration_ = probe_asset(next->source).duration;

    next->seconds = running_duration_;

    const QStringList args = timeline ? QStringList{QStringLiteral("--deliver"), next->plan}
                             : proxy  ? small_copy(next->source, running_partial_,
                                                   next->destination.endsWith(QLatin1String(".mov")),
                                                   next->height)
                             : scenes ? scene_search(next->source)
                                      : conversion(*recipe, next->source, running_partial_);

    running_ = std::make_unique<QProcess>();
    running_->setProcessChannelMode(QProcess::ForwardedErrorChannel);

    connect(running_.get(), &QProcess::readyReadStandardOutput, this, [this] {
        // `-progress pipe:1` prints `key=value` lines; `out_time_ms` is the one that moves.
        const QString text = QString::fromUtf8(running_->readAllStandardOutput());
        for (const auto& line : text.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
            if (const auto at = line.indexOf(QLatin1String("pts_time:")); at >= 0) {
                for (ExportJob& job : queue_)
                    if (job.id == running_id_)
                        job.scenes.push_back(line.mid(at + 9).trimmed().toDouble());
                continue;
            }
            if (!line.startsWith(QLatin1String("out_time_ms=")))
                continue;
            const double seconds = line.mid(12).trimmed().toDouble() / 1'000'000.0;
            if (running_duration_ <= 0.0)
                continue;
            for (ExportJob& job : queue_) {
                if (job.id != running_id_)
                    continue;
                job.progress = std::clamp(seconds / running_duration_, 0.0, 1.0);
                emit queueChanged();
            }
        }
    });

    connect(running_.get(), &QProcess::finished, this,
            [this](int code, QProcess::ExitStatus status) {
                if (status == QProcess::NormalExit && code == 0) {
                    finishJob(QStringLiteral("Done"), {});
                } else {
                    // A cancel terminated it, which is not a failure to report as one.
                    const bool cancelled =
                        std::any_of(queue_.begin(), queue_.end(), [this](const ExportJob& job) {
                            return job.id == running_id_ && job.cancelled;
                        });
                    finishJob(cancelled ? QStringLiteral("Cancelled") : QStringLiteral("Failed"),
                              cancelled ? QString{}
                                        : tr("the exporter stopped with code %1").arg(code));
                }
            });

    connect(running_.get(), &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            finishJob(QStringLiteral("Failed"), tr("ffmpeg could not be started"));
    });

    emit queueChanged();
    running_->start(timeline ? QCoreApplication::applicationFilePath() : QStringLiteral("ffmpeg"),
                    args);
}

void Media::finishJob(const QString& state, const QString& error) {
    if (!running_)
        return;
    for (const ExportJob& job : queue_)
        if (job.id == running_id_ && !job.plan.isEmpty()) {
            QFile::remove(job.plan);
            QFile::remove(running_partial_ + QStringLiteral(".pcm"));
        }
    if (const auto job = std::ranges::find(queue_, running_id_, &ExportJob::id);
        job != queue_.end() && job->kind == QLatin1String("scenes")) {
        job->state = state;
        job->error = error;
        job->progress = 1.0;
        const ExportJob done = *job;
        running_.reset();
        running_id_.clear();
        emit queueChanged();
        if (state == QLatin1String("Done"))
            finishScenes(done);
        startNextJob();
        return;
    }

    // Renamed into place only on success, so a failed or cancelled export never leaves a file
    // that looks like a finished one.
    if (state == QLatin1String("Done")) {
        QFile::remove(running_destination_);
        if (!QFile::rename(running_partial_, running_destination_)) {
            for (ExportJob& job : queue_) {
                if (job.id == running_id_) {
                    job.state = QStringLiteral("Failed");
                    job.error = tr("the finished file could not be moved into Exports");
                }
            }
            QFile::remove(running_partial_);
            running_.reset();
            emit queueChanged();
            startNextJob();
            return;
        }
    } else {
        QFile::remove(running_partial_);
    }

    for (ExportJob& job : queue_) {
        if (job.id != running_id_)
            continue;
        job.state = state;
        job.error = error;
        job.progress = state == QLatin1String("Done") ? 1.0 : job.progress;
        if (job.kind == QLatin1String("proxy") && state == QLatin1String("Done"))
            QMetaObject::invokeMethod(
                this,
                [this, made = QFileInfo(job.destination)] {
                    // It takes the place of whatever was made for the same clip before.
                    const QString stem = made.fileName().left(kProxyStem);
                    for (const QFileInfo& old : made.dir().entryInfoList({stem + "*.mp4", stem + "*.mov"}))
                        if (old != made)
                            QFile::remove(old.filePath());
                    refreshProxies();
                    scan(false, false);
                    if (!items_.isEmpty())
                        emit dataChanged(index(0), index(count() - 1), {ProxyRole});
                    emit optionsChanged();
                },
                Qt::QueuedConnection);
    }
    if (!error.isEmpty())
        emit notice(tr("Export failed: %1").arg(error));

    running_.reset();
    running_id_.clear();
    emit queueChanged();
    startNextJob();
}

} // namespace munkicast::ui
