// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The media pool's side of `Media`: which clips there are, what is said about them, the bins
// they are in, and which of them are on screen. Making things from them is in media.cpp.

#include "media.hpp"

#include "assetcache.hpp"
#include "clipart.hpp"
#include "copier.hpp"
#include "edit.hpp"

#include <QCollator>
#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QPointer>
#include <QStandardPaths>
#include <QThreadPool>
#include <QUrl>

#include <lcore/atomic_file.hpp>
#include <lcut/sync.hpp>
#include <ldoc/project.hpp>

#include <algorithm>
#include <array>
#include <map>

namespace munkicast::ui {
namespace {

using ldoc::PoolBin;
using ldoc::PoolClip;
using ldoc::PoolCommand;

constexpr QLatin1String kStock("stock:");
constexpr QLatin1String kKeyword("keyword:");
constexpr QLatin1String kLive("live:");
/// Imported copies land here. It is not a bin, but what is in it is in the pool.
constexpr QLatin1String kCopies("SourceMedia");

QString qstr(const std::string& s) { return QString::fromStdString(s); }
QString qid(const ldoc::Id& id) { return id.is_nil() ? QString{} : qstr(id.to_string()); }
ldoc::Id toId(const QString& s) {
    return ldoc::Id::parse(s.toStdString()).value_or(ldoc::Id{});
}

/// The sources that play files, in the order their bins are listed.
struct LiveKind {
    const char* type;
    const char* name;
};
constexpr std::array kLiveKinds = {LiveKind{"source.media", QT_TRANSLATE_NOOP("Media", "Media")},
                                   LiveKind{"source.image", QT_TRANSLATE_NOOP("Media", "Images")},
                                   LiveKind{"source.playlist", QT_TRANSLATE_NOOP("Media", "Playlists")},
                                   LiveKind{"source.slideshow", QT_TRANSLATE_NOOP("Media", "Slide Shows")}};

QString liveName(const QString& type) {
    const auto kind = std::ranges::find(kLiveKinds, type, [](const LiveKind& k) {
        return QString::fromLatin1(k.type);
    });
    return kind == kLiveKinds.end() ? type : Media::tr(kind->name);
}

bool isSystem(const QString& id) {
    return std::ranges::any_of(ldoc::system_bin_folders(),
                               [&](const std::string& f) { return id == qstr(f); });
}

std::vector<ldoc::PoolRule> toRules(const QVariantList& rows) {
    std::vector<ldoc::PoolRule> out;
    for (const QVariant& row : rows) {
        const QVariantMap m = row.toMap();
        out.push_back({m.value(QStringLiteral("field")).toString().toStdString(),
                       m.value(QStringLiteral("op")).toString().toStdString(),
                       m.value(QStringLiteral("value")).toString().toStdString()});
    }
    return out;
}

QVariantList fromRules(const std::vector<ldoc::PoolRule>& rules) {
    QVariantList out;
    for (const ldoc::PoolRule& r : rules)
        out.append(QVariantMap{{QStringLiteral("field"), qstr(r.field)},
                               {QStringLiteral("op"), qstr(r.op)},
                               {QStringLiteral("value"), qstr(r.value)}});
    return out;
}

/// Where a file that is not where it was is now, if the project was moved with it inside: the
/// longest end of the old path that names something here, down to a folder and a file.
QString homeOf(const QString& project, const QString& was) {
    const QStringList parts = was.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (qsizetype from = 1; from + 2 <= parts.size(); ++from) {
        const QString here = QDir(project).filePath(parts.mid(from).join(QLatin1Char('/')));
        if (QFileInfo::exists(here))
            return here;
    }
    return was;
}

std::filesystem::path sharedFile() {
    return std::filesystem::path(
               QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation).toStdString()) /
           "shared-bins.json";
}

} // namespace

double MediaItem::seconds() const {
    return said.subclip() ? *said.out - *said.in : probe.seconds;
}

// ---- names -------------------------------------------------------------------------------

std::string Media::inner(const QString& key) const {
    const QString home = projectDir_ + QLatin1Char('/');
    return (!projectDir_.isEmpty() && key.startsWith(home) ? key.mid(home.size()) : key)
        .toStdString();
}

QString Media::outer(const std::string& key) const {
    const QString k = qstr(key);
    return QDir::isAbsolutePath(k) || projectDir_.isEmpty() ? k
                                                            : projectDir_ + QLatin1Char('/') + k;
}

QString Media::fileOf(const QString& key) const {
    return outer(pool_.document().file_of(inner(key)));
}

QString Media::nameOf(const QString& key) const {
    const PoolClip* c = said(key);
    return c && !c->name.empty() ? qstr(c->name) : QFileInfo(fileOf(key)).fileName();
}

const PoolClip* Media::said(const QString& key) const {
    const auto& clips = pool_.document().clips;
    const auto it = clips.find(inner(key));
    return it == clips.end() ? nullptr : &it->second;
}

QString Media::soundOf(const QString& key) const {
    const PoolClip* c = said(key);
    return c && !c->sound.empty() ? outer(c->sound) : QString{};
}

QVariantList Media::markersOf(const QString& key) const {
    QVariantList out;
    if (const PoolClip* c = said(key))
        for (const ldoc::PoolMarker& m : c->markers)
            out.append(QVariantMap{
                {QStringLiteral("id"), qid(m.id)},
                {QStringLiteral("at"), m.at},
                {QStringLiteral("name"), qstr(m.name)},
                {QStringLiteral("color"), QStringLiteral("#%1").arg(m.color, 6, 16, QLatin1Char('0'))}});
    return out;
}

Edit* Media::edit() const {
    auto* engine = qmlEngine(this);
    return engine ? engine->singletonInstance<Edit*>("MunkiCast", "Edit") : nullptr;
}

// ---- the file it is kept in --------------------------------------------------------------

void Media::loadPool() {
    pool_ = {};
    pool_locked_.clear();
    shared_text_.clear();
    ldoc::Pool pool;
    const std::filesystem::path dir{projectDir_.toStdString()};
    if (projectDir_.isEmpty() || !ldoc::is_project(dir))
        return;
    const auto refuse = [this](const QString& file, const std::string& why) {
        // Nothing is written over what could not be read: it may be all there is of somebody's
        // work, and a hand may yet mend it.
        pool_locked_ = tr("%1 could not be read, so the pool will not be changed: %2")
                           .arg(file, qstr(why));
        QMetaObject::invokeMethod(this, [this] { emit notice(pool_locked_); },
                                  Qt::QueuedConnection);
    };
    if (const auto file = dir / "Media.json"; std::filesystem::exists(file)) {
        const auto text = lc::read_file(file);
        auto read = text ? ldoc::pool_from_json(*text)
                         : std::expected<ldoc::Pool, std::string>(std::unexpected(text.error()));
        if (read)
            pool = std::move(*read);
        else
            refuse(QStringLiteral("Media.json"), read.error());
    } else if (const auto manifest = ldoc::load_manifest(dir)) {
        // The bins as an older build kept them: all at the top, and every path in full.
        for (const ldoc::Bin& old : manifest->bins) {
            PoolBin b;
            b.id = old.id;
            b.name = old.name;
            for (const std::string& item : old.items) {
                const QString was = qstr(item);
                b.items.push_back(
                    inner(QFileInfo::exists(was) ? was : homeOf(projectDir_, was)));
            }
            pool.bins.push_back(std::move(b));
        }
    }
    if (const auto text = lc::read_file(sharedFile())) {
        if (auto shared = ldoc::pool_from_json(*text)) {
            shared_text_ = *text;
            for (PoolBin& b : shared->bins) {
                if (pool.bin(b.id))
                    continue;
                b.shared = true;
                for (std::string& item : b.items)
                    item = inner(qstr(item));
                pool.bins.push_back(std::move(b));
            }
        } else {
            refuse(qstr(sharedFile().string()), shared.error());
        }
    }
    pool_ = ldoc::PoolHistory{std::move(pool)};
    pool_dirty_ = false;
}

void Media::scheduleSave() {
    if (projectDir_.isEmpty() || !pool_locked_.isEmpty())
        return;
    pool_dirty_ = true;
    save_timer_.start();
}

void Media::dispatchSave() {
    save_timer_.stop();
    if (!pool_dirty_ || projectDir_.isEmpty() || !pool_locked_.isEmpty())
        return;
    pool_dirty_ = false;
    SaveRequest req;
    req.dir = std::filesystem::path{projectDir_.toStdString()};
    req.shared_file = sharedFile();
    req.pool = pool_.document();
    req.gen = project_gen_;
    // In full: another project's idea of "Clips/a.mov" is not this one's. And only when changed
    // here: another copy of the program may have written to that file since it was read.
    ldoc::Pool shared;
    for (const PoolBin& b : req.pool.bins)
        if (b.shared) {
            shared.bins.push_back(b);
            for (std::string& item : shared.bins.back().items)
                item = outer(item).toStdString();
        }
    if (std::string text = ldoc::pool_to_json(shared, true);
        text != shared_text_ && !(shared_text_.empty() && shared.bins.empty())) {
        shared_text_ = text;
        req.shared = std::move(text);
    }
    {
        const std::scoped_lock lock(save_mutex_);
        if (!req.shared && save_pending_)
            req.shared = std::move(save_pending_->shared);
        save_pending_ = std::move(req);
    }
    save_cv_.notify_one();
}

void Media::flushSave(bool wait_for_disk) {
    save_timer_.stop();
    if (pool_dirty_ && !projectDir_.isEmpty() && pool_locked_.isEmpty())
        dispatchSave();
    if (!wait_for_disk)
        return;
    std::unique_lock lock(save_mutex_);
    save_cv_.wait(lock, [this] { return !save_pending_.has_value() && !save_writing_; });
}

void Media::runSaveWorker() {
    for (;;) {
        SaveRequest req;
        {
            std::unique_lock lock(save_mutex_);
            save_cv_.wait(lock, [this] { return save_stopping_ || save_pending_.has_value(); });
            if (save_stopping_ && !save_pending_.has_value())
                return;
            req = std::move(*save_pending_);
            save_pending_.reset();
            save_writing_ = true;
        }

        auto written = lc::write_atomic(req.dir / "Media.json", ldoc::pool_to_json(req.pool));
        if (written && req.shared) {
            std::error_code ec;
            std::filesystem::create_directories(req.shared_file.parent_path(), ec);
            written = lc::write_atomic(req.shared_file, *req.shared);
        }

        const bool ok = written.has_value();
        const QString err = ok ? QString{} : qstr(written.error());
        const std::uint64_t gen = req.gen;
        const bool shared_failed = !ok && req.shared;
        {
            const std::scoped_lock lock(save_mutex_);
            save_writing_ = false;
        }
        save_cv_.notify_all();

        QMetaObject::invokeMethod(
            this,
            [this, ok, err, gen, shared_failed] {
                if (ok) {
                    if (gen == project_gen_)
                        pool_.note_saved();
                } else {
                    emit notice(tr("The media pool could not be saved: %1").arg(err));
                    // Tried again with the next change, and on the way out.
                    if (gen == project_gen_) {
                        pool_dirty_ = true;
                        if (shared_failed)
                            shared_text_ = " "; // Not what is on the disk, so written again.
                    }
                }
            },
            Qt::QueuedConnection);
    }
}

bool Media::change(PoolCommand command, const QString& gesture, bool suppress_selection) {
    if (projectDir_.isEmpty() ||
        !ldoc::is_project(std::filesystem::path{projectDir_.toStdString()})) {
        emit notice(tr("Open a project first."));
        return false;
    }
    if (!pool_locked_.isEmpty()) {
        emit notice(pool_locked_);
        return false;
    }
    // Check whether this edit only touches metadata on clips already in `all_`, so rating and
    // tagging skip rebuilding `all_` or touching disk.
    bool metadata_only = !command.bins.has_value();
    bool keywords_touched = false;
    QStringList touched_keys;
    QVector<MediaItem> before_items;
    if (metadata_only) {
        touched_keys.reserve(int(command.clips.size()));
        const auto& prev_clips = pool_.document().clips;
        for (const auto& [k, v] : command.clips) {
            const QString key = outer(k);
            const auto all_it = all_.constFind(key);
            if (!v.has_value() || all_it == all_.constEnd() || live_only_.contains(key)) {
                metadata_only = false;
                break;
            }
            // An offline clip that is no longer tagged may leave `all_`; rebuild fully for that.
            if (all_it->offline && !v->subclip() && !v->tagged() && v->markers.empty()) {
                metadata_only = false;
                break;
            }
            const auto prev_it = prev_clips.find(k);
            // Another part of the file is another count of where it is used.
            if (v->subclip() && prev_it != prev_clips.end() &&
                (prev_it->second.in != v->in || prev_it->second.out != v->out)) {
                metadata_only = false;
                break;
            }
            if (prev_it == prev_clips.end() ? !v->keywords.empty()
                                            : prev_it->second.keywords != v->keywords)
                keywords_touched = true;
            touched_keys.push_back(key);
        }
        if (metadata_only && !keywords_touched) {
            before_items.reserve(touched_keys.size());
            for (const QString& key : std::as_const(touched_keys))
                before_items.push_back(all_.value(key));
        }
    }
    const bool had_undo = pool_.can_undo();
    const bool had_redo = pool_.can_redo();
    if (const auto done = pool_.run(command, gesture.toStdString()); !done) {
        emit notice(tr("That cannot be done: %1.").arg(qstr(done.error())));
        return false;
    }
    scheduleSave();
    if (!metadata_only || keywords_touched)
        invalidateMetaCaches();
    bool counts_changed = false;
    bool emitted_bins = false;
    if (metadata_only) {
        const auto& clips = pool_.document().clips;
        for (const QString& key : std::as_const(touched_keys)) {
            MediaItem& item = all_[key];
            const auto it = clips.find(inner(key));
            if (it != clips.end()) {
                item.said = it->second;
                if (!item.said.name.empty())
                    item.name = qstr(item.said.name);
                else if (const auto di = disk_index_.constFind(item.path);
                         di != disk_index_.constEnd())
                    item.name = disk_files_[*di].name;
                else
                    item.name = QFileInfo(item.path).fileName();
            }
        }
        if (!keywords_touched) {
            // Delta-update stock and smart bin counts from only the touched clips rather than
            // re-evaluating every rule across the entire pool.
            const qint64 today_epoch = QDate::currentDate().startOfDay().toSecsSinceEpoch();
            const auto& stocks = ldoc::stock_bins();
            const auto& pool_bins = pool_.document().bins;
            for (int i = 0; i < touched_keys.size(); ++i) {
                const ldoc::ClipFacts bf = factsOf(before_items[i], today_epoch);
                const ldoc::ClipFacts af = factsOf(all_[touched_keys[i]], today_epoch);
                for (const ldoc::StockBin& s : stocks) {
                    const int d = (ldoc::matches(s.bin, af) ? 1 : 0) -
                                  (ldoc::matches(s.bin, bf) ? 1 : 0);
                    if (d != 0) {
                        counts_[kStock + qstr(s.key)] += d;
                        counts_changed = true;
                    }
                }
                for (const PoolBin& b : pool_bins) {
                    if (!b.smart)
                        continue;
                    const int d =
                        (ldoc::matches(b, af) ? 1 : 0) - (ldoc::matches(b, bf) ? 1 : 0);
                    if (d != 0) {
                        counts_[qid(b.id)] += d;
                        counts_changed = true;
                    }
                }
            }
            const bool looking = !filter_.trimmed().isEmpty() || !rules_.empty();
            const bool open_dynamic = open_bin_.startsWith(kStock) ||
                                      open_bin_.startsWith(kKeyword) ||
                                      (bin(open_bin_) && bin(open_bin_)->smart);
            const bool sort_affected =
                !sort_key_.isEmpty() && sort_key_ != QLatin1String("duration") &&
                sort_key_ != QLatin1String("modified") && sort_key_ != QLatin1String("size") &&
                sort_key_ != QLatin1String("resolution") && sort_key_ != QLatin1String("fps") &&
                sort_key_ != QLatin1String("folder") && sort_key_ != QLatin1String("kind") &&
                sort_key_ != QLatin1String("codec") && sort_key_ != QLatin1String("audioCodec") &&
                sort_key_ != QLatin1String("timecode") && sort_key_ != QLatin1String("used");
            if (!looking && !open_dynamic && !sort_affected) {
                for (const QString& key : std::as_const(touched_keys)) {
                    if (const int r = row_of_key_.value(key, -1); r >= 0 && r < items_.size()) {
                        items_[r] = all_[key];
                        emit dataChanged(index(r), index(r));
                    }
                }
            } else {
                rebuildView(false);
            }
        } else {
            counts_changed = rebuildView(true);
            emitted_bins = counts_changed;
        }
    } else {
        rebuildAllFromDiskAndPool();
        counts_changed = rebuildView(true);
        emitted_bins = counts_changed;
        probeNext();
    }
    const bool history_flipped = (had_undo != pool_.can_undo()) || (had_redo != pool_.can_redo());
    if (!emitted_bins && (!metadata_only || keywords_touched || counts_changed || history_flipped)) {
        invalidateMetaCaches();
        emit binsChanged();
    }
    if (!suppress_selection) {
        emit saidChanged();
        emit selectedChanged();
    }
    return true;
}

bool Media::say(const char* label, const QStringList& keys,
                const std::function<void(PoolClip&)>& what, const QString& gesture,
                bool suppress_selection) {
    PoolCommand command;
    command.label = label;
    for (const QString& key : keys) {
        const PoolClip* held = said(key);
        PoolClip next = held ? *held : PoolClip{};
        if (!next.bytes && !next.subclip()) {
            if (const auto it = all_.constFind(key); it != all_.constEnd() && it->bytes > 0)
                next.bytes = static_cast<std::uint64_t>(it->bytes);
            else
                next.bytes = static_cast<std::uint64_t>(QFileInfo(fileOf(key)).size());
        }
        what(next);
        if (!held || next != *held)
            command.clips[inner(key)] = std::move(next);
    }
    return !command.clips.empty() && change(std::move(command), gesture, suppress_selection);
}

void Media::undo() {
    if (!pool_.undo())
        return;
    scheduleSave();
    invalidateMetaCaches();
    if (!open_bin_.isEmpty() && openPlace().isEmpty())
        open_bin_.clear();
    rebuildAllFromDiskAndPool();
    rebuildView(true);
    invalidateMetaCaches();
    emit binsChanged();
    emit saidChanged();
    emit selectedChanged();
}

void Media::redo() {
    if (!pool_.redo())
        return;
    scheduleSave();
    invalidateMetaCaches();
    if (!open_bin_.isEmpty() && openPlace().isEmpty())
        open_bin_.clear();
    rebuildAllFromDiskAndPool();
    rebuildView(true);
    invalidateMetaCaches();
    emit binsChanged();
    emit saidChanged();
    emit selectedChanged();
}

// ---- what there is -----------------------------------------------------------------------

void Media::invalidateMetaCaches() {
    keywords_stale_ = true;
    bins_stale_ = true;
    tree_stale_ = true;
}

MediaItem Media::itemFor(const std::string& key, const QString& path,
                         const DiskFile* cached_disk) const {
    MediaItem item;
    item.key = outer(key);
    item.path = path;
    if (cached_disk) {
        item.name = cached_disk->name;
        item.folder = cached_disk->folder;
        item.kind = cached_disk->kind;
        item.offline = false;
        item.bytes = cached_disk->bytes;
        item.modified = cached_disk->modified;
    } else if (const auto live = live_files_.constFind(path); live != live_files_.constEnd()) {
        const QFileInfo info(path);
        item.name = info.fileName();
        item.folder = info.dir().dirName();
        item.kind = kindOf(path);
        item.offline = !live->present;
        item.bytes = live->bytes;
        item.modified = live->modified;
    } else {
        const QFileInfo info(path);
        item.name = info.fileName();
        item.folder = info.dir().dirName();
        item.kind = kindOf(path);
        item.offline = !info.isFile() || !info.isReadable();
        if (!item.offline) {
            item.bytes = info.size();
            item.modified = info.lastModified().toSecsSinceEpoch();
        }
    }
    // Only while the file is unchanged: a recording still being written grows, and its old
    // length would be a lie the table kept repeating.
    if (const auto seen = seen_.constFind(path);
        seen != seen_.constEnd() && seen->probed &&
        (item.offline || (seen->bytes == item.bytes && seen->modified == item.modified))) {
        item.probed = true;
        item.probe = seen->probe;
    }
    const auto& clips = pool_.document().clips;
    if (const auto it = clips.find(key); it != clips.end()) {
        item.said = it->second;
        if (!item.said.name.empty())
            item.name = qstr(item.said.name);
        if (item.offline)
            item.bytes = static_cast<qint64>(item.said.bytes);
    }
    return item;
}

namespace {
/// Copy a QString into a reused UTF-8 std::string without heap allocation for ASCII text.
void assign_utf8(std::string& dst, const QString& src) {
    const QChar* data = src.constData();
    const qsizetype n = src.size();
    bool ascii = true;
    for (qsizetype i = 0; i < n; ++i) {
        if (data[i].unicode() > 0x7F) {
            ascii = false;
            break;
        }
    }
    if (ascii) {
        dst.resize(static_cast<std::size_t>(n));
        for (qsizetype i = 0; i < n; ++i)
            dst[static_cast<std::size_t>(i)] = static_cast<char>(data[i].unicode());
        return;
    }
    const QByteArray utf8 = src.toUtf8();
    dst.assign(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

void fill_facts(const MediaItem& item, qint64 today_epoch, ldoc::ClipFacts& f) {
    assign_utf8(f.name, item.name);
    assign_utf8(f.folder, item.folder);
    assign_utf8(f.kind, item.kind);
    assign_utf8(f.codec, item.probe.codec.isEmpty() ? item.probe.audioCodec : item.probe.codec);
    f.seconds = item.seconds();
    f.fps = item.probe.fps;
    f.width = item.probe.width;
    f.height = item.probe.height;
    // Integer day math against local midnight instead of QDateTime::fromSecsSinceEpoch per clip.
    if (item.modified >= today_epoch)
        f.age_days = -static_cast<int>((item.modified - today_epoch) / 86400);
    else
        f.age_days = static_cast<int>((today_epoch - item.modified + 86399) / 86400);
    f.used = item.used;
    f.offline = item.offline;
    f.said = &item.said;
}
} // namespace

ldoc::ClipFacts Media::factsOf(const MediaItem& item, qint64 today_epoch) const {
    ldoc::ClipFacts f;
    fill_facts(item, today_epoch, f);
    return f;
}

void Media::scan(bool scan_disk, bool scan_timelines) {
    rescan_.stop();
    if (scan_timelines) {
        if (const Edit* e = edit(); e && !projectDir_.isEmpty())
            used_ = e->mediaUse();
        else
            used_.clear();
    }

    if (scan_disk) {
        disk_files_.clear();
        disk_index_.clear();
        folder_of_.clear();
        QSet<QString> next_watched;
        if (!projectDir_.isEmpty()) {
            QStringList folders;
            for (const std::string& name : ldoc::system_bin_folders())
                folders << qstr(name);
            for (const QString& name : folders + QStringList{kCopies}) {
                const QDir dir(QDir(projectDir_).filePath(name));
                if (!dir.exists())
                    continue;
                next_watched.insert(dir.path());
                const QFileInfoList entries =
                    dir.entryInfoList(QDir::Files | QDir::Readable, QDir::Time);
                disk_files_.reserve(disk_files_.size() + entries.size());
                for (const QFileInfo& info : entries) {
                    const QString kind = kindOf(info.fileName());
                    if (kind.isEmpty())
                        continue;
                    const QString abs = info.absoluteFilePath();
                    if (disk_index_.contains(abs))
                        continue;
                    disk_index_.insert(abs, static_cast<int>(disk_files_.size()));
                    disk_files_.push_back({abs, info.fileName(), name, name, kind, info.size(),
                                           info.lastModified().toSecsSinceEpoch()});
                    folder_of_.insert(abs, name);
                }
            }
        }
        // Only touch QFileSystemWatcher when the set of existing project directories changed.
        if (next_watched != watched_dirs_) {
            if (!watcher_.directories().isEmpty())
                watcher_.removePaths(watcher_.directories());
            for (const QString& d : std::as_const(next_watched))
                watcher_.addPath(d);
            watched_dirs_ = std::move(next_watched);
        }
    }

    if (scan_disk) {
        rebuildAllFromDiskAndPool();
    } else if (scan_timelines) {
        for (MediaItem& item : all_)
            item.used = timesUsed(item);
    }

    rebuildView(true);
    if (scan_disk)
        probeNext();
}

int Media::timesUsed(const MediaItem& item) const {
    const auto uses = used_.constFind(item.path);
    return uses == used_.constEnd()
               ? 0
               : static_cast<int>(std::ranges::count_if(*uses, [&](const QPair<double, double>& stretch) {
                     return !item.said.subclip() || (stretch.first < *item.said.out &&
                                                     stretch.second > *item.said.in);
                 }));
}

void Media::followLive(const ldoc::Project& show) {
    QVector<QPair<QString, QStringList>> next;
    for (const LiveKind& kind : kLiveKinds) {
        QStringList files;
        for (const ldoc::Source& source : show.sources) {
            if (source.type != kind.type)
                continue;
            for (const QString& path : source_asset_paths(source))
                if (QDir::isAbsolutePath(path) && !kindOf(path).isEmpty())
                    files << QDir::cleanPath(path);
        }
        files.removeDuplicates();
        if (!files.isEmpty())
            next.push_back({QString::fromLatin1(kind.type), files});
    }
    if (next == live_)
        return; // Which is nearly every change there is.
    live_ = std::move(next);
    QHash<QString, LiveFile> files;
    for (const auto& [type, paths] : std::as_const(live_))
        for (const QString& path : paths)
            files.insert(path, live_files_.value(path));
    live_files_ = std::move(files);
    if (projectDir_.isEmpty())
        return;
    addLive();
    if (open_bin_.startsWith(kLive) && openPlace().isEmpty()) {
        open_bin_.clear();
        pickNone();
    }
    rebuildView(true);
    invalidateMetaCaches();
    emit binsChanged();
    lookAtLive();
}

void Media::addLive() {
    for (const QString& key : std::as_const(live_only_)) {
        all_.remove(key);
        keys_for_path_[key].removeOne(key);
    }
    live_only_.clear();
    if (projectDir_.isEmpty())
        return;
    for (const auto& [type, paths] : std::as_const(live_))
        for (const QString& path : paths) {
            if (all_.contains(path))
                continue;
            MediaItem item = itemFor(inner(path), path);
            item.used = timesUsed(item);
            keys_for_path_[path].push_back(path);
            live_only_.insert(path);
            all_.insert(path, std::move(item));
        }
}

void Media::lookAtLive() {
    if (looking_at_live_ || live_files_.isEmpty() || projectDir_.isEmpty())
        return;
    looking_at_live_ = true;
    QThreadPool::globalInstance()->start([paths = live_files_.keys(), self = QPointer(this)] {
        QHash<QString, LiveFile> found;
        for (const QString& path : paths) {
            const QFileInfo info(path);
            const bool present = info.isFile() && info.isReadable();
            found.insert(path, {true, present, present ? info.size() : 0,
                                present ? info.lastModified().toSecsSinceEpoch() : 0});
        }
        QMetaObject::invokeMethod(
            qApp,
            [found, self] {
                if (!self)
                    return;
                self->looking_at_live_ = false;
                bool moved = false;
                for (auto it = found.cbegin(); it != found.cend(); ++it) {
                    const auto held = self->live_files_.find(it.key());
                    if (held == self->live_files_.end() || *held == *it)
                        continue;
                    *held = *it;
                    moved = true;
                    for (const QString& key : self->keys_for_path_.value(it.key())) {
                        MediaItem item = self->itemFor(self->inner(key), it.key());
                        item.used = self->timesUsed(item);
                        self->all_.insert(key, std::move(item));
                    }
                }
                if (moved) {
                    self->rebuildView(true);
                    self->probeNext();
                    emit self->selectedChanged();
                }
                // Some may have joined while these were being looked for.
                if (std::ranges::any_of(self->live_files_, [](const LiveFile& f) { return !f.seen; }))
                    self->lookAtLive();
            },
            Qt::QueuedConnection);
    });
}

void Media::rebuildAllFromDiskAndPool() {
    const ldoc::Pool& pool = pool_.document();
    QHash<QString, MediaItem> all;
    QStringList order;
    QHash<QString, QStringList> keys_for_path;
    all.reserve(disk_files_.size() + static_cast<int>(pool.clips.size()));
    order.reserve(disk_files_.size() + static_cast<int>(pool.clips.size()));

    const auto add = [&](const std::string& key, const QString& path,
                         const DiskFile* cached_disk) {
        const QString out_key = outer(key);
        if (all.contains(out_key))
            return;
        MediaItem item = itemFor(key, path, cached_disk);
        item.used = timesUsed(item);
        keys_for_path[item.path].push_back(item.key);
        order.push_back(item.key);
        all.insert(item.key, std::move(item));
    };

    if (!projectDir_.isEmpty()) {
        for (const DiskFile& df : std::as_const(disk_files_))
            add(inner(df.path), df.path, &df);
        for (const PoolBin& b : pool.bins)
            for (const std::string& key : b.items) {
                const QString path = outer(pool.file_of(key));
                const auto di = disk_index_.constFind(path);
                add(key, path, di != disk_index_.constEnd() ? &disk_files_[*di] : nullptr);
            }
        // A clip somebody has said something about is not forgotten when its file goes.
        for (const auto& [key, clip] : pool.clips)
            if (clip.subclip() || clip.tagged() || !clip.markers.empty()) {
                const QString path = outer(pool.file_of(key));
                const auto di = disk_index_.constFind(path);
                add(key, path, di != disk_index_.constEnd() ? &disk_files_[*di] : nullptr);
            }
    }
    all_ = std::move(all);
    order_ = std::move(order);
    keys_for_path_ = std::move(keys_for_path);
    live_only_.clear();
    addLive();
}

bool Media::rebuildView(bool recount) {
    const ldoc::Pool& pool = pool_.document();
    const qint64 today_epoch = QDate::currentDate().startOfDay().toSecsSinceEpoch();
    const bool looking = !filter_.trimmed().isEmpty() || !rules_.empty();
    const std::string search = looking ? filter_.toStdString() : std::string{};

    QVector<MediaItem> rows;
    QHash<QString, int> prev_counts;
    if (recount) {
        prev_counts = std::exchange(counts_, {});
        counts_.insert({}, static_cast<int>(order_.size()));
    }

    // Prepare stock bins, smart bins and canonical keyword lookup once before scanning clips.
    const auto& stocks = ldoc::stock_bins();
    struct StockEntry {
        QString id;
        const ldoc::PoolBin* bin = nullptr;
        int count = 0;
        bool open = false;
    };
    QVector<StockEntry> stock_entries;
    if (recount || open_bin_.startsWith(kStock)) {
        stock_entries.reserve(static_cast<int>(stocks.size()));
        for (const ldoc::StockBin& s : stocks) {
            const QString id = kStock + qstr(s.key);
            if (recount || id == open_bin_)
                stock_entries.push_back({id, &s.bin, 0, id == open_bin_});
        }
    }

    struct SmartEntry {
        QString id;
        const PoolBin* bin = nullptr;
        int count = 0;
        bool open = false;
    };
    QVector<SmartEntry> smart_entries;
    const PoolBin* open_manual_bin = nullptr;
    for (const PoolBin& b : pool.bins) {
        const QString id = qid(b.id);
        if (b.smart) {
            if (recount || id == open_bin_)
                smart_entries.push_back({id, &b, 0, id == open_bin_});
        } else {
            if (recount)
                counts_.insert(id, static_cast<int>(b.items.size()));
            if (id == open_bin_)
                open_manual_bin = &b;
        }
    }

    // System bin counts + open check.
    QHash<QString, int> sys_counts;
    const bool open_is_system = isSystem(open_bin_);
    const bool open_is_root = open_bin_.isEmpty();
    const bool open_is_keyword = open_bin_.startsWith(kKeyword);
    const QString open_kw = open_is_keyword ? open_bin_.mid(kKeyword.size()) : QString{};

    // Keyword counts keyed by canonical keyword spelling (case-insensitive map -> canonical).
    QHash<QString, QString> kw_canonical;
    QHash<QString, int> kw_counts;
    if (recount) {
        for (const QString& word : keywords()) {
            kw_canonical.insert(word.toLower(), word);
            kw_counts.insert(word, 0);
        }
    }

    const bool need_full_pass =
        recount || open_is_root || open_is_system || open_is_keyword || !stock_entries.isEmpty() ||
        !smart_entries.isEmpty();

    ldoc::ClipFacts reusable_facts;
    const auto passes_filter = [&](const MediaItem& item, bool facts_ready) -> bool {
        if (!looking)
            return true;
        if (!facts_ready)
            fill_facts(item, today_epoch, reusable_facts);
        return ldoc::found(search, reusable_facts) &&
               std::ranges::all_of(rules_, [&](const ldoc::PoolRule& r) {
                   return ldoc::matches(r, reusable_facts);
               });
    };

    if (open_manual_bin) {
        rows.reserve(looking ? 64 : static_cast<int>(open_manual_bin->items.size()));
        for (const std::string& key : open_manual_bin->items)
            if (const auto it = all_.constFind(outer(key));
                it != all_.constEnd() && passes_filter(*it, false))
                rows.push_back(*it);
    }

    for (const auto& [type, paths] : std::as_const(live_)) {
        if (recount && !projectDir_.isEmpty())
            counts_.insert(kLive + type, static_cast<int>(paths.size()));
        if (open_bin_ == kLive + type)
            for (const QString& path : paths)
                if (const auto it = all_.constFind(path);
                    it != all_.constEnd() && passes_filter(*it, false))
                    rows.push_back(*it);
    }

    if (need_full_pass) {
        const bool need_facts_for_pass = !stock_entries.isEmpty() || !smart_entries.isEmpty();
        for (const QString& key : std::as_const(order_)) {
            const auto it = all_.constFind(key);
            if (it == all_.constEnd())
                continue;
            const MediaItem& item = *it;
            bool in_open = false;
            bool facts_ready = false;

            if (open_is_root && looking)
                in_open = true;

            if (recount || open_is_system) {
                const QString f = folder_of_.value(item.path);
                if (!f.isEmpty()) {
                    if (recount)
                        ++sys_counts[f];
                    if (open_is_system && f == open_bin_)
                        in_open = true;
                }
            }

            if (need_facts_for_pass) {
                fill_facts(item, today_epoch, reusable_facts);
                facts_ready = true;
                for (StockEntry& se : stock_entries) {
                    if (ldoc::matches(*se.bin, reusable_facts)) {
                        ++se.count;
                        if (se.open)
                            in_open = true;
                    }
                }
                for (SmartEntry& se : smart_entries) {
                    if (ldoc::matches(*se.bin, reusable_facts)) {
                        ++se.count;
                        if (se.open)
                            in_open = true;
                    }
                }
            }

            if (recount && !item.said.keywords.empty()) {
                // Count each clip once per distinct keyword even if duplicated in different cases.
                QSet<QString> seen_kw;
                for (const std::string& w : item.said.keywords) {
                    const QString lower = qstr(w).toLower();
                    if (const auto kit = kw_canonical.constFind(lower);
                        kit != kw_canonical.constEnd() && !seen_kw.contains(*kit)) {
                        seen_kw.insert(*kit);
                        ++kw_counts[*kit];
                    }
                }
            }
            if (open_is_keyword && !item.said.keywords.empty()) {
                const bool has_kw =
                    std::ranges::any_of(item.said.keywords, [&](const std::string& w) {
                        return qstr(w).compare(open_kw, Qt::CaseInsensitive) == 0;
                    });
                if (has_kw)
                    in_open = true;
            }
            if (in_open && passes_filter(item, facts_ready))
                rows.push_back(item);
        }
    }

    if (recount) {
        for (const std::string& name : ldoc::system_bin_folders()) {
            const QString id = qstr(name);
            counts_.insert(id, sys_counts.value(id, 0));
        }
        for (const StockEntry& se : std::as_const(stock_entries))
            counts_.insert(se.id, se.count);
        for (const SmartEntry& se : std::as_const(smart_entries))
            counts_.insert(se.id, se.count);
        for (auto it = kw_counts.constBegin(); it != kw_counts.constEnd(); ++it)
            counts_.insert(kKeyword + it.key(), it.value());
    }

    arrange(rows);
    show(std::move(rows));
    const bool counts_changed = recount && counts_ != prev_counts;
    if (counts_changed) {
        invalidateMetaCaches();
        emit binsChanged();
    }
    return counts_changed;
}

void Media::arrange(QVector<MediaItem>& rows) const {
    if (sort_key_.isEmpty())
        return;
    const auto num_key = [this]() -> int {
        if (sort_key_ == QLatin1String("duration")) return 1;
        if (sort_key_ == QLatin1String("modified")) return 2;
        if (sort_key_ == QLatin1String("size")) return 3;
        if (sort_key_ == QLatin1String("resolution")) return 4;
        if (sort_key_ == QLatin1String("fps")) return 5;
        if (sort_key_ == QLatin1String("rating")) return 6;
        if (sort_key_ == QLatin1String("used")) return 7;
        return 0;
    }();
    if (num_key > 0) {
        const auto val = [num_key](const MediaItem& i) -> double {
            switch (num_key) {
            case 1: return i.seconds();
            case 2: return double(i.modified);
            case 3: return double(i.bytes);
            case 4: return double(i.probe.width) * i.probe.height;
            case 5: return i.probe.fps;
            case 6: return i.said.rejected ? -1.0 : double(i.said.rating);
            case 7: return double(i.used);
            default: return 0.0;
            }
        };
        std::ranges::stable_sort(rows, [&](const MediaItem& a, const MediaItem& b) {
            return sort_down_ ? val(b) < val(a) : val(a) < val(b);
        });
        return;
    }

    QCollator words;
    words.setNumericMode(true); // Take 2 comes before take 10.
    words.setCaseSensitivity(Qt::CaseInsensitive);
    const std::string std_key = sort_key_.toStdString();
    const auto text = [this, &std_key](const MediaItem& i) -> QString {
        if (sort_key_ == QLatin1String("name"))
            return i.name;
        if (sort_key_ == QLatin1String("folder"))
            return i.folder;
        if (sort_key_ == QLatin1String("kind"))
            return i.kind;
        if (sort_key_ == QLatin1String("codec"))
            return i.probe.codec.isEmpty() ? i.probe.audioCodec : i.probe.codec;
        if (sort_key_ == QLatin1String("audioCodec"))
            return i.probe.audioCodec;
        if (sort_key_ == QLatin1String("timecode"))
            return i.probe.timecode;
        if (sort_key_ == QLatin1String("keywords"))
            return i.said.keywords.empty() ? QString{} : qstr(i.said.keywords.front());
        const auto note = i.said.notes.find(std_key);
        return note != i.said.notes.end() ? qstr(note->second) : QString{};
    };
    // Pre-extract sort keys once per row rather than per comparison.
    std::vector<QString> keys;
    keys.reserve(static_cast<std::size_t>(rows.size()));
    for (const MediaItem& item : rows)
        keys.push_back(text(item));
    std::vector<qsizetype> idx(static_cast<std::size_t>(rows.size()));
    for (qsizetype i = 0; i < rows.size(); ++i)
        idx[static_cast<std::size_t>(i)] = i;
    std::ranges::stable_sort(idx, [&](qsizetype a, qsizetype b) {
        return sort_down_ ? words.compare(keys[std::size_t(b)], keys[std::size_t(a)]) < 0
                          : words.compare(keys[std::size_t(a)], keys[std::size_t(b)]) < 0;
    });
    QVector<MediaItem> sorted;
    sorted.reserve(rows.size());
    for (const qsizetype i : idx)
        sorted.push_back(std::move(rows[i]));
    rows = std::move(sorted);
}

void Media::rebuildRowIndex() {
    row_of_key_.clear();
    row_of_key_.reserve(items_.size());
    for (int i = 0; i < count(); ++i)
        row_of_key_.insert(items_[i].key, i);
}

void Media::show(QVector<MediaItem> next) {
    const int was = selected();
    const int prev_count = count();

    // Fast path: identical keys in identical order (the common case when rating, tagging or
    // editing notes in a regular bin). Update only the rows whose data actually changed.
    if (next.size() == items_.size()) {
        bool same_keys = true;
        for (int i = 0; i < next.size(); ++i) {
            if (items_[i].key != next[i].key) {
                same_keys = false;
                break;
            }
        }
        if (same_keys) {
            for (int i = 0; i < next.size(); ++i) {
                if (!(items_[i] == next[i])) {
                    items_[i] = std::move(next[i]);
                    emit dataChanged(index(i), index(i));
                }
            }
            return;
        }
    }

    QSet<QString> coming;
    coming.reserve(next.size());
    for (const MediaItem& item : std::as_const(next))
        coming.insert(item.key);
    const bool some = std::ranges::any_of(
        items_, [&](const MediaItem& i) { return coming.contains(i.key); });

    // Only apply incremental row insert/remove when the delta is small and kept rows stay in
    // order. Large filter/bin changes reset once in O(N) instead of O(N^2) single-row shifts.
    bool use_incremental = some;
    if (use_incremental) {
        int removed = 0;
        int prev_next_pos = -1;
        QHash<QString, int> next_pos;
        next_pos.reserve(next.size());
        for (int i = 0; i < next.size(); ++i)
            next_pos.insert(next[i].key, i);
        for (int i = 0; i < items_.size(); ++i) {
            const auto it = next_pos.constFind(items_[i].key);
            if (it == next_pos.constEnd()) {
                ++removed;
            } else {
                if (*it < prev_next_pos) {
                    use_incremental = false; // Reordered.
                    break;
                }
                prev_next_pos = *it;
            }
        }
        const int kept = static_cast<int>(items_.size()) - removed;
        const int inserted = static_cast<int>(next.size()) - kept;
        if (removed + inserted > 32)
            use_incremental = false;
    }

    if (use_incremental) {
        // Coalesce contiguous removals from back to front.
        for (int i = count() - 1; i >= 0;) {
            if (coming.contains(items_[i].key)) {
                --i;
                continue;
            }
            int from = i;
            while (from > 0 && !coming.contains(items_[from - 1].key))
                --from;
            beginRemoveRows({}, from, i);
            items_.remove(from, i - from + 1);
            endRemoveRows();
            i = from - 1;
        }
        // Coalesce contiguous insertions from front to back.
        for (int i = 0; i < next.size();) {
            if (i < items_.size() && items_[i].key == next[i].key) {
                ++i;
                continue;
            }
            int end = i;
            while (end < next.size() &&
                   (i >= items_.size() || next[end].key != items_[i].key))
                ++end;
            beginInsertRows({}, i, end - 1);
            for (int k = i; k < end; ++k)
                items_.insert(k, next[k]);
            endInsertRows();
            i = end;
        }
        for (int i = 0; i < next.size(); ++i) {
            if (!(items_[i] == next[i])) {
                items_[i] = std::move(next[i]);
                emit dataChanged(index(i), index(i));
            }
        }
    } else {
        // Update overlapping rows in place and add or remove only at the tail so QML views reuse
        // existing visible delegates instead of destroying and recreating every tile on each
        // search keystroke, sort or bin switch.
        const int old_n = static_cast<int>(items_.size());
        const int new_n = static_cast<int>(next.size());
        const int common = std::min(old_n, new_n);
        if (new_n < old_n) {
            beginRemoveRows({}, new_n, old_n - 1);
            items_.resize(new_n);
            endRemoveRows();
        }
        if (common > 0) {
            for (int i = 0; i < common; ++i)
                items_[i] = std::move(next[i]);
            emit dataChanged(index(0), index(common - 1));
        }
        if (new_n > old_n) {
            beginInsertRows({}, old_n, new_n - 1);
            items_.reserve(new_n);
            for (int i = old_n; i < new_n; ++i)
                items_.push_back(std::move(next[i]));
            endInsertRows();
        }
    }
    rebuildRowIndex();
    if (count() != prev_count)
        emit countChanged();

    // What is no longer listed is no longer picked. The place in the list is kept: rating the
    // clips in "Untagged" takes each out from under the hand, and the next is the one wanted.
    const auto picked = picked_;
    picked_.removeIf([&](const QString& key) { return !coming.contains(key); });
    if (!current_.isEmpty() && !coming.contains(current_)) {
        const bool stay = was >= 0 && some && !items_.isEmpty();
        const QString key = stay ? items_[std::min<int>(was, count() - 1)].key : QString{};
        if (stay && picked_.isEmpty())
            picked_.insert(key);
        anchor_ = key;
        setCurrent(key);
    }
    if (picked_ != picked) {
        if (!items_.isEmpty())
            emit dataChanged(index(0), index(count() - 1), {PickedRole});
        emit selectedChanged();
    }
}

// ---- which clips -------------------------------------------------------------------------

int Media::selected() const { return row_of_key_.value(current_, -1); }

QStringList Media::pickedKeys() const {
    QStringList out;
    if (picked_.isEmpty())
        return out;
    out.reserve(picked_.size());
    for (const MediaItem& item : items_)
        if (picked_.contains(item.key))
            out << item.key;
    return out;
}

void Media::setCurrent(const QString& key) {
    if (key == current_)
        return;
    current_ = key;
    if (!key.isEmpty())
        looked_.clear();
    pool_.end_gesture();
    if (!key.isEmpty())
        emit currentChanged(key);
}

void Media::pick(int row, const QString& how) {
    if (row < 0 || row >= count())
        return;
    const QString key = items_[row].key;
    const QSet<QString> was_picked = picked_;
    if (how == QLatin1String("toggle")) {
        if (!picked_.remove(key))
            picked_.insert(key);
        anchor_ = key;
    } else if (how == QLatin1String("range")) {
        const int from = row_of_key_.value(anchor_, row);
        picked_.clear();
        for (int i = std::min(from, row); i <= std::max(from, row); ++i)
            picked_.insert(items_[i].key);
    } else {
        picked_ = {key};
        anchor_ = key;
    }
    // Notify only the rows whose picked state changed when a small selection flips, instead of
    // invalidating the entire model on every click or arrow-key press.
    if (was_picked.size() + picked_.size() <= 32) {
        QSet<QString> flipped;
        for (const QString& k : was_picked)
            if (!picked_.contains(k))
                flipped.insert(k);
        for (const QString& k : std::as_const(picked_))
            if (!was_picked.contains(k))
                flipped.insert(k);
        for (const QString& k : std::as_const(flipped))
            if (const int r = row_of_key_.value(k, -1); r >= 0)
                emit dataChanged(index(r), index(r), {PickedRole});
    } else if (!items_.isEmpty()) {
        emit dataChanged(index(0), index(count() - 1), {PickedRole});
    }
    if (picked_.contains(key))
        setCurrent(key);
    else if (current_ == key)
        setCurrent(picked_.isEmpty() ? QString{} : pickedKeys().front());
    emit selectedChanged();
}

void Media::pickAll() {
    if (items_.isEmpty())
        return;
    for (const MediaItem& item : std::as_const(items_))
        picked_.insert(item.key);
    emit dataChanged(index(0), index(count() - 1), {PickedRole});
    if (current_.isEmpty())
        setCurrent(items_.front().key);
    emit selectedChanged();
}

void Media::pickNone() {
    if (picked_.isEmpty() && current_.isEmpty() && looked_.isEmpty())
        return;
    picked_.clear();
    looked_.clear();
    setCurrent({});
    if (!items_.isEmpty())
        emit dataChanged(index(0), index(count() - 1), {PickedRole});
    emit selectedChanged();
}

void Media::look(const QStringList& paths) {
    if (paths.isEmpty() || paths == looked_)
        return;
    pickNone();
    looked_ = paths;
    pool_.end_gesture();
    probeNext();
    emit selectedChanged();
}

QStringList Media::subjects() const { return looked_.isEmpty() ? pickedKeys() : looked_; }

void Media::step(int by) {
    if (items_.isEmpty())
        return;
    const int at = selected();
    pick(at < 0 ? (by < 0 ? count() - 1 : 0) : std::clamp(at + by, 0, count() - 1));
}

QVariantMap Media::pickedMap() const {
    QVariantMap out;
    const int n = static_cast<int>(looked_.isEmpty() ? picked_.size() : looked_.size());
    out.insert(QStringLiteral("count"), n);
    if (n == 0)
        return out;
    // Collect pointers to picked items directly from `all_` in O(|picked|).
    QVector<const PoolClip*> clips;
    clips.reserve(n);
    for (const QString& k : std::as_const(picked_))
        if (const auto it = all_.constFind(k); it != all_.constEnd())
            clips.push_back(&it->said);
    static const PoolClip nothing;
    for (const QString& path : std::as_const(looked_)) {
        const PoolClip* held = said(path);
        clips.push_back(held ? held : &nothing);
    }
    if (clips.isEmpty()) {
        out.insert(QStringLiteral("count"), 0);
        return out;
    }
    const int count_found = static_cast<int>(clips.size());
    out.insert(QStringLiteral("count"), count_found);

    int rating = clips.front()->rating;
    int good = int(clips.front()->good);
    int rejected = int(clips.front()->rejected);
    int color = int(clips.front()->color);
    QMap<QString, int> words;

    static constexpr const char* kNoteFields[] = {
        "description", "comments", "scene", "shot", "take", "camera"};
    std::array<std::string_view, 6> first_notes{};
    std::array<bool, 6> mixed_notes{};
    for (std::size_t f = 0; f < 6; ++f) {
        const auto it = clips.front()->notes.find(kNoteFields[f]);
        if (it != clips.front()->notes.end())
            first_notes[f] = it->second;
    }

    for (const PoolClip* c : std::as_const(clips)) {
        if (rating != -1 && c->rating != rating)
            rating = -1;
        if (good != -1 && int(c->good) != good)
            good = -1;
        if (rejected != -1 && int(c->rejected) != rejected)
            rejected = -1;
        if (color != -1 && int(c->color) != color)
            color = -1;
        for (const std::string& w : c->keywords)
            ++words[qstr(w)];
        for (std::size_t f = 0; f < 6; ++f) {
            if (mixed_notes[f])
                continue;
            const auto it = c->notes.find(kNoteFields[f]);
            const std::string_view val =
                it == c->notes.end() ? std::string_view{} : std::string_view{it->second};
            if (val != first_notes[f])
                mixed_notes[f] = true;
        }
    }

    out.insert(QStringLiteral("rating"), rating);
    out.insert(QStringLiteral("good"), good);
    out.insert(QStringLiteral("rejected"), rejected);
    out.insert(QStringLiteral("color"), color);
    QVariantList tags;
    tags.reserve(words.size());
    for (auto it = words.cbegin(); it != words.cend(); ++it)
        tags.append(QVariantMap{{QStringLiteral("word"), it.key()},
                                {QStringLiteral("all"), it.value() == count_found}});
    out.insert(QStringLiteral("keywords"), tags);
    QVariantMap notes;
    for (std::size_t f = 0; f < 6; ++f) {
        notes.insert(QLatin1String(kNoteFields[f]),
                     QVariantMap{
                         {QStringLiteral("value"),
                          mixed_notes[f] ? QString{}
                                         : QString::fromUtf8(first_notes[f].data(),
                                                             qsizetype(first_notes[f].size()))},
                         {QStringLiteral("mixed"), mixed_notes[f]}});
    }
    out.insert(QStringLiteral("notes"), notes);
    return out;
}

// ---- what is said ------------------------------------------------------------------------

void Media::judge(const char* label, const std::function<void(PoolClip&)>& what) {
    const QString was = current_;
    const int was_row = selected();
    const bool alone = picked_.size() == 1;
    // When auto-advance will move straight to the next clip, skip emitting selection/source
    // updates for the outgoing clip so the details panel and viewer update once instead of twice.
    const bool will_advance = auto_advance_ && alone && was_row >= 0 && was_row + 1 < count();
    const bool changed_any = say(label, subjects(), what, {}, will_advance);
    if (auto_advance_ && alone && current_ == was && was_row >= 0 && was_row + 1 < count()) {
        step(1);
    } else if (changed_any && will_advance) {
        emit saidChanged();
        emit selectedChanged();
    }
}

void Media::rate(int stars) {
    judge("Rate", [&](PoolClip& c) { c.rating = std::clamp(stars, 0, 5); });
}

void Media::setGood(bool on) {
    judge("Good take", [&](PoolClip& c) {
        c.good = on;
        c.rejected = c.rejected && !on;
    });
}

void Media::setRejected(bool on) {
    judge("Reject", [&](PoolClip& c) {
        c.rejected = on;
        c.good = c.good && !on;
    });
}

void Media::setColor(int color) {
    say("Clip colour", subjects(),
        [&](PoolClip& c) { c.color = static_cast<std::uint32_t>(std::max(0, color)); });
}

void Media::setNote(const QString& field, const QString& words) {
    static const QStringList known{"description", "comments", "scene", "shot", "take", "camera"};
    if (!known.contains(field))
        return;
    say("Describe", subjects(), [&](PoolClip& c) {
        if (words.trimmed().isEmpty())
            c.notes.erase(field.toStdString());
        else
            c.notes[field.toStdString()] = words.trimmed().toStdString();
    });
}

void Media::addKeyword(const QString& word) { addKeywordTo(subjects(), word); }

void Media::addKeywordTo(const QStringList& keys, const QString& word) {
    QString clean = word.simplified();
    if (clean.isEmpty())
        return;
    // One spelling of each, so that a bin made of a keyword has everything that has it.
    for (const QString& have : keywords())
        if (have.compare(clean, Qt::CaseInsensitive) == 0)
            clean = have;
    say("Add keyword", keys, [&](PoolClip& c) {
        const std::string w = clean.toStdString();
        if (std::ranges::find(c.keywords, w) == c.keywords.end())
            c.keywords.push_back(w);
    });
}

void Media::removeKeyword(const QString& word) {
    say("Remove keyword", subjects(),
        [w = word.toStdString()](PoolClip& c) { std::erase(c.keywords, w); });
}

void Media::renameClip(const QString& key, const QString& name) {
    const QString clean = name.simplified();
    say("Rename clip", {key}, [&](PoolClip& c) {
        c.name = clean == QFileInfo(fileOf(key)).fileName() ? std::string{} : clean.toStdString();
    });
}

void Media::addMarker(const QString& key, double at, const QString& name) {
    say("Add marker", {key}, [&](PoolClip& c) {
        // One to a place: a second press on the same frame is not a second thing to say.
        if (std::ranges::any_of(c.markers, [&](const ldoc::PoolMarker& m) {
                return std::abs(m.at - at) < 0.001;
            }))
            return;
        c.markers.push_back({ldoc::Id::generate(), std::max(0.0, at), name.toStdString()});
        std::ranges::sort(c.markers, {}, &ldoc::PoolMarker::at);
    });
}

void Media::setMarkerName(const QString& key, const QString& marker, const QString& name) {
    say("Name marker", {key}, [&](PoolClip& c) {
        for (ldoc::PoolMarker& m : c.markers)
            if (qid(m.id) == marker)
                m.name = name.simplified().toStdString();
    });
}

void Media::removeMarker(const QString& key, const QString& marker) {
    say("Delete marker", {key}, [&](PoolClip& c) {
        std::erase_if(c.markers, [&](const ldoc::PoolMarker& m) { return qid(m.id) == marker; });
    });
}

QString Media::addSubclip(const QString& key, double in, double out, const QString& name) {
    const std::string file = pool_.document().file_of(inner(key));
    if (file.empty() || out - in < 0.001) {
        emit notice(tr("Mark an in and an out point first."));
        return {};
    }
    PoolClip part;
    part.file = file;
    part.in = std::max(0.0, in);
    part.out = out;
    if (name.simplified().isEmpty()) {
        int n = 1;
        for (const auto& [k, c] : pool_.document().clips)
            n += c.file == file;
        part.name = tr("%1 part %2").arg(QFileInfo(outer(file)).completeBaseName()).arg(n).toStdString();
    } else {
        part.name = name.simplified().toStdString();
    }
    const std::string made = file + "#" + ldoc::Id::generate().to_string();
    PoolCommand command;
    command.label = "Make subclip";
    command.clips[made] = std::move(part);
    // Into the bin it was marked in, which is where it will be looked for.
    if (const PoolBin* open = bin(open_bin_); open && !open->smart && !open->shared) {
        command.bins = pool_.document().bins;
        for (PoolBin& b : *command.bins)
            if (b.id == open->id)
                b.items.push_back(made);
    }
    return change(std::move(command)) ? outer(made) : QString{};
}

void Media::removeSubclips(const QStringList& keys) {
    PoolCommand command;
    command.label = "Delete subclip";
    command.bins = pool_.document().bins;
    for (const QString& key : keys)
        if (const PoolClip* c = said(key); c && c->subclip()) {
            command.clips[inner(key)] = std::nullopt;
            for (PoolBin& b : *command.bins)
                std::erase(b.items, inner(key));
        }
    if (!command.clips.empty())
        change(std::move(command));
}

void Media::setMarks(const QString& key, double in, double out) {
    if (!holds(key))
        return; // Looked at from somewhere else on the disk, and not the pool's to remember.
    say("Mark in and out", {key},
        [&](PoolClip& c) {
            if (c.subclip() && !(in >= 0.0 && out > in))
                return;
            c.in = in >= 0.0 ? std::optional{in} : std::nullopt;
            c.out = out >= 0.0 ? std::optional{out} : std::nullopt;
        },
        QStringLiteral("marks:") + key);
}

// ---- bins --------------------------------------------------------------------------------

const PoolBin* Media::bin(const QString& id) const {
    const ldoc::Id wanted = toId(id);
    return wanted.is_nil() ? nullptr : pool_.document().bin(wanted);
}

QStringList Media::keywords() const {
    if (!keywords_stale_)
        return keywords_cache_;
    QSet<QString> seen;
    QStringList out;
    for (const auto& [key, clip] : pool_.document().clips)
        for (const std::string& w : clip.keywords) {
            const QString word = qstr(w);
            const QString folded = word.toLower();
            if (!seen.contains(folded)) {
                seen.insert(folded);
                out << word;
            }
        }
    out.sort(Qt::CaseInsensitive);
    keywords_cache_ = out;
    keywords_stale_ = false;
    return keywords_cache_;
}

QVariantList Media::bins() const {
    if (!bins_stale_)
        return bins_cache_;
    QVariantList out;
    const auto row = [&](const QString& id, const QString& name, const QString& parent, int depth,
                         bool system, bool shared, std::uint32_t color) {
        out.append(QVariantMap{{QStringLiteral("id"), id},
                               {QStringLiteral("name"), name},
                               {QStringLiteral("parent"), parent},
                               {QStringLiteral("depth"), depth},
                               {QStringLiteral("system"), system},
                               {QStringLiteral("shared"), shared},
                               {QStringLiteral("color"), color},
                               {QStringLiteral("items"), counts_.value(id)},
                               {QStringLiteral("current"), id == open_bin_}});
    };
    if (projectDir_.isEmpty()) {
        bins_cache_ = out;
        bins_stale_ = false;
        return bins_cache_;
    }
    for (const std::string& name : ldoc::system_bin_folders())
        row(qstr(name), qstr(name), {}, 0, true, false, 0);
    const std::function<void(const ldoc::Id&, int)> under = [&](const ldoc::Id& parent, int depth) {
        for (const PoolBin& b : pool_.document().bins)
            if (!b.smart && b.parent == parent) {
                row(qid(b.id), qstr(b.name), qid(parent), depth, false, b.shared, b.color);
                under(b.id, depth + 1);
            }
    };
    under({}, 0);
    bins_cache_ = std::move(out);
    bins_stale_ = false;
    return bins_cache_;
}

QVariantList Media::tree() const {
    if (!tree_stale_)
        return tree_cache_;
    QVariantList out;
    if (projectDir_.isEmpty()) {
        tree_cache_ = out;
        tree_stale_ = false;
        return tree_cache_;
    }
    const auto row = [&](const QString& id, const QString& name, int depth, const char* kind,
                         bool branch, bool takes, std::uint32_t color = 0) {
        out.append(QVariantMap{
            {QStringLiteral("id"), id},
            {QStringLiteral("name"), name},
            {QStringLiteral("depth"), depth},
            {QStringLiteral("kind"), QLatin1String(kind)},
            {QStringLiteral("branch"), branch},
            {QStringLiteral("takes"), takes},
            {QStringLiteral("open"), !closed_.contains(id)},
            {QStringLiteral("color"), color},
            {QStringLiteral("count"), counts_.value(id, -1)},
            {QStringLiteral("current"),
             id == open_bin_ && QLatin1String(kind) != QLatin1String("heading")}});
        return !closed_.contains(id);
    };
    const std::function<void(const ldoc::Id&, int, bool)> under =
        [&](const ldoc::Id& parent, int depth, bool shared) {
            for (const PoolBin& b : pool_.document().bins) {
                if (b.smart || b.shared != shared || b.parent != parent)
                    continue;
                const bool branch = std::ranges::any_of(
                    pool_.document().bins,
                    [&](const PoolBin& k) { return !k.smart && k.parent == b.id; });
                if (row(qid(b.id), qstr(b.name), depth, "bin", branch, true, b.color) && branch)
                    under(b.id, depth + 1, shared);
            }
        };
    if (row({}, tr("Master"), 0, "master", true, false)) {
        for (const std::string& name : ldoc::system_bin_folders())
            row(qstr(name), qstr(name), 1, "system", false, true);
        under({}, 1, false);
    }
    if (std::ranges::any_of(pool_.document().bins,
                            [](const PoolBin& b) { return b.shared && !b.smart; }) &&
        row(QStringLiteral("heading:shared"), tr("Shared Bins"), 0, "heading", true, false))
        under({}, 1, true);
    if (!live_.isEmpty() &&
        row(QStringLiteral("heading:live"), tr("Live Bins"), 0, "heading", true, false))
        for (const auto& [type, paths] : live_)
            row(kLive + type, liveName(type), 1, "live", false, false);
    if (row(QStringLiteral("heading:smart"), tr("Smart Bins"), 0, "heading", true, false)) {
        for (const ldoc::StockBin& s : ldoc::stock_bins())
            row(kStock + qstr(s.key), tr(s.bin.name.c_str()), 1, "stock", false, false);
        for (const PoolBin& b : pool_.document().bins)
            if (b.smart)
                row(qid(b.id), qstr(b.name), 1, "smart", false, false, b.color);
    }
    if (const QStringList words = keywords();
        !words.isEmpty() &&
        row(QStringLiteral("heading:keywords"), tr("Keywords"), 0, "heading", true, false))
        for (const QString& word : words)
            row(kKeyword + word, word, 1, "keyword", false, true);
    tree_cache_ = std::move(out);
    tree_stale_ = false;
    return tree_cache_;
}

QVariantMap Media::openPlace() const {
    QString name;
    QString kind;
    QString parent;
    if (open_bin_.startsWith(kStock)) {
        for (const ldoc::StockBin& s : ldoc::stock_bins())
            if (open_bin_ == kStock + qstr(s.key))
                name = tr(s.bin.name.c_str());
        kind = QStringLiteral("stock");
    } else if (open_bin_.startsWith(kLive)) {
        for (const auto& [type, paths] : live_)
            if (open_bin_ == kLive + type)
                name = liveName(type);
        kind = QStringLiteral("live");
    } else if (open_bin_.startsWith(kKeyword)) {
        name = open_bin_.mid(kKeyword.size());
        kind = QStringLiteral("keyword");
    } else if (isSystem(open_bin_)) {
        name = open_bin_;
        kind = QStringLiteral("system");
    } else if (const PoolBin* b = bin(open_bin_)) {
        name = qstr(b->name);
        kind = b->smart ? QStringLiteral("smart") : QStringLiteral("bin");
        parent = qid(b->parent);
    }
    if (name.isEmpty())
        return {};
    return {{QStringLiteral("id"), open_bin_},
            {QStringLiteral("name"), name},
            {QStringLiteral("kind"), kind},
            {QStringLiteral("parent"), parent},
            {QStringLiteral("system"), kind == QLatin1String("system")}};
}

void Media::openBinById(const QString& id) {
    if (id == open_bin_)
        return;
    const QString was = std::exchange(open_bin_, id);
    if (!id.isEmpty() && openPlace().isEmpty()) {
        open_bin_ = was; // No such bin.
        return;
    }
    // Picked in there is not picked in here: the next Delete is for what can be seen.
    pickNone();
    rebuildView(false);
    invalidateMetaCaches();
    emit binsChanged();
    if (id.startsWith(kLive)) {
        probeNext();
        lookAtLive();
    }
}

void Media::closeBin() {
    if (open_bin_.isEmpty())
        return;
    // Up to the bin it is in, and from the top ones to the pool itself.
    open_bin_ = openPlace().value(QStringLiteral("parent")).toString();
    pickNone();
    rebuildView(false);
    invalidateMetaCaches();
    emit binsChanged();
}

void Media::toggleBranch(const QString& id) {
    if (!closed_.remove(id))
        closed_.insert(id);
    invalidateMetaCaches();
    emit binsChanged();
}

bool Media::nameTaken(const QString& name, const ldoc::Id& parent, const ldoc::Id& except) const {
    if (parent.is_nil())
        for (const std::string& folder : ldoc::system_bin_folders())
            if (qstr(folder).compare(name, Qt::CaseInsensitive) == 0)
                return true;
    return std::ranges::any_of(pool_.document().bins, [&](const PoolBin& b) {
        return b.parent == parent && b.id != except &&
               qstr(b.name).compare(name, Qt::CaseInsensitive) == 0;
    });
}

QString Media::createBin(const QString& name, const QString& parent, bool shared) {
    const QString clean = name.simplified();
    if (clean.isEmpty()) {
        emit notice(tr("A bin needs a name."));
        return {};
    }
    PoolBin made;
    made.id = ldoc::Id::generate();
    made.name = clean.toStdString();
    made.shared = shared;
    if (const PoolBin* in = bin(parent); in && !in->smart) {
        made.parent = in->id;
        made.shared = in->shared;
    }
    if (nameTaken(clean, made.parent, {})) {
        emit notice(tr("There is already a bin called '%1'.").arg(clean));
        return {};
    }
    PoolCommand command;
    command.label = "New bin";
    command.bins = pool_.document().bins;
    command.bins->push_back(made);
    closed_.remove(qid(made.parent));
    return change(std::move(command)) ? qid(made.id) : QString{};
}

bool Media::renameBin(const QString& id, const QString& name) {
    const QString clean = name.simplified();
    if (clean.isEmpty()) {
        emit notice(tr("A bin needs a name."));
        return false;
    }
    if (isSystem(id)) {
        emit notice(tr("'%1' is one of the project's own folders and keeps its name.").arg(id));
        return false;
    }
    const PoolBin* held = bin(id);
    if (!held)
        return false;
    if (nameTaken(clean, held->parent, held->id)) {
        emit notice(tr("There is already a bin called '%1'.").arg(clean));
        return false;
    }
    PoolCommand command;
    command.label = "Rename bin";
    command.bins = pool_.document().bins;
    for (PoolBin& b : *command.bins)
        if (b.id == held->id)
            b.name = clean.toStdString();
    return change(std::move(command));
}

bool Media::removeBin(const QString& id) {
    if (isSystem(id)) {
        emit notice(tr("'%1' is one of the project's own folders and cannot be removed "
                       "from the pool.")
                        .arg(id));
        return false;
    }
    const PoolBin* held = bin(id);
    if (!held)
        return false;
    // The files it referenced are not touched, nor anything said about them: a bin is an
    // arrangement, and deleting someone's media because they tidied up would be unforgivable.
    const std::vector<ldoc::Id> gone = pool_.document().family(held->id);
    PoolCommand command;
    command.label = "Remove bin";
    command.bins = pool_.document().bins;
    std::erase_if(*command.bins,
                  [&](const PoolBin& b) { return std::ranges::find(gone, b.id) != gone.end(); });
    if (std::ranges::any_of(gone, [&](const ldoc::Id& g) { return qid(g) == open_bin_; }))
        open_bin_ = qid(held->parent);
    return change(std::move(command));
}

bool Media::moveBin(const QString& id, const QString& parent) {
    const PoolBin* held = bin(id);
    const PoolBin* into = bin(parent);
    if (!held || held->smart || (into && into->smart) || (!parent.isEmpty() && !into))
        return false;
    const ldoc::Id to = into ? into->id : ldoc::Id{};
    if (to == held->parent)
        return false;
    if (nameTaken(qstr(held->name), to, held->id)) {
        emit notice(tr("There is already a bin called '%1'.").arg(qstr(held->name)));
        return false;
    }
    const std::vector<ldoc::Id> family = pool_.document().family(held->id);
    PoolCommand command;
    command.label = "Move bin";
    command.bins = pool_.document().bins;
    for (PoolBin& b : *command.bins) {
        if (b.id == held->id)
            b.parent = to;
        if (std::ranges::find(family, b.id) != family.end())
            b.shared = into ? into->shared : held->shared;
    }
    return change(std::move(command));
}

void Media::setBinColor(const QString& id, int color) {
    const PoolBin* held = bin(id);
    if (!held)
        return;
    PoolCommand command;
    command.label = "Bin colour";
    command.bins = pool_.document().bins;
    for (PoolBin& b : *command.bins)
        if (b.id == held->id)
            b.color = static_cast<std::uint32_t>(std::max(0, color));
    change(std::move(command));
}

bool Media::takesClips(const QString& id) const {
    if (isSystem(id) || id.startsWith(kKeyword))
        return true;
    const PoolBin* b = bin(id);
    return b && !b->smart;
}

void Media::addToBin(const QStringList& keys, const QString& id) {
    if (id.startsWith(kKeyword)) {
        addKeywordTo(keys, id.mid(kKeyword.size()));
        return;
    }
    if (isSystem(id)) {
        // That bin is a folder, so being in it is being copied into it.
        QStringList outside;
        for (const QString& key : keys)
            if (const QString file = fileOf(key); QDir::isAbsolutePath(qstr(inner(file))))
                outside << file;
        if (outside.isEmpty())
            emit notice(tr("%1 is a folder of the project's, and those files are already in the "
                           "project. Put them in a bin of your own instead.")
                            .arg(id));
        else
            bringIn(outside, id, true);
        return;
    }
    const PoolBin* into = bin(id);
    if (!into || into->smart)
        return;
    PoolCommand command;
    command.label = "Add to bin";
    command.bins = pool_.document().bins;
    PoolBin& target = *std::ranges::find(*command.bins, into->id, &PoolBin::id);
    int added = 0;
    for (const QString& key : keys) {
        const std::string k = inner(key);
        const PoolClip* c = said(key);
        if (c && c->subclip() && into->shared) {
            emit notice(tr("A subclip belongs to this project and cannot go in a shared bin."));
            continue;
        }
        if (std::ranges::find(target.items, k) != target.items.end() ||
            kindOf(fileOf(key)).isEmpty())
            continue;
        target.items.push_back(k);
        ++added;
        // Its size, so that it can be known again if it is moved.
        if (!c) {
            PoolClip fresh;
            const auto known = live_files_.constFind(key);
            fresh.bytes = static_cast<std::uint64_t>(
                known != live_files_.constEnd() && known->seen ? known->bytes
                                                               : QFileInfo(key).size());
            command.clips[k] = fresh;
        }
    }
    if (added)
        change(std::move(command));
}

void Media::moveToBin(const QStringList& keys, const QString& id) {
    const PoolBin* from = bin(open_bin_);
    const PoolBin* into = bin(id);
    if (!from || from->smart || !into || into->smart || from->id == into->id) {
        addToBin(keys, id);
        return;
    }
    PoolCommand command;
    command.label = "Move to bin";
    command.bins = pool_.document().bins;
    PoolBin& source = *std::ranges::find(*command.bins, from->id, &PoolBin::id);
    PoolBin& target = *std::ranges::find(*command.bins, into->id, &PoolBin::id);
    for (const QString& key : keys) {
        const std::string k = inner(key);
        if (const PoolClip* c = said(key); c && c->subclip() && into->shared)
            continue;
        std::erase(source.items, k);
        if (std::ranges::find(target.items, k) == target.items.end())
            target.items.push_back(k);
    }
    change(std::move(command));
}

void Media::removeFromBin() {
    const QStringList keys = pickedKeys();
    if (keys.isEmpty())
        return;
    if (open_bin_.startsWith(kKeyword)) {
        removeKeyword(open_bin_.mid(kKeyword.size()));
        return;
    }
    const PoolBin* from = bin(open_bin_);
    if (!from || from->smart) {
        QStringList parts;
        for (const QString& key : keys)
            if (const PoolClip* c = said(key); c && c->subclip())
                parts << key;
        if (parts.size() == keys.size())
            removeSubclips(parts);
        else
            emit notice(isSystem(open_bin_)
                            ? tr("%1 shows a folder of the project's. A file leaves it by being "
                                 "moved out of the folder.")
                                  .arg(open_bin_)
                        : open_bin_.startsWith(kLive)
                            ? tr("Live Bins show what the scene collection plays. A clip leaves "
                                 "when its source is removed from there.")
                            : tr("Clips are here because of what they are, and leave when that "
                                 "changes."));
        return;
    }
    PoolCommand command;
    command.label = "Remove from bin";
    command.bins = pool_.document().bins;
    PoolBin& source = *std::ranges::find(*command.bins, from->id, &PoolBin::id);
    for (const QString& key : keys)
        std::erase(source.items, inner(key));
    change(std::move(command));
}

QString Media::saveSmartBin(const QString& id, const QString& name, bool any,
                            const QVariantList& rules, bool shared) {
    const QString clean = name.simplified();
    if (clean.isEmpty() || rules.isEmpty()) {
        emit notice(clean.isEmpty() ? tr("A bin needs a name.")
                                    : tr("A smart bin needs a rule to be filled by."));
        return {};
    }
    PoolCommand command;
    command.bins = pool_.document().bins;
    const PoolBin* held = bin(id);
    if (!held)
        command.bins->push_back({.id = ldoc::Id::generate(), .parent = {}, .name = {}, .rules = {},
                                 .items = {}});
    PoolBin& b = held ? *std::ranges::find(*command.bins, held->id, &PoolBin::id)
                      : command.bins->back();
    if (nameTaken(clean, {}, b.id)) {
        emit notice(tr("There is already a bin called '%1'.").arg(clean));
        return {};
    }
    b.smart = true;
    b.name = clean.toStdString();
    b.any = any;
    b.rules = toRules(rules);
    b.shared = shared;
    const QString made = qid(b.id);
    command.label = held ? "Change smart bin" : "New smart bin";
    closed_.remove(QStringLiteral("heading:smart"));
    return change(std::move(command)) ? made : QString{};
}

QVariantMap Media::smartBin(const QString& id) const {
    const PoolBin* b = bin(id);
    if (!b || !b->smart)
        return {};
    return {{QStringLiteral("name"), qstr(b->name)},
            {QStringLiteral("any"), b->any},
            {QStringLiteral("shared"), b->shared},
            {QStringLiteral("rules"), fromRules(b->rules)}};
}

int Media::wouldFind(bool any, const QVariantList& rules) const {
    PoolBin b;
    b.any = any;
    b.rules = toRules(rules);
    const qint64 today_epoch = QDate::currentDate().startOfDay().toSecsSinceEpoch();
    return static_cast<int>(std::ranges::count_if(all_, [&](const MediaItem& i) {
        return !live_only_.contains(i.key) && ldoc::matches(b, factsOf(i, today_epoch));
    }));
}

// ---- finding -----------------------------------------------------------------------------

void Media::setFilter(const QString& text) {
    if (filter_ == text)
        return;
    filter_ = text;
    emit filterChanged();
    rebuildView(false);
}

QVariantList Media::filterRules() const { return fromRules(rules_); }

void Media::setFilterRule(const QString& field, const QString& op, const QString& value) {
    std::erase_if(rules_,
                  [&](const ldoc::PoolRule& r) { return r.field == field.toStdString(); });
    if (!value.isEmpty())
        rules_.push_back({field.toStdString(), op.toStdString(), value.toStdString()});
    emit filterChanged();
    rebuildView(false);
}

void Media::clearFilters() {
    if (rules_.empty() && filter_.isEmpty())
        return;
    rules_.clear();
    filter_.clear();
    emit filterChanged();
    rebuildView(false);
}

void Media::sortBy(const QString& key) {
    // A third time is back to the order the bin has.
    if (key == sort_key_ && sort_down_ && !key.isEmpty()) {
        sort_key_.clear();
        sort_down_ = false;
    } else {
        sort_down_ = key == sort_key_ && !key.isEmpty();
        sort_key_ = key;
    }
    emit sortChanged();
    rebuildView(false);
}

// ---- bringing media in -------------------------------------------------------------------

int Media::importMedia(const QStringList& paths, const QString& binId, bool copy) {
    if (paths.isEmpty())
        return 0;
    if (projectDir_.isEmpty()) {
        emit notice(tr("Open a project first."));
        return 0;
    }
    const PoolBin* target = bin(binId);
    const bool system = isSystem(binId);
    if (!system && (!target || target->smart)) {
        emit notice(tr("Choose a bin to import into."));
        return 0;
    }
    // Into a system bin a copy has to land in *that* folder, or the bin -- which is the folder
    // -- would not show what was just imported into it.
    const QDir into(QDir(projectDir_).filePath(system ? binId : QString(kCopies)));
    QStringList landed;
    for (const QString& path : paths) {
        const QFileInfo info(path);
        if (!info.isFile() || !info.isReadable()) {
            emit notice(tr("Could not read %1.").arg(path));
            continue;
        }
        if (kindOf(path).isEmpty()) {
            emit notice(tr("%1 is not a kind of media this build reads.").arg(info.fileName()));
            continue;
        }
        QString at = info.absoluteFilePath();
        if (copy || system) {
            if (!QDir().mkpath(into.absolutePath())) {
                emit notice(tr("Could not make %1.").arg(into.absolutePath()));
                continue;
            }
            // Never overwrite: a file already there is someone's, and an import is not a
            // reason to lose it.
            at = Copier::freeName(into, info.fileName());
            if (!QFile::copy(info.absoluteFilePath(), at)) {
                emit notice(tr("Could not copy %1.").arg(info.fileName()));
                continue;
            }
        }
        landed << at;
    }
    if (landed.isEmpty())
        return 0;
    if (system) {
        scan(true, false);
        invalidateMetaCaches();
        emit binsChanged();
    } else {
        addToBin(landed, binId);
    }
    emit notice(tr("Imported %n file(s).", nullptr, static_cast<int>(landed.size())));
    return static_cast<int>(landed.size());
}

void Media::bringIn(const QStringList& paths, const QString& binId, bool copy) {
    qint64 bytes = 0;
    for (const QString& path : paths)
        bytes += QFileInfo(path).size();
    // A few megabytes are copied before the hand has left the button; more than that and the
    // window would stop answering while they were.
    const bool copies = copy || isSystem(binId);
    if (!copies || bytes < 64'000'000) {
        importMedia(paths, binId, copy);
        return;
    }
    auto* copier = qmlEngine(this)->singletonInstance<Copier*>("MunkiCast", "Copier");
    const bool system = isSystem(binId);
    QStringList good;
    for (const QString& path : paths)
        if (!kindOf(path).isEmpty())
            good << path;
    copier->bring(good, QDir(projectDir_).filePath(system ? binId : QString(kCopies)),
                  [this, project = projectDir_, binId, system](const QStringList& landed) {
                      if (project != projectDir_ || landed.isEmpty())
                          return;
                      if (system)
                          scan();
                      else
                          addToBin(landed, binId);
                      emit notice(tr("Imported %n file(s).", nullptr,
                                     static_cast<int>(landed.size())));
                  });
}

QStringList Media::localPaths(const QList<QUrl>& urls) const {
    QStringList out;
    for (const QUrl& url : urls)
        if (url.isLocalFile())
            out << url.toLocalFile();
    return out;
}

void Media::takeIn(const QStringList& paths, const QString& binId) {
    const PoolBin* own = bin(binId);
    if (own && own->smart)
        own = nullptr;
    QStringList files;
    for (const QString& path : paths)
        if (QFileInfo(path).isDir())
            addFolder(path, own ? qid(own->id) : QString{});
        else
            files << path;
    if (files.isEmpty())
        return;
    QString into = own ? qid(own->id) : isSystem(binId) ? binId : QString{};
    if (into.isEmpty()) {
        const QString name = tr("Imported");
        for (const PoolBin& b : pool_.document().bins)
            if (b.parent.is_nil() && !b.smart && qstr(b.name) == name)
                into = qid(b.id);
        if (into.isEmpty())
            into = createBin(name);
    }
    if (!into.isEmpty())
        bringIn(files, into, false);
}

void Media::addFolder(const QString& folder, const QString& parent) {
    if (projectDir_.isEmpty()) {
        emit notice(tr("Open a project first."));
        return;
    }
    // ponytail: a folder of more than this is a whole disk by mistake, not a shoot.
    constexpr int kMost = 20000;
    setWorking(tr("Looking through %1…").arg(QFileInfo(folder).fileName()));
    // Off the page's own thread: a card or a server can take its time to say what it has.
    QThreadPool::globalInstance()->start([self = QPointer<Media>(this), folder, parent,
                                          project = projectDir_] {
        std::map<QString, QStringList> files; // By the folder they are in, parents first.
        int n = 0;
        for (QDirIterator it(folder, QDir::Files | QDir::Readable, QDirIterator::Subdirectories);
             it.hasNext() && n <= kMost;) {
            const QString path = it.next();
            if (!kindOf(path).isEmpty()) {
                files[it.fileInfo().absolutePath()] << path;
                ++n;
            }
        }
        QMetaObject::invokeMethod(
            qApp,
            [self, folder, parent, project, files = std::move(files), n]() mutable {
                if (!self)
                    return;
                self->setWorking({});
                if (self->projectDir_ != project)
                    return;
                if (n == 0 || n > kMost) {
                    emit self->notice(n == 0 ? tr("There is no media in %1.").arg(folder)
                                             : tr("%1 has too much in it to add at once. Choose "
                                                  "a folder inside it.")
                                                   .arg(folder));
                    return;
                }
                PoolCommand command;
                command.label = "Add folder";
                command.bins = self->pool_.document().bins;
                const PoolBin* into = self->bin(parent);
                const QString top = QFileInfo(folder).absoluteFilePath();
                std::map<QString, ldoc::Id> made;
                const std::function<ldoc::Id(const QString&)> binFor = [&](const QString& dir) {
                    if (const auto it = made.find(dir); it != made.end())
                        return it->second;
                    PoolBin b;
                    b.id = ldoc::Id::generate();
                    if (dir != top)
                        b.parent = binFor(QFileInfo(dir).absolutePath());
                    else if (into && !into->smart)
                        b.parent = into->id;
                    b.shared = into && into->shared;
                    QString name = QFileInfo(dir).fileName();
                    if (name.isEmpty())
                        name = dir;
                    const QString plain = name;
                    for (int k = 2; dir == top && self->nameTaken(name, b.parent, {}); ++k)
                        name = QStringLiteral("%1 (%2)").arg(plain).arg(k);
                    b.name = name.toStdString();
                    command.bins->push_back(b);
                    return made[dir] = b.id;
                };
                for (auto& [dir, paths] : files) {
                    const ldoc::Id id = binFor(dir);
                    QCollator words;
                    words.setNumericMode(true);
                    std::sort(paths.begin(), paths.end(), words);
                    for (const QString& path : std::as_const(paths)) {
                        const std::string key = self->inner(path);
                        std::ranges::find(*command.bins, id, &PoolBin::id)->items.push_back(key);
                        if (!self->said(path)) {
                            PoolClip fresh;
                            fresh.bytes = static_cast<std::uint64_t>(QFileInfo(path).size());
                            command.clips[key] = fresh;
                        }
                    }
                }
                const QString open = qid(made[top]);
                if (self->change(std::move(command))) {
                    if (!open.isEmpty())
                        self->openBinById(open);
                    emit self->notice(tr("Added %n clip(s).", nullptr, n));
                }
            },
            Qt::QueuedConnection);
    });
}

// ---- finding it again --------------------------------------------------------------------

void Media::relinkFrom(const QString& folder) {
    struct Lost {
        QString path;
        std::uint64_t bytes;
    };
    QMultiHash<QString, Lost> lost; // By file name.
    QSet<QString> asked;
    for (const MediaItem& item : std::as_const(all_))
        if (item.offline && !asked.contains(item.path) && !live_only_.contains(item.key)) {
            asked.insert(item.path);
            const PoolClip* whole = said(item.path);
            lost.insert(QFileInfo(item.path).fileName(),
                        {item.path, whole ? whole->bytes : 0});
        }
    if (Edit* e = edit())
        for (const QString& path : e->missingMedia())
            if (!asked.contains(path)) {
                asked.insert(path);
                const PoolClip* whole = said(path);
                lost.insert(QFileInfo(path).fileName(), {path, whole ? whole->bytes : 0});
            }
    if (lost.isEmpty()) {
        emit notice(tr("Nothing is missing."));
        return;
    }
    const int wanted = static_cast<int>(lost.size());
    setWorking(tr("Looking for %n missing file(s)…", nullptr, wanted));
    QThreadPool::globalInstance()->start([self = QPointer<Media>(this), folder, lost, wanted,
                                          project = projectDir_] {
        QHash<QString, QStringList> found; // What was lost, and everything that could be it.
        for (QDirIterator it(folder, QDir::Files | QDir::Readable, QDirIterator::Subdirectories);
             it.hasNext();) {
            const QString path = it.next();
            for (auto l = lost.constFind(it.fileName());
                 l != lost.constEnd() && l.key() == it.fileName(); ++l)
                // The same name and another size is another file: cameras start again at one.
                if (l->bytes == 0 || l->bytes == static_cast<std::uint64_t>(it.fileInfo().size()))
                    found[l->path] << it.fileInfo().absoluteFilePath();
        }
        QMetaObject::invokeMethod(
            qApp,
            [self, found, wanted, project] {
                if (!self)
                    return;
                self->setWorking({});
                if (self->projectDir_ != project)
                    return;
                QHash<QString, QString> moved;
                int unsure = 0;
                for (auto it = found.begin(); it != found.end(); ++it) {
                    if (it->size() == 1)
                        moved.insert(it.key(), it->front());
                    else
                        ++unsure;
                }
                self->relink(moved);
                const auto still = wanted - int(moved.size());
                QString said = tr("Found %1 of %2.").arg(moved.size()).arg(wanted);
                if (unsure)
                    said += QLatin1Char(' ') + tr("%n could be more than one file: relink each "
                                                  "of those by hand.", nullptr, unsure);
                else if (still)
                    said += QLatin1Char(' ') + tr("The rest are not in that folder.");
                emit self->notice(said);
            },
            Qt::QueuedConnection);
    });
}

void Media::relinkTo(const QString& key, const QString& path) {
    if (!path.isEmpty() && QFileInfo(path).isFile())
        relink({{fileOf(key), QFileInfo(path).absoluteFilePath()}});
}

void Media::relink(const QHash<QString, QString>& moved) {
    if (moved.isEmpty())
        return;
    // Every mention of the old file, by whatever key.
    const auto now = [&](const std::string& key) -> std::string {
        const auto mark = key.rfind('#');
        const std::string file = pool_.document().file_of(key);
        const auto it = moved.constFind(outer(file));
        if (it == moved.constEnd())
            return key;
        return file == key ? inner(*it) : inner(*it) + key.substr(mark);
    };
    PoolCommand command;
    command.label = "Relink";
    command.bins = pool_.document().bins;
    for (PoolBin& b : *command.bins)
        for (std::string& key : b.items)
            key = now(key);
    for (const auto& [key, clip] : pool_.document().clips) {
        PoolClip next = clip;
        if (next.subclip())
            next.file = now(next.file);
        else if (const auto it = moved.constFind(outer(key)); it != moved.constEnd())
            next.bytes = static_cast<std::uint64_t>(QFileInfo(*it).size());
        if (!next.sound.empty())
            next.sound = now(next.sound);
        const std::string to = now(key);
        if (to == key && next == clip)
            continue;
        if (to != key)
            command.clips[key] = std::nullopt;
        command.clips[to] = next;
    }
    if (!change(std::move(command)))
        return;
    if (Edit* e = edit())
        e->relinkAll(moved);
}

// ---- sound recorded apart ----------------------------------------------------------------

void Media::setWorking(const QString& what) {
    if (what == working_)
        return;
    working_ = what;
    emit workingChanged();
}

void Media::syncSound() {
    if (!syncing_.isEmpty())
        return;
    QStringList pictures;
    QStringList sounds;
    for (const QString& key : pickedKeys()) {
        const MediaItem& item = all_[key];
        if (item.offline)
            continue;
        if (item.kind == QLatin1String("video") && !item.probe.audioCodec.isEmpty())
            pictures << key;
        else if (item.kind == QLatin1String("audio"))
            sounds << key;
    }
    if (pictures.isEmpty() || sounds.isEmpty()) {
        emit notice(tr("Pick the pictures and the sound recordings that go with them. The "
                       "pictures need sound of their own to be matched by."));
        return;
    }
    syncing_ = pictures + sounds;
    setWorking(tr("Listening to %n clip(s)…", nullptr, static_cast<int>(syncing_.size())));
    trySync();
}

void Media::trySync() {
    auto* art = qmlEngine(this)->singletonInstance<ClipArt*>("MunkiCast", "ClipArt");
    if (syncing_.isEmpty() || !art)
        return;
    connect(art, &ClipArt::ready, this, &Media::trySync, Qt::UniqueConnection);
    bool waiting = false;
    for (const QString& key : std::as_const(syncing_)) {
        const QString file = fileOf(key);
        if (!art->built(file, true)) {
            art->request(file, true);
            waiting = true;
        }
    }
    if (waiting)
        return;
    struct Heard {
        QString key;
        QVector<float> loud;
    };
    QVector<Heard> pictures;
    QVector<Heard> sounds;
    for (const QString& key : std::exchange(syncing_, {})) {
        const bool sound = kindOf(fileOf(key)) == QLatin1String("audio");
        (sound ? sounds : pictures).push_back({key, art->envelope(fileOf(key))});
    }
    QThreadPool::globalInstance()->start([self = QPointer<Media>(this), pictures, sounds,
                                          project = projectDir_] {
        struct Pair {
            QString picture;
            QString sound;
            double offset;
        };
        QVector<Pair> pairs;
        for (const Heard& p : pictures) {
            double best = 0.0;
            Pair pair;
            for (const Heard& s : sounds)
                if (const auto m = lcut::match_sound({p.loud.data(), std::size_t(p.loud.size())},
                                                     {s.loud.data(), std::size_t(s.loud.size())},
                                                     ClipArt::kEnvelopeRate);
                    m && m->score > best) {
                    best = m->score;
                    pair = {p.key, s.key, m->offset};
                }
            if (best > 0.0)
                pairs.push_back(pair);
        }
        QMetaObject::invokeMethod(
            qApp,
            [self, pairs, tried = int(pictures.size()), project] {
                if (!self)
                    return;
                self->setWorking({});
                if (self->projectDir_ != project)
                    return;
                QHash<QString, QPair<std::string, double>> with;
                QStringList keys;
                for (const Pair& p : pairs) {
                    with.insert(p.picture, {self->inner(self->fileOf(p.sound)), p.offset});
                    keys << p.picture;
                }
                PoolCommand command;
                command.label = "Sync sound";
                for (const QString& key : std::as_const(keys)) {
                    const PoolClip* held = self->said(key);
                    PoolClip next = held ? *held : PoolClip{};
                    next.sound = with[key].first;
                    next.sound_offset = with[key].second;
                    command.clips[self->inner(key)] = next;
                }
                if (!command.clips.empty())
                    self->change(std::move(command));
                emit self->notice(tr("Matched sound to %1 of %2.").arg(pairs.size()).arg(tried));
            },
            Qt::QueuedConnection);
    });
}

void Media::unsyncSound() {
    say("Unsync sound", pickedKeys(), [](PoolClip& c) {
        c.sound.clear();
        c.sound_offset = 0.0;
    });
}

// ---- the page's keys ---------------------------------------------------------------------

bool Media::perform(const QString& verb) {
    Edit* e = edit();
    if (verb.startsWith(QLatin1String("rate-")))
        rate(verb.mid(5).toInt());
    else if (verb == QLatin1String("good"))
        setGood(pickedMap().value(QStringLiteral("good")).toInt() != 1);
    else if (verb == QLatin1String("reject"))
        setRejected(pickedMap().value(QStringLiteral("rejected")).toInt() != 1);
    else if (verb == QLatin1String("next-clip"))
        step(1);
    else if (verb == QLatin1String("previous-clip"))
        step(-1);
    else if (verb == QLatin1String("select-all"))
        pickAll();
    else if (verb == QLatin1String("deselect"))
        pickNone();
    else if (verb == QLatin1String("remove"))
        removeFromBin();
    else if (verb == QLatin1String("undo"))
        undo();
    else if (verb == QLatin1String("redo"))
        redo();
    else if (verb == QLatin1String("marker") && e)
        e->markSource();
    else if (verb == QLatin1String("subclip") && e)
        e->subclipSource();
    else if (verb == QLatin1String("find") || verb == QLatin1String("keywords") ||
             verb == QLatin1String("rename") || verb == QLatin1String("new-bin") ||
             verb == QLatin1String("import"))
        emit asked(verb);
    else
        return false;
    return true;
}

} // namespace munkicast::ui
