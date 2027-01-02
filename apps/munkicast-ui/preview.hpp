// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ldoc/document.hpp"
#include "lcomp/preview.hpp"

#include <QObject>
#include <QImage>
#include <QString>
#include <QTimer>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>
#include <chrono>
#include <filesystem>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <string_view>

class QJSEngine;
class QProcess;
class QQmlEngine;

namespace munkicast::ui {

class ProgramImageProvider;

/// The program picture, as published by `munkicast-render`.
///
/// This process does not composite. It sends the document when the session says it changed and
/// keeps the latest frame of each canvas for the panel to draw. A remote session will do the
/// same send; the renderer does not know which parent it has (ADR-0040).
class Preview : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    /// Bumped when a commit's frames have been copied. The image URL carries it so Qt reloads.
    Q_PROPERTY(int generation READ generation NOTIFY changed)
    Q_PROPERTY(QVariantList projectorList READ projectors NOTIFY projectorsChanged)
    Q_PROPERTY(bool rendererAttached READ rendererAttached NOTIFY changed)
    /// Whether the renderer is writing a file right now. Reported by the renderer rather than
    /// assumed from the request: the encoder opens over there, and it can fail to.
    Q_PROPERTY(bool replayActive READ replayActive NOTIFY recordingChanged)
    Q_PROPERTY(bool replaySaving READ replaySaving NOTIFY recordingChanged)
    Q_PROPERTY(qulonglong replayBytes READ replayBytes NOTIFY recordingChanged)
    Q_PROPERTY(qulonglong replayDurationMs READ replayDurationMs NOTIFY recordingChanged)
    Q_PROPERTY(QString lastReplayPath READ lastReplayPath NOTIFY recordingChanged)
    Q_PROPERTY(bool outputPending READ outputPending NOTIFY recordingChanged)
    Q_PROPERTY(bool streaming READ streaming NOTIFY recordingChanged)
    Q_PROPERTY(bool streamingPending READ streamingPending NOTIFY recordingChanged)
    Q_PROPERTY(bool recording READ recording NOTIFY recordingChanged)
    Q_PROPERTY(bool recordingPending READ recordingPending NOTIFY recordingChanged)
    Q_PROPERTY(QString recordingPath READ recordingPath NOTIFY recordingChanged)

  public:
    /// Not default-constructible. Qt's singleton registration prefers a default constructor
    /// over `create()`, and `create()` is the only one of the two that is handed the engine
    /// the image provider has to be installed on.
    explicit Preview(QObject* parent);
    ~Preview() override;

    /// The renderer to spawn. Call before the QML engine instantiates the singleton.
    static void configure(std::filesystem::path renderer);
    static Preview* create(QQmlEngine* engine, QJSEngine*);

    [[nodiscard]] int generation() const;
    [[nodiscard]] bool rendererAttached() const;
    [[nodiscard]] QImage snapshot(const QString& canvasId) const;
    Q_INVOKABLE [[nodiscard]] QVariantMap renderStats(const QString& canvasId) const;
    Q_INVOKABLE void resetStats();
    Q_INVOKABLE [[nodiscard]] QVariantMap outputStats() const;
    /// Figures for one destination row, or an empty map when that row is not running.
    /// Carries `bitrateKbps` as well: the renderer reports bytes, and the rate is measured here
    /// against the wall clock rather than sent per frame.
    Q_INVOKABLE [[nodiscard]] QVariantMap outputStatsFor(const QString& outputId) const;
    Q_INVOKABLE [[nodiscard]] QVariantList captureStats() const;
    /// Stops the render process and starts a fresh one with the latest document, so settings
    /// read at its start (Edit > Preferences) take effect.
    void restart();
    Q_INVOKABLE [[nodiscard]] QVariantMap audioLevel(const QString& nodeId) const;

    /// Empty until a frame has arrived for this canvas, which is when the panel keeps its own
    /// "no pipeline attached" wording. An empty id is the first canvas (ADR-0027).
    Q_INVOKABLE [[nodiscard]] QString caption(const QString& canvasId) const;
    Q_INVOKABLE [[nodiscard]] bool hasFrame(const QString& canvasId) const;
    /// The id the image URL is keyed by. Empty until a document has named a canvas.
    Q_INVOKABLE [[nodiscard]] QString canvasKey(const QString& canvasId) const;
    Q_INVOKABLE void requestSize(QObject* owner, int edge);
    Q_INVOKABLE QString studioPreviewKey() const;
    /// -1 releases the manual transition; [0, 1] mixes Main and its linked destinations.
    Q_INVOKABLE void setManualTransition(double progress);
    Q_INVOKABLE QString setFilterTarget(const QString& owner);
    /// A small picture of one source, scene or node, for a thumbnail or a settings dialog.
    ///
    /// `slot` names the asker ("sources", "settings"), so two panels previewing different
    /// things do not fight over one target the way a single slot would. An empty `owner`
    /// releases that slot. Returns the canvas key to put in an `image://program/` URL, or
    /// empty when nothing is being previewed.
    ///
    /// Each live slot costs one composite per tick, so callers keep the count small: the
    /// source list previews only the selected row, not every visible one.
    Q_INVOKABLE QString setPreviewTarget(const QString& slot, const QString& owner);

    /// The same, with the settings the operator is *editing* standing in for the stored ones.
    ///
    /// The plain overload previews a source as it is, which is right while a text field is being
    /// typed into -- reconfiguring the worker on every keystroke blanks the picture on the way to
    /// each digit of a resolution. A discrete choice is different: picking a file or a device is
    /// one event with one answer, and the operator is picking it *because* they want to see it.
    /// So the dialog calls this one from those commits, and the plain one everywhere else.
    Q_INVOKABLE QString setPreviewTargetWith(const QString& slot, const QString& owner,
                                             const QVariantMap& overrides);

    /// Whether a still of this source has been kept from some earlier preview of it.
    Q_INVOKABLE [[nodiscard]] bool hasStill(const QString& sourceId) const;

    /// Draw one source into the "thumbs" slot so a still of it is kept, for a dialog showing a
    /// grid of sources that have never been selected. One at a time, by design: each live slot
    /// costs the renderer a composite per tick.
    Q_INVOKABLE QString keepStill(const QString& sourceId);

    /// Projectors use renderer-owned GPU windows, independent of dock resolution/UI activity.
    Q_INVOKABLE QVariantList projectorScreens() const;
    Q_INVOKABLE QVariantList projectors() const { return projectors_; }
    Q_INVOKABLE bool openProjector(const QString& canvasId, bool preview, bool fullscreen,
                                  const QString& screen);
    Q_INVOKABLE void closeProjector(int id);
    Q_INVOKABLE void closeProjectors();

    /// The latest document. Called from the session's change notification, never from the
    /// return of the command that caused it (ADR-0024). A snapshot already in flight is not
    /// sent twice: the newest one goes when the renderer acknowledges.
    void publish(const ldoc::Project& project);

    /// One source setting as it stands in the project that was last published, which is not
    /// necessarily what the document holds: this is where the asset cache's path substitution
    /// has happened. For the self-check, which has no other way to see what the renderer was
    /// actually handed. Empty when the source or the key is not there.
    [[nodiscard]] std::string publishedSourceSetting(const QString& sourceId,
                                                     std::string_view key) const;

    /// Keeps the picture moving while something on it is live.
    ///
    /// The preview is otherwise published only when the document changes (ADR-0024), which is
    /// right for a scene made of colours and stills: nothing moves until someone moves it. A
    /// screen source breaks that assumption -- the picture changes because the desktop changed,
    /// not because the project did -- so a canvas holding one republishes on a timer.
    ///
    /// The rate is the canvas's own `fps`, not the monitor's and not a constant. A 30fps show
    /// previewed at 60 would be showing something the programme will never be, and the canvas
    /// already carries the exact rational to use (ADR-0013 on why it is never a double).
    void setLive(bool live, ldoc::Fps rate);

    friend class ProgramImageProvider;

    [[nodiscard]] bool recording() const { return recording_; }

    [[nodiscard]] bool recordingPending() const { return recording_pending_ && !streaming_mode_; }
    [[nodiscard]] QString recordingPath() const { return recording_path_; }
    /// Start writing `encodeId` to `path`, or stop the recording destination. The answer
    /// arrives as `recordingChanged`, or as a notice when the encoder would not open.
    Q_INVOKABLE void startRecording(const QString& encodeId, const QString& path);
    /// Start every one of `Document::recordingTargets`. `stopRecording` stops them all.
    Q_INVOKABLE void startRecordings(const QVariantList& targets);
    Q_INVOKABLE void stopRecording(const QString& encodeId);

    [[nodiscard]] bool streaming() const { return streaming_; }

    [[nodiscard]] bool streamingPending() const { return recording_pending_ && streaming_mode_; }

    Q_INVOKABLE void startStreaming(const QString& outputId);
    Q_INVOKABLE void stopStreaming();

    bool replayActive() const { return replay_; }
    bool replaySaving() const { return replay_saving_; }
    bool outputPending() const { return recording_pending_; }
    qulonglong replayBytes() const { return replay_bytes_; }
    qulonglong replayDurationMs() const { return replay_duration_ms_; }
    QString lastReplayPath() const { return replay_path_; }
    Q_INVOKABLE void startReplay();
    Q_INVOKABLE void stopReplay();
    Q_INVOKABLE void saveReplay(const QString& path);

  signals:
    void changed();
    void projectorsChanged();
    void recordingChanged();
    void replaySaved(const QString& path, const QString& error);
    void notice(const QString& text);

  private:
    struct Held;
    struct State;
    struct Link;

    void start();
    void queueProjector(const QByteArray& request);
    void flushProjectors();
    void tick();
    void schedule_tick();
    void try_send();
    void update_size();
    struct Received;
    void on_received(Received& item);
    void stop_reader();
    void on_writable();
    void lose(const QString& why);
    void reap(bool patient);
    void report(const QString& text);
    void send_record(const QString& encodeId, const QString& path, bool start,
                     const ldoc::Id& output = ldoc::Id::nil(),
                     lcomp::RecordOperation operation = lcomp::RecordOperation::Output);
    [[nodiscard]] QString resolve(const QString& canvasId) const;

    std::filesystem::path renderer_;
    std::shared_ptr<State> state_;
    QString first_canvas_;
    std::unique_ptr<Link> link_;
    QTimer* live_ = nullptr;
    QTimer* projector_poll_ = nullptr;
    QVariantList projectors_;
    QString projector_error_;
    unsigned next_projector_ = 1;
    std::chrono::nanoseconds live_period_{};
    std::chrono::steady_clock::time_point live_deadline_{};
    bool output_stats_available_ = false;
    /// Counters since the last reset, and since when, for a rate rather than a total.
    struct Meter {
        std::uint64_t frames = 0, missed = 0, lag = 0, bytes = 0;
        std::uint64_t base_frames = 0, base_missed = 0, base_lag = 0, base_bytes = 0;
        std::chrono::steady_clock::time_point since{};

        void take(std::uint64_t now_frames, std::uint64_t now_missed, std::uint64_t now_lag,
                  std::uint64_t now_bytes);
        void reset();
        [[nodiscard]] QVariantMap read(const QString& owner, bool available) const;
    };
    /// The destination being watched, and which it is.
    Meter output_meter_;
    QString output_owner_;
    /// Every destination that is running, by its row in Outputs. A row that is not here has no
    /// figures, which is a different thing from having zeroes.
    std::map<QString, Meter> meters_;
    bool program_live_ = false;
    std::chrono::steady_clock::time_point transition_until_{};
    QProcess* key_lookup_ = nullptr;
#ifdef __APPLE__
    unsigned key_request_ = 0; ///< An answer from the keychain to an earlier one is dropped.
#endif
    void syncReplay();
    bool replay_ = false, replay_saving_ = false;
    std::uint64_t replay_bytes_ = 0, replay_duration_ms_ = 0;
    QString replay_path_;
    bool streaming_mode_ = false; // Identifies the pending control operation.
    bool streaming_ = false;
    ldoc::Id streaming_output_ = ldoc::Id::nil();
    /// What the last Record started, one per recorder.
    std::vector<lcomp::RecordRequest> recordings_;
    /// Waiting for the one before to be answered.
    std::deque<lcomp::RecordRequest> record_queue_;
    /// For a notice: the file, or how many and where the first is.
    [[nodiscard]] QString recordingPaths() const;
    void send_all(std::vector<lcomp::RecordRequest> requests);
    void dispatch(const lcomp::RecordRequest& request);
    bool recording_ = false;
    bool recording_pending_ = false;
    QString recording_path_;
    ldoc::Fps recording_rate_;
    ldoc::Project latest_;
    ldoc::Id studio_canvas_ = ldoc::Id::generate();
    ldoc::Id studio_scene_ = ldoc::Id::generate();
    ldoc::Id studio_node_ = ldoc::Id::generate();
    ldoc::Id studio_deck_ = ldoc::Id::generate();
    ldoc::Id manual_project_;
    double manual_progress_ = -1;
    std::map<ldoc::Id, std::pair<std::optional<ldoc::Id>, ldoc::Id>> manual_targets_;
    std::map<ldoc::Id, std::optional<ldoc::Id>> immediate_targets_;
    /// One synthesised canvas per asker. The filters dialog is the slot named "filters";
    /// its ids are fixed at construction so its image URL survives a target change.
    struct Spot {
        QString target;
        /// Settings standing in for the stored ones, or empty. When set, the staged node points
        /// at a *copy* of the source carrying these -- see `stage_spot`.
        ldoc::ParamMap overrides;
        ldoc::Id canvas = ldoc::Id::generate();
        ldoc::Id scene = ldoc::Id::generate();
        ldoc::Id node = ldoc::Id::generate();
        ldoc::Id deck = ldoc::Id::generate();
        /// The overridden copy's id. Fixed per slot so an edit does not make the renderer throw
        /// away the worker it just started and open the file again.
        ldoc::Id edited = ldoc::Id::generate();
        /// Cloned node ids, so a previewed node keeps stable ids across republishes.
        std::map<ldoc::Id, ldoc::Id> ids;
    };
    std::map<QString, Spot> spots_;
    [[nodiscard]] Spot& spot(const QString& slot);
    [[nodiscard]] bool previewing() const;
    void stage_spot(const ldoc::Project& project, Spot& spot);
    std::map<QObject*, int> preview_sizes_;
    std::uint32_t preview_edge_ = 0;
    struct RenderBaseline { std::uint64_t ns = 0, frames = 0, missed = 0; };
    std::map<QString, RenderBaseline> render_baselines_;
    std::map<QString, QVariantMap> audio_levels_;
    std::vector<lcomp::CaptureState> capture_stats_;
};

} // namespace munkicast::ui
