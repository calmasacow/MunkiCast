// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QAbstractListModel>
#include <QFileSystemWatcher>
#include <QHash>
#include <QObject>
#include <QPair>
#include <QProcess>
#include <QQmlEngine>
#include <QSet>
#include <QString>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVariantList>

#include <ldoc/document.hpp>
#include <ldoc/pool.hpp>

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace munkicast::ui {

struct Delivery;

/// What a file turned out to be when it was opened.
struct MediaProbe {
    int width = 0;
    int height = 0;
    double seconds = 0.0;
    double fps = 0.0;
    QString codec;
    QString audioCodec;
    int channels = 0;
    int sampleRate = 0;
    /// The start timecode the camera wrote, and when it says it was shot. Often neither.
    QString timecode;
    QString shot;

    friend bool operator==(const MediaProbe&, const MediaProbe&) = default;
};

/// One row of the pool: a file, or a stretch of one.
struct MediaItem {
    /// What names it everywhere outside this class: its path, and for a subclip that and "#id".
    QString key;
    QString path;
    QString name;
    /// The folder it is in: "Recordings", "SourceMedia", or whatever it is called elsewhere.
    QString folder;
    QString kind; ///< "video", "audio" or "still".
    qint64 bytes = 0;
    qint64 modified = 0; // seconds since the epoch
    bool offline = false;
    int used = 0; ///< Times it is on a timeline.

    // Filled in by the prober, which runs behind the listing rather than inside it.
    bool probed = false;
    MediaProbe probe;
    /// What has been said about it. See `ldoc::PoolClip`.
    ldoc::PoolClip said;

    /// Its own length: a subclip's is not its file's.
    [[nodiscard]] double seconds() const;
    friend bool operator==(const MediaItem&, const MediaItem&) = default;
};

/// A file waiting to be written, being written, or finished.
struct ExportJob {
    QString id;
    QString source;
    QString destination;
    QString preset;
    /// Queued, Running, Done, Failed, Cancelled -- as a string, because that is what the panel
    /// draws and there is nothing else that reads it.
    QString state;
    double progress = 0.0;
    QString error;
    /// A timeline being exported rather than a file being converted: where its plan was
    /// written, and how long it is.
    QString plan;
    double seconds = 0.0;
    bool cancelled = false;
    /// What it is for when it is not an export: "proxy" or "scenes".
    QString kind{};
    /// The key of the clip it is about, for those.
    QString about{};
    /// Where the picture changes, in seconds, as they are found.
    QVector<double> scenes{};
    /// How tall a small copy is, or 0 for as tall as what it is of.
    int height = 0;
};

/// The media pool: what a project has to work with, how it is arranged, and what is being made
/// from it. The Media page and the Edit page's pool are two views of this one thing, so a bin
/// made on either is on both.
///
/// The files are listed at once and opened afterwards. Probing starts a process for each, so it
/// happens on a worker thread, one file at a time, with the results filled into rows that are
/// already on screen.
///
/// Everything said about a clip and every bin is one `ldoc::Pool` with an undo stack of its own,
/// written to the project's `Media.json` as each change is made.
class Media : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(bool hasProject READ hasProject NOTIFY binsChanged)
    /// The row the player and the details panel follow, or -1.
    Q_PROPERTY(int selected READ selected NOTIFY selectedChanged)
    /// Everything about that file.
    Q_PROPERTY(QVariantMap selectedItem READ selectedItem NOTIFY selectedChanged)
    /// What everything picked has in common, for editing several at once.
    Q_PROPERTY(QVariantMap picked READ pickedMap NOTIFY selectedChanged)
    Q_PROPERTY(int pickedCount READ pickedCount NOTIFY selectedChanged)

    Q_PROPERTY(QVariantList queue READ queue NOTIFY queueChanged)
    Q_PROPERTY(bool exporting READ exporting NOTIFY queueChanged)
    /// What the presets are called, in the order the menu shows them.
    Q_PROPERTY(QStringList presets READ presets CONSTANT)
    /// How many rows are listed. `rowCount` is not a property, and a QML binding on a model's
    /// length has to have something to attach to.
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    /// Only what has every one of these words somewhere in what is known about it.
    Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY filterChanged)
    /// And only what passes these: [{field, op, value}], the same rules a smart bin has.
    Q_PROPERTY(QVariantList filterRules READ filterRules NOTIFY filterChanged)
    /// Which column the rows are in order of, or empty for the order the bin has.
    Q_PROPERTY(QString sortKey READ sortKey NOTIFY sortChanged)
    Q_PROPERTY(bool sortDown READ sortDown NOTIFY sortChanged)

    /// The bins filled by hand: the project's system bins, then the operator's own, each after
    /// the one it is in.
    Q_PROPERTY(QVariantList bins READ bins NOTIFY binsChanged)
    /// Every bin there is, as the rows of a tree with its closed branches left out.
    Q_PROPERTY(QVariantList tree READ tree NOTIFY binsChanged)
    /// The bin being shown, by id. Empty for the top of the pool.
    Q_PROPERTY(QString openBin READ openBin NOTIFY binsChanged)
    Q_PROPERTY(QVariantMap openPlace READ openPlace NOTIFY binsChanged)
    Q_PROPERTY(QStringList keywords READ keywords NOTIFY binsChanged)
    Q_PROPERTY(int offlineCount READ offlineCount NOTIFY binsChanged)

    Q_PROPERTY(bool canUndo READ canUndo NOTIFY binsChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY binsChanged)
    /// Rating a clip goes on to the next one.
    Q_PROPERTY(bool autoAdvance READ autoAdvance WRITE setAutoAdvance NOTIFY optionsChanged)
    /// Play the small copies where there are any. Exports never do.
    Q_PROPERTY(bool proxies READ proxies WRITE setProxies NOTIFY optionsChanged)
    /// What small copies are made as: "h264" or "prores", and how tall, or 0 for full size.
    Q_PROPERTY(QString proxyFormat READ proxyFormat WRITE setProxyFormat NOTIFY optionsChanged)
    Q_PROPERTY(int proxyHeight READ proxyHeight WRITE setProxyHeight NOTIFY optionsChanged)
    /// What is being worked out behind the page, in words, or empty.
    Q_PROPERTY(QString working READ working NOTIFY workingChanged)

public:
    enum Roles {
        PathRole = Qt::UserRole + 1,
        KeyRole,
        NameRole,
        FolderRole,
        KindRole,
        SizeRole,
        ModifiedRole,
        DurationRole,
        SecondsRole,
        ResolutionRole,
        FpsRole,
        CodecRole,
        AudioCodecRole,
        TimecodeRole,
        ProbedRole,
        PickedRole,
        OfflineRole,
        UsedRole,
        RatingRole,
        GoodRole,
        RejectedRole,
        ColorRole,
        KeywordsRole,
        SubclipRole,
        MarkedRole,
        SyncedRole,
        ProxyRole,
        DescriptionRole,
        CommentsRole,
        SceneRole,
        ShotRole,
        TakeRole,
        CameraRole,
        InRole,
        OutRole,
    };

    /// Created by the QML engine, which is where it finds `Document` to follow the open
    /// project from.
    static Media* create(QQmlEngine* engine, QJSEngine*);

    ~Media() override;

    [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role) const override;
    [[nodiscard]] QHash<int, QByteArray> roleNames() const override;

    [[nodiscard]] bool hasProject() const { return !projectDir_.isEmpty(); }
    [[nodiscard]] QVariantList queue() const;
    [[nodiscard]] bool exporting() const { return running_ != nullptr; }
    [[nodiscard]] QStringList presets() const;
    [[nodiscard]] int count() const { return static_cast<int>(items_.size()); }
    [[nodiscard]] const QVector<MediaItem>& items() const { return items_; }

    /// List it again. Cheap: it is a few directory reads.
    Q_INVOKABLE void refresh();
    /// The file extensions this build will import, for a chooser's filter.
    Q_INVOKABLE [[nodiscard]] QStringList mediaSuffixes() const;
    /// "video", "audio" or "still" by a file's extension, or empty when it is none of them.
    [[nodiscard]] static QString kindOf(const QString& path);

    // ---- which clips ----------------------------------------------------------------

    [[nodiscard]] int selected() const;
    [[nodiscard]] QVariantMap selectedItem() const;
    [[nodiscard]] QVariantMap pickedMap() const;
    [[nodiscard]] int pickedCount() const { return static_cast<int>(picked_.size()); }
    /// The keys of everything picked, in the order they are listed.
    Q_INVOKABLE [[nodiscard]] QStringList pickedKeys() const;
    /// Pick a row: alone, or "toggle" it in or out, or everything up to it with "range".
    Q_INVOKABLE void pick(int row, const QString& how = {});
    Q_INVOKABLE void pickAll();
    Q_INVOKABLE void pickNone();
    /// Files on a disk, looked at from where they are, in place of whatever is picked. What is
    /// said is said about them, and saying something is what puts one in the pool.
    Q_INVOKABLE void look(const QStringList& paths);
    /// The clip `by` rows on. Stops at either end.
    Q_INVOKABLE void step(int by);

    // ---- what is said about them, which is done to everything picked ----------------

    Q_INVOKABLE void rate(int stars);
    Q_INVOKABLE void setGood(bool on);
    Q_INVOKABLE void setRejected(bool on);
    Q_INVOKABLE void setColor(int color);
    /// "description", "comments", "scene", "shot", "take" or "camera".
    Q_INVOKABLE void setNote(const QString& field, const QString& words);
    Q_INVOKABLE void addKeyword(const QString& word);
    Q_INVOKABLE void removeKeyword(const QString& word);
    /// The same for clips that were carried onto a keyword.
    Q_INVOKABLE void addKeywordTo(const QStringList& keys, const QString& word);
    /// Call one clip something other than its file's name. Nothing puts the name back.
    Q_INVOKABLE void renameClip(const QString& key, const QString& name);

    Q_INVOKABLE void addMarker(const QString& key, double at, const QString& name = {});
    Q_INVOKABLE void setMarkerName(const QString& key, const QString& marker, const QString& name);
    Q_INVOKABLE void removeMarker(const QString& key, const QString& marker);
    /// Keep a stretch of a clip as a clip of its own. Its key, or empty.
    Q_INVOKABLE QString addSubclip(const QString& key, double in, double out,
                                   const QString& name = {});
    Q_INVOKABLE void removeSubclips(const QStringList& keys);
    /// The marked range, kept with the clip. Negative is unmarked.
    void setMarks(const QString& key, double in, double out);

    /// Whether this is something the pool has.
    [[nodiscard]] bool holds(const QString& key) const { return all_.contains(key); }
    /// The file a key stands for.
    [[nodiscard]] QString fileOf(const QString& key) const;
    [[nodiscard]] QString nameOf(const QString& key) const;
    [[nodiscard]] const ldoc::PoolClip* said(const QString& key) const;
    [[nodiscard]] QVariantList markersOf(const QString& key) const;
    /// The path in full of a sound in `ldoc::PoolClip::sound`.
    [[nodiscard]] QString soundOf(const QString& key) const;

    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    [[nodiscard]] bool canUndo() const { return pool_.can_undo(); }
    [[nodiscard]] bool canRedo() const { return pool_.can_redo(); }
    /// One of the page's actions, by the name its key has. False for one it does not have.
    Q_INVOKABLE bool perform(const QString& verb);

    // ---- bins -----------------------------------------------------------------------
    //
    // A system bin is a window onto one of the project's folders, so a file copied in there
    // by any means appears with no import step. A bin the operator makes holds references to
    // files wherever they are, and a clip can be in as many as there is reason for. A smart bin
    // holds whatever passes its rules. The live bins hold the files the open scene collection
    // plays, one bin for each type of source, and follow it.

    [[nodiscard]] QVariantList bins() const;
    [[nodiscard]] QVariantList tree() const;
    [[nodiscard]] QString openBin() const { return open_bin_; }
    [[nodiscard]] QVariantMap openPlace() const;
    [[nodiscard]] QStringList keywords() const;
    [[nodiscard]] int offlineCount() const { return counts_.value(QStringLiteral("stock:offline")); }

    /// Show a bin's contents.
    Q_INVOKABLE void openBinById(const QString& id);
    /// Back to the pool's root, the bins themselves. Held here rather than in the panel,
    /// so leaving the Edit tab and coming back finds the pool where it was left.
    Q_INVOKABLE void closeBin();
    Q_INVOKABLE void toggleBranch(const QString& id);
    /// Make a bin, inside another if one is named. Returns its id, or empty when the name is
    /// unusable or already taken there.
    Q_INVOKABLE QString createBin(const QString& name, const QString& parent = {},
                                  bool shared = false);
    /// Rename or remove one the operator made. System bins are refused: their names are their
    /// folders' names, and renaming one here would say something the tree does not.
    Q_INVOKABLE bool renameBin(const QString& id, const QString& name);
    Q_INVOKABLE bool removeBin(const QString& id);
    Q_INVOKABLE bool moveBin(const QString& id, const QString& parent);
    Q_INVOKABLE void setBinColor(const QString& id, int color);
    /// Whether clips can be put in it by hand.
    Q_INVOKABLE [[nodiscard]] bool takesClips(const QString& id) const;
    /// Put clips in a bin as well as wherever else they are. On a keyword, gives it to them.
    Q_INVOKABLE void addToBin(const QStringList& keys, const QString& id);
    Q_INVOKABLE void moveToBin(const QStringList& keys, const QString& id);
    /// Take what is picked out of the bin that is open.
    Q_INVOKABLE void removeFromBin();

    /// Make a smart bin, or change the one with this id. Returns its id.
    Q_INVOKABLE QString saveSmartBin(const QString& id, const QString& name, bool any,
                                     const QVariantList& rules, bool shared);
    /// {name, any, rules, shared} of one, for changing it.
    Q_INVOKABLE [[nodiscard]] QVariantMap smartBin(const QString& id) const;
    /// How many clips some rules would find.
    Q_INVOKABLE [[nodiscard]] int wouldFind(bool any, const QVariantList& rules) const;

    [[nodiscard]] QString filter() const { return filter_; }
    void setFilter(const QString& text);
    [[nodiscard]] QVariantList filterRules() const;
    /// Ask one thing of what is listed. An empty value stops asking it.
    Q_INVOKABLE void setFilterRule(const QString& field, const QString& op, const QString& value);
    Q_INVOKABLE void clearFilters();
    [[nodiscard]] QString sortKey() const { return sort_key_; }
    [[nodiscard]] bool sortDown() const { return sort_down_; }
    /// In order of this. Asked for again, the other way up.
    Q_INVOKABLE void sortBy(const QString& key);

    // ---- bringing media in, and finding it again -------------------------------------

    /// Bring files into the pool.
    ///
    /// With `copy`, each is copied into SourceMedia first and the bin references the copy, so
    /// the project carries its own media and still opens when the original is unplugged.
    /// Without it the bin references where they are.
    Q_INVOKABLE int importMedia(const QStringList& paths, const QString& binId, bool copy);
    /// The same, with anything that would take long to copy copied behind the page.
    Q_INVOKABLE void bringIn(const QStringList& paths, const QString& binId, bool copy);
    /// Whatever was let go over a bin: folders become bins, and files are put in it, where they
    /// are. Over nothing that can hold them, they go in a bin called Imported.
    Q_INVOKABLE void takeIn(const QStringList& paths, const QString& binId);
    Q_INVOKABLE [[nodiscard]] QStringList localPaths(const QList<QUrl>& urls) const;
    /// Everything in a folder, and in the folders in it, as bins of the same shape.
    Q_INVOKABLE void addFolder(const QString& folder, const QString& parent = {});

    /// Look through a folder, and everything in it, for the files that are missing.
    Q_INVOKABLE void relinkFrom(const QString& folder);
    Q_INVOKABLE void relinkTo(const QString& key, const QString& path);

    // ---- work on clips ---------------------------------------------------------------

    /// Find the recording among those picked that each picture belongs with, by listening.
    Q_INVOKABLE void syncSound();
    Q_INVOKABLE void unsyncSound();
    /// Make a small copy of each clip picked, to edit with.
    Q_INVOKABLE void makeProxies();
    /// Cut a clip up wherever the picture changes, into subclips in a bin of their own.
    Q_INVOKABLE void findScenes(const QString& key);
    /// What to play for a file: its small copy when there is one and they are being used.
    [[nodiscard]] QString playPath(const QString& path) const;
    /// The same as an address, whatever characters the name has in it.
    Q_INVOKABLE [[nodiscard]] QUrl playUrl(const QString& path) const;
    /// Already-probed metadata for a file, if the pool's background prober has read it.
    [[nodiscard]] const MediaProbe* knownProbe(const QString& path) const;

    [[nodiscard]] bool autoAdvance() const { return auto_advance_; }
    void setAutoAdvance(bool on);
    [[nodiscard]] bool proxies() const { return proxies_; }
    void setProxies(bool on);
    [[nodiscard]] QString proxyFormat() const;
    void setProxyFormat(const QString& format);
    [[nodiscard]] int proxyHeight() const;
    void setProxyHeight(int height);
    [[nodiscard]] QString working() const { return working_; }

    // ---- the export queue ------------------------------------------------------------

    /// Queue a job. `preset` is one of `presets()`; the destination is derived from the source
    /// name and the preset, inside the project's Exports folder.
    Q_INVOKABLE void enqueue(const QString& sourcePath, const QString& preset);
    /// Queue every file picked.
    Q_INVOKABLE void enqueuePicked(const QString& preset);
    /// Queue a timeline, under `name`. Empty if there is nowhere for it to go; otherwise the
    /// job's id.
    QString enqueueTimeline(Delivery delivery, const QString& name);
    Q_INVOKABLE void cancelJob(const QString& id);
    /// Drop everything that has finished, failed or been cancelled.
    Q_INVOKABLE void clearFinished();

    /// Called by Document when a project is opened or closed.
    void setProjectDirectory(const QString& dir);

signals:
    void countChanged();
    void filterChanged();
    void sortChanged();
    void binsChanged();
    void selectedChanged();
    void queueChanged();
    void optionsChanged();
    void workingChanged();
    void notice(const QString& text);
    /// The clip being looked at is another one: what the viewer should have open.
    void currentChanged(const QString& key);
    /// What has been said about clips changed.
    void saidChanged();
    /// Something the page has to ask for: "find", "keywords", "rename", "new-bin", "import".
    void asked(const QString& what);

private:
    /// Private so that `create` is the only way in.
    ///
    /// A QML singleton with a public default constructor gets default-constructed, and the
    /// `create` overload -- which is where it is wired to `Document` -- is never called. That
    /// fails quietly: the workspace comes up with no project and refuses every edit, saying
    /// only "open a project first" about one that is already open.
    explicit Media(QObject* parent = nullptr);

    struct Seen {
        qint64 bytes = 0;
        qint64 modified = 0;
        bool probed = false;
        MediaProbe probe;
    };

    struct DiskFile {
        QString path;
        QString name;
        QString folder;
        QString system_bin;
        QString kind;
        qint64 bytes = 0;
        qint64 modified = 0;
    };

    struct ProbeResult {
        QString path;
        qint64 bytes = 0;
        qint64 modified = 0;
        MediaProbe found;
        std::uint64_t gen = 0;
    };

    void scan(bool scan_disk = true, bool scan_timelines = true);
    void rebuildAllFromDiskAndPool();
    /// Take note of the files the open scene collection plays.
    void followLive(const ldoc::Project& show);
    /// Put them in `all_`, without making them part of the pool.
    void addLive();
    /// See whether they are there, on another thread: shows are played off network drives.
    void lookAtLive();
    [[nodiscard]] int timesUsed(const MediaItem& item) const;
    bool rebuildView(bool recount = true);
    void invalidateMetaCaches();
    /// Put `next` on screen, moving no row that does not have to move.
    void show(QVector<MediaItem> next);
    void rebuildRowIndex();
    [[nodiscard]] MediaItem itemFor(const std::string& key, const QString& path,
                                    const DiskFile* cached_disk = nullptr) const;
    [[nodiscard]] ldoc::ClipFacts factsOf(const MediaItem& item, qint64 today_epoch) const;
    void arrange(QVector<MediaItem>& rows) const;
    void probeNext();
    /// What is said goes to these: the files looked at, or else the clips picked.
    [[nodiscard]] QStringList subjects() const;
    void runProbeWorker();
    void applyPendingProbes();
    [[nodiscard]] class Edit* edit() const;

    void loadPool();
    void scheduleSave();
    void dispatchSave();
    void flushSave(bool wait_for_disk);
    void runSaveWorker();
    /// The key inside the pool for one outside it, and back.
    [[nodiscard]] std::string inner(const QString& key) const;
    [[nodiscard]] QString outer(const std::string& key) const;
    bool change(ldoc::PoolCommand command, const QString& gesture = {},
                bool suppress_selection = false);
    bool say(const char* label, const QStringList& keys,
             const std::function<void(ldoc::PoolClip&)>& what, const QString& gesture = {},
             bool suppress_selection = false);
    /// `say`, and then on to the next clip if that is what rating does.
    void judge(const char* label, const std::function<void(ldoc::PoolClip&)>& what);
    [[nodiscard]] const ldoc::PoolBin* bin(const QString& id) const;
    [[nodiscard]] bool nameTaken(const QString& name, const ldoc::Id& parent,
                                 const ldoc::Id& except) const;
    void setCurrent(const QString& key);
    void relink(const QHash<QString, QString>& moved);
    void setWorking(const QString& what);
    void trySync();
    /// Where a file's small copy would be, short of its ending, and where it is, if there is one.
    void refreshProxies();
    [[nodiscard]] QString proxyPath(const QString& path) const;
    [[nodiscard]] QString proxyOf(const QString& path) const;
    void addJob(ExportJob job);

    void startNextJob();
    /// A path in Exports that nothing is using.
    [[nodiscard]] QString freeDestination(const QString& name, const QString& suffix) const;
    void finishJob(const QString& state, const QString& error);
    void finishScenes(const ExportJob& job);

    QString projectDir_;
    std::uint64_t project_gen_ = 0;
    /// Files found in the project's own folders on the last disk scan.
    QVector<DiskFile> disk_files_;
    QHash<QString, int> disk_index_;
    /// Everything the pool has, by key, and in canonical discovery order.
    QHash<QString, MediaItem> all_;
    QStringList order_;
    QHash<QString, QString> folder_of_;
    QHash<QString, QStringList> keys_for_path_;
    /// The live bins: a type of source, and the files of it.
    QVector<QPair<QString, QStringList>> live_;
    struct LiveFile {
        bool seen = false; ///< Until it has been looked for it counts as there.
        bool present = true;
        qint64 bytes = 0;
        qint64 modified = 0;
        friend bool operator==(const LiveFile&, const LiveFile&) = default;
    };
    QHash<QString, LiveFile> live_files_;
    /// Those that are in `all_` only because the show plays them.
    QSet<QString> live_only_;
    bool looking_at_live_ = false;
    /// What is listed of it, and each visible key's row index.
    QVector<MediaItem> items_;
    QHash<QString, int> row_of_key_;
    QString filter_;
    std::vector<ldoc::PoolRule> rules_;
    QString sort_key_;
    bool sort_down_ = false;
    QSet<QString> picked_;
    QString current_;
    /// The files being looked at outside the pool's list. Never at the same time as `picked_`.
    QStringList looked_;
    /// Where a run of rows is taken from.
    QString anchor_;

    ldoc::PoolHistory pool_;
    /// Why the pool must not be written, when what was there could not be read.
    QString pool_locked_;
    bool pool_dirty_ = false;
    /// The bins that are in every project, as they are on disk.
    std::string shared_text_;
    QString open_bin_;
    QSet<QString> closed_;
    /// How many clips each bin has, by id.
    QHash<QString, int> counts_;
    /// Every stretch of every file that is on a timeline, in seconds.
    QHash<QString, QVector<QPair<double, double>>> used_;
    mutable QStringList keywords_cache_;
    mutable bool keywords_stale_ = true;
    mutable QVariantList bins_cache_;
    mutable bool bins_stale_ = true;
    mutable QVariantList tree_cache_;
    mutable bool tree_stale_ = true;
    /// Cached proxy directory listing and path hashes, so `proxyOf` never hashes or stats in paint.
    QHash<QString, QString> existing_proxies_;
    bool proxies_scanned_ = false;
    struct ProxyEntry {
        qint64 bytes = -1;
        qint64 modified = -1;
        QString stem;
        QString fullPath;
    };
    mutable QHash<QString, ProxyEntry> proxy_cache_;
    bool auto_advance_ = true;
    bool proxies_ = false;
    class Preferences* preferences_ = nullptr;
    QString working_;
    QStringList syncing_;

    /// Background pool saver: coalesces rapid pool edits and writes Media.json atomically off
    /// the UI thread, flushing synchronously before project switches and application exit.
    struct SaveRequest {
        std::filesystem::path dir;
        std::filesystem::path shared_file;
        ldoc::Pool pool;
        /// The shared bins, only when this project changed them.
        std::optional<std::string> shared;
        std::uint64_t gen = 0;
    };
    QTimer save_timer_;
    std::mutex save_mutex_;
    std::condition_variable save_cv_;
    std::optional<SaveRequest> save_pending_;
    bool save_writing_ = false;
    bool save_stopping_ = false;
    std::thread save_thread_;

    /// In-process background prober pool using libavformat: multiple workers probe files
    /// concurrently and deliver results in batches to keep the UI thread responsive.
    struct ProbeRequest {
        QString path;
        qint64 bytes = 0;
        qint64 modified = 0;
        std::uint64_t gen = 0;
    };
    std::atomic<bool> probe_stopping_{false};
    std::mutex probe_mutex_;
    std::condition_variable probe_cv_;
    std::vector<ProbeRequest> probe_queue_;
    std::vector<ProbeResult> probe_done_;
    bool probe_delivery_scheduled_ = false;
    int probe_active_ = 0;
    QSet<QString> probe_queued_;
    std::vector<std::thread> probe_workers_;
    // ponytail: remembered for the session and no longer, so a big project is probed again each
    // time it is opened. Keep these in CacheMedia if that is ever felt.
    QHash<QString, Seen> seen_;
    QTimer rescan_;
    QTimer watcher_debounce_;
    QSet<QString> watched_dirs_;

    QVector<ExportJob> queue_;
    std::unique_ptr<QProcess> running_;
    QString running_id_;
    double running_duration_ = 0.0;
    /// Written to `<name>.part` and renamed on success, so a cancelled or failed export never
    /// leaves a file that looks finished.
    QString running_partial_;
    QString running_destination_;

    QFileSystemWatcher watcher_;
};

} // namespace munkicast::ui
