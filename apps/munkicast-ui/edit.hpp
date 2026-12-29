// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QAudioDevice>
#include <QElapsedTimer>
#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include "editpaint.hpp"
#include "assetcache.hpp"

#include <ldoc/edits.hpp>
#include <ldoc/workbench.hpp>

#include <QHash>
#include <QStringList>

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class QTimer;

namespace munkicast::ui {

/// The Edit workspace: the open timeline, and the edits made to it.
///
/// Its undo stack is its own. `Document` owns the show's history; this owns the timeline's, and
/// the two never meet -- which is the guarantee the operator asked for and the reason the
/// document types are separate in the first place. Undo on the Live tab reverses the last change
/// to the show; undo here reverses the last change to this timeline, whatever happened on the
/// other tab in between.
class Edit : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    /// The open timeline as a plain value tree, for the panel to draw. Rebuilt on every change
    /// rather than exposed as a model: a timeline is read whole by the Canvas that paints it,
    /// and a per-row model would be a second representation to keep in step.
    Q_PROPERTY(QVariantMap timeline READ timeline NOTIFY changed)
    /// The open timeline's metadata and track headers without the per-clip array, for QML
    /// panels that only need track headers and timeline bounds.
    Q_PROPERTY(QVariantMap timelineSummary READ timelineSummary NOTIFY changed)
    /// Monotonic counter bumped on every timeline edit so lightweight bindings avoid converting
    /// the full timeline tree to JavaScript.
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    Q_PROPERTY(bool hasTimeline READ hasTimeline NOTIFY changed)
    /// The project's timelines, for the bins list.
    Q_PROPERTY(QVariantList timelines READ timelines NOTIFY listChanged)
    Q_PROPERTY(QString selectedClip READ selectedClip NOTIFY selectionChanged)
    Q_PROPERTY(QVariantMap selectedClipDetails READ selectedClipDetails NOTIFY selectionChanged)
    Q_PROPERTY(QVariantMap clipUnderPlayhead READ clipUnderPlayheadMap NOTIFY changed)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY changed)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY changed)
    Q_PROPERTY(QString undoDescription READ undoDescription NOTIFY changed)
    Q_PROPERTY(QString redoDescription READ redoDescription NOTIFY changed)
    Q_PROPERTY(bool dirty READ dirty NOTIFY changed)
    Q_PROPERTY(bool playing READ playing NOTIFY transportChanged)
    /// 1 while playing forward at normal speed, negative backwards, 0 stopped.
    Q_PROPERTY(double rate READ rate NOTIFY transportChanged)
    /// Per-track audio levels while playing, for the meters. Empty when stopped.
    Q_PROPERTY(QVariantList levels READ levels NOTIFY levelsChanged)
    Q_PROPERTY(double masterGain READ masterGain NOTIFY changed)
    /// The file loaded in the Source viewer, with the in and out marked on it.
    ///
    /// A source clip is not on the timeline, so it is not a document edit and carries no undo:
    /// it is the operator's scratch space for deciding which part of a file to use. Marking a
    /// range here and then inserting is what "three-point editing" means.
    Q_PROPERTY(QVariantMap source READ sourceMap NOTIFY sourceChanged)
    /// The key of the file open in the Source viewer, so dense delegates and menus do not
    /// rebuild `sourceMap()` just to compare keys.
    Q_PROPERTY(QString sourceKey READ sourceKey NOTIFY sourceChanged)

    /// Where the playhead is. Its own signal, because playback moves it sixty times a second
    /// and nothing else about the timeline changes when it does.
    Q_PROPERTY(int playhead READ playhead WRITE setPlayhead NOTIFY playheadChanged)
    /// The timecode at the playhead, counted from the timeline's first timecode.
    Q_PROPERTY(QString position READ position NOTIFY playheadChanged)
    Q_PROPERTY(double fps READ fps NOTIFY changed)

    // ---- how the page is set up ----------------------------------------------------------
    /// "select", "trim", "blade" or "range".
    Q_PROPERTY(QString tool READ tool WRITE setTool NOTIFY modeChanged)
    /// J, K and L trim what is selected rather than play past it.
    Q_PROPERTY(bool dynamicTrim READ dynamicTrim WRITE setDynamicTrim NOTIFY modeChanged)
    /// Whether dynamic trimming a whole clip slides it rather than slips it.
    Q_PROPERTY(bool slideMode READ slideMode WRITE setSlideMode NOTIFY modeChanged)
    Q_PROPERTY(bool snapping READ snapping WRITE setSnapping NOTIFY modeChanged)
    /// Whether picking a picture picks its sound with it.
    Q_PROPERTY(bool linkedSelection READ linkedSelection WRITE setLinkedSelection NOTIFY
                   modeChanged)
    /// Which half of a cut the keyboard trims: "both", "video" or "audio".
    Q_PROPERTY(QString trimSide READ trimSide NOTIFY modeChanged)
    Q_PROPERTY(bool looping READ looping WRITE setLooping NOTIFY modeChanged)
    /// "source" or "timeline": the viewer the keyboard is driving.
    Q_PROPERTY(QString viewer READ viewer WRITE setViewer NOTIFY modeChanged)
    /// How loud the page is to whoever is sitting at it. Not the mix: exporting ignores both.
    Q_PROPERTY(double monitorVolume READ monitorVolume WRITE setMonitorVolume NOTIFY modeChanged)
    Q_PROPERTY(bool monitorMuted READ monitorMuted WRITE setMonitorMuted NOTIFY modeChanged)
    /// The colours the next marker and the next flag are given.
    Q_PROPERTY(int markerColor READ markerColor WRITE setMarkerColor NOTIFY modeChanged)
    Q_PROPERTY(int flagColor READ flagColor WRITE setFlagColor NOTIFY modeChanged)
    /// Every selected clip's id. `selectedClip` is the first of them.
    Q_PROPERTY(QStringList selection READ selection NOTIFY selectionChanged)
    Q_PROPERTY(bool hasEdges READ hasEdges NOTIFY selectionChanged)
    /// Timelines with a tab: opened this session and not closed since.
    Q_PROPERTY(QVariantList tabs READ tabs NOTIFY listChanged)
    /// The timeline last clicked in the Media Pool, empty once something else there is: what a
    /// Delete aimed at the pool is for.
    Q_PROPERTY(QString poolTimeline READ poolTimeline WRITE setPoolTimeline)
    Q_PROPERTY(QString clipboard READ clipboardSummary NOTIFY clipboardChanged)

public:
    /// Created by the QML engine, which is also where it finds `Document`. Asking the engine
    /// for a singleton creates it if it does not exist yet, so the order they are first touched
    /// in does not matter.
    static Edit* create(QQmlEngine* engine, QJSEngine*);



    [[nodiscard]] QVariantMap timeline() const;
    [[nodiscard]] QVariantMap timelineSummary() const;
    [[nodiscard]] int revision() const { return revision_; }
    /// One clip's properties as QML sees them, for context menus without serializing the whole
    /// timeline.
    Q_INVOKABLE [[nodiscard]] QVariantMap clipDetails(const QString& id) const;
    [[nodiscard]] bool hasTimeline() const { return !open_.is_nil(); }
    [[nodiscard]] QVariantList timelines() const;
    [[nodiscard]] QString selectedClip() const;
    [[nodiscard]] QVariantMap selectedClipDetails() const;
    [[nodiscard]] bool canUndo() const;
    [[nodiscard]] bool canRedo() const;
    [[nodiscard]] QString undoDescription() const;
    [[nodiscard]] QString redoDescription() const;
    [[nodiscard]] bool dirty() const;
    [[nodiscard]] bool playing() const { return rate_ != 0.0; }
    [[nodiscard]] double rate() const { return rate_; }
    [[nodiscard]] QVariantList levels() const;
    [[nodiscard]] double masterGain() const;
    [[nodiscard]] QVariantMap sourceMap() const;
    [[nodiscard]] QString sourceKey() const { return source_key_; }
    [[nodiscard]] QVariantMap dragPayload() const;

    /// Make a timeline, add it to the project and open it. Returns its id. The format is
    /// the New Timeline dialog's; the defaults are what a call without one gets.
    Q_INVOKABLE QString createTimeline(const QString& name, int fpsNum = 30, int fpsDen = 1,
                                       int width = 1920, int height = 1080, int videoTracks = 1,
                                       int audioTracks = 1);
    /// Open a timeline by its file in the project's Timelines/ folder.
    Q_INVOKABLE void openTimeline(const QString& path);
    Q_INVOKABLE void closeTimeline();
    Q_INVOKABLE void save();
    /// Write every open timeline with unsaved edits. Run when the project saves or closes.
    void saveAll();

    /// Undo and redo *this timeline*. Never the project: see the class comment.
    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    Q_INVOKABLE void endGesture();

    Q_INVOKABLE void setPlayhead(int frame);
    [[nodiscard]] int playhead() const;
    [[nodiscard]] QString position() const { return timecode(playhead()); }
    [[nodiscard]] double fps() const;
    /// Go to a timecode as typed: "01:00:10:05", "10:05", or "+12" and "-12" from here.
    Q_INVOKABLE bool goToTimecode(const QString& text);
    /// A length, which counts from zero whatever the timeline's first timecode is.
    Q_INVOKABLE QString durationCode(int frames) const;

    [[nodiscard]] QString tool() const { return tool_; }
    void setTool(const QString& tool);
    [[nodiscard]] bool dynamicTrim() const { return dynamic_trim_; }
    void setDynamicTrim(bool on);
    [[nodiscard]] bool slideMode() const { return slide_mode_; }
    void setSlideMode(bool on);
    [[nodiscard]] bool snapping() const { return snapping_; }
    void setSnapping(bool on);
    [[nodiscard]] bool linkedSelection() const { return linked_selection_; }
    void setLinkedSelection(bool on);
    [[nodiscard]] QString trimSide() const { return trim_side_; }
    [[nodiscard]] bool looping() const { return looping_; }
    void setLooping(bool on);
    [[nodiscard]] QString viewer() const { return viewer_; }
    void setViewer(const QString& viewer);
    [[nodiscard]] double monitorVolume() const { return monitor_volume_; }
    void setMonitorVolume(double volume);
    [[nodiscard]] bool monitorMuted() const { return monitor_muted_; }
    void setMonitorMuted(bool on);
    [[nodiscard]] int markerColor() const { return marker_color_; }
    void setMarkerColor(int color);
    [[nodiscard]] int flagColor() const { return flag_color_; }
    void setFlagColor(int color);
    /// Whether a drag should push what is there along rather than record over it: Ctrl and
    /// Shift, held. Asked for, because a drop does not say what was held during it.
    Q_INVOKABLE [[nodiscard]] bool insertHeld() const;
    [[nodiscard]] QStringList selection() const;
    [[nodiscard]] bool hasEdges() const { return !edges_.empty(); }
    [[nodiscard]] QVariantList tabs() const;
    [[nodiscard]] QString clipboardSummary() const;
    Q_INVOKABLE void closeTab(const QString& path);
    Q_INVOKABLE void renameTimeline(const QString& name);
    Q_INVOKABLE void duplicateTimeline(const QString& path);
    /// What to say before deleting one: its `name`, the `file` the pool lists it by, and the
    /// timelines it is `usedIn` as a compound clip.
    Q_INVOKABLE [[nodiscard]] QVariantMap timelineFacts(const QString& path) const;
    /// Close it and move its file to the Trash, unsaved edits and all.
    Q_INVOKABLE bool deleteTimeline(const QString& path);
    [[nodiscard]] QString poolTimeline() const { return pool_timeline_; }
    void setPoolTimeline(const QString& path) { pool_timeline_ = path; }

    /// Do what a key, a menu row or a toolbar button on the Edit page asks for. One way in, so
    /// that none of the three can come to mean something different. See `edit_actions.cpp`.
    /// False when there is no such action.
    Q_INVOKABLE bool perform(const QString& action);
    /// Whether it would do anything just now, for greying a menu row.
    Q_INVOKABLE [[nodiscard]] bool canPerform(const QString& action) const;

    // ---- edits, for the timeline view and the panels -------------------------------------
    //
    // Everything the pointer does is worked out on a copy of the timeline from where the drag
    // began, shown, and thrown away on the next movement. Letting go turns the last copy into
    // one command. So a drag is one step of undo whatever it passed over on the way, and
    // Escape leaves nothing behind.

    using Change = std::function<ldoc::Edited(ldoc::Timeline&)>;
    /// The timeline to draw: the edit in progress, or the document.
    [[nodiscard]] const ldoc::Timeline* shown() const;
    [[nodiscard]] const ldoc::Timeline* current() const;
    /// Show an edit without making it. Returns false, and shows the document, if it cannot be
    /// made.
    bool preview(const std::string& label, const Change& change);
    /// Make the edit being shown.
    bool commitPreview();
    Q_INVOKABLE void cancelPreview();
    bool previewing() const { return preview_ != nullptr; }
    /// Make an edit now. Says why when it cannot be made.
    bool apply(const std::string& label, const Change& change, const QString& gesture = {});

    [[nodiscard]] ldoc::MediaLength mediaLength() const;
    /// How long a file is, or zero for a still or one that cannot be read.
    [[nodiscard]] double seconds(const QString& path) const;
    [[nodiscard]] const Probe& probed(const QString& path) const;
    /// The clip ends meeting at a cut, on one side of it or both, and on linked clips too.
    [[nodiscard]] std::vector<ldoc::ClipEdge> edgesAt(const ldoc::Track& track, ldoc::Frame cut,
                                                      bool outgoing, bool incoming_side) const;
    /// Change some clips where they stand.
    void editClips(const std::string& label, const std::vector<ldoc::Id>& clips,
                   const std::function<void(ldoc::Clip&)>& change, const QString& gesture = {});
    [[nodiscard]] const std::vector<ldoc::Id>& selected() const { return selection_; }
    [[nodiscard]] const std::vector<ldoc::ClipEdge>& edges() const { return edges_; }
    [[nodiscard]] std::optional<std::pair<ldoc::Id, ldoc::Frame>> selectedGap() const {
        return gap_;
    }
    [[nodiscard]] ldoc::Id selectedTransition() const { return transition_; }
    [[nodiscard]] bool isSelected(const ldoc::Id& clip) const;
    void setSelection(std::vector<ldoc::Id> clips);
    void setEdges(std::vector<ldoc::ClipEdge> edges);
    void setGap(const ldoc::Id& track, ldoc::Frame at);
    void selectTransition(const ldoc::Id& clip);
    /// The clips and whatever is linked to them, when linked selection is on.
    [[nodiscard]] std::vector<ldoc::Id> withLinked(const std::vector<ldoc::Id>& clips) const;
    /// Move the edges by the rule of the tool that is up: in trim mode what follows moves, and
    /// a cut picked on both sides rolls.
    [[nodiscard]] ldoc::Edited moveEdges(ldoc::Timeline& timeline,
                                         const std::vector<ldoc::ClipEdge>& edges,
                                         ldoc::Frame by, bool rippling) const;
    /// The clips a drag out of the pool or the Source viewer would put down, over a track.
    [[nodiscard]] std::vector<ldoc::Placement> dragPlacements(ldoc::Timeline& timeline,
                                                              const ldoc::Id& track,
                                                              ldoc::Frame at) const;
    void finishDrag();
    /// One more track of a kind, on top for pictures and at the bottom for sound.
    ldoc::Id appendTrack(ldoc::Timeline& timeline, ldoc::TrackKind kind) const;
    /// Mark a range by its two ends, as one step of undo however long it is dragged.
    void setRange(int from, int to);

    // ---- edits the panels make -----------------------------------------------------------

    /// "insert", "overwrite", "replace", "fit-to-fill", "place-on-top", "append" or
    /// "ripple-overwrite", from the Source viewer.
    Q_INVOKABLE bool editSource(const QString& how);
    /// Take a video or audio track as the one source edits land on. Again to let it go.
    Q_INVOKABLE void setDestination(const QString& trackId);
    Q_INVOKABLE void setTrackColor(const QString& trackId, int color);
    Q_INVOKABLE void setTrackHeight(const QString& trackId, int height);
    /// Set every track of a kind to one height, as the view options slider does.
    Q_INVOKABLE void setTrackHeights(const QString& kind, int height);
    Q_INVOKABLE void moveTrack(const QString& trackId, int by);
    Q_INVOKABLE void insertTrack(const QString& kind, const QString& besideTrackId, bool above);
    Q_INVOKABLE void removeEmptyTracks();
    /// A transition on the selected cut, or the one nearest the playhead. `only` is "video",
    /// "audio" or empty for both.
    Q_INVOKABLE void addTransition(const QString& kind, const QString& only = {});
    Q_INVOKABLE void setTransitionKind(const QString& kind);
    Q_INVOKABLE void setTransitionLength(int frames);
    Q_INVOKABLE void setTransitionAlign(const QString& align);
    Q_INVOKABLE void changeSpeed(double percent, bool ripple, bool reverse);
    Q_INVOKABLE void setSpeedPoint(int frame, double percent);
    /// Split the clip's speed at the playhead: what comes after can then have its own.
    Q_INVOKABLE void addSpeedPoint();
    Q_INVOKABLE void removeSpeedPoint(int frame);
    /// Back to 100% all the way through.
    Q_INVOKABLE void resetSpeed();
    Q_INVOKABLE void setClipColor(int color);
    Q_INVOKABLE void addFlag(int color);
    Q_INVOKABLE void clearFlags();
    Q_INVOKABLE void renameClip(const QString& name);

    /// "transform", "crop", "composite", "volume", "pan", "fades" and "effects", from the
    /// clips that were copied to the ones selected.
    Q_INVOKABLE void pasteAttributes(const QStringList& what);

    /// Every marker, on the timeline and on its clips, in time order: for the edit index.
    Q_INVOKABLE [[nodiscard]] QVariantList markers() const;
    Q_INVOKABLE [[nodiscard]] QVariantMap marker(const QString& id) const;
    Q_INVOKABLE void setMarker(const QString& id, const QString& name, const QString& note,
                               int color, int duration);
    Q_INVOKABLE void moveMarker(const QString& id, int frame);
    Q_INVOKABLE void removeMarker(const QString& id);
    /// Every clip in time order, for the edit index.
    Q_INVOKABLE [[nodiscard]] QVariantList editIndex() const;

    // ---- the inspector -------------------------------------------------------------------

    /// What the inspector is showing: the selected clip, or the one under the playhead.
    Q_INVOKABLE [[nodiscard]] QVariantMap inspected() const;
    /// The same, for a binding to read: it is worked out again whenever anything in it could
    /// have changed, and only if something is looking.
    Q_PROPERTY(QVariantMap inspector READ inspected NOTIFY inspectorChanged)
    Q_INVOKABLE void setParam(const QString& name, double value);
    /// Several of one clip's values at once, as one step. What a drag in the viewer changes.
    Q_INVOKABLE void setParams(const QVariantMap& values);
    Q_INVOKABLE void resetParams(const QStringList& names);
    /// Put a key on all of these at the playhead, or take them all off.
    Q_INVOKABLE void toggleKeys(const QStringList& names);
    /// Do without a group of settings for now, without losing them: "composite", "transform",
    /// "crop" or "audio".
    Q_INVOKABLE void setBypass(const QString& group, bool on);
    Q_INVOKABLE void stepKey(const QString& name, bool forward);
    Q_INVOKABLE void setKeyEase(const QString& name, const QString& ease);
    Q_INVOKABLE void setBlend(const QString& mode);
    /// What `setBlend` takes, in the order a menu shows them.
    Q_INVOKABLE [[nodiscard]] QStringList blendModes() const;
    Q_INVOKABLE void setFlip(bool x, bool y);
    /// One setting of a title, a generator or a solid.
    Q_INVOKABLE void setSetting(const QString& key, const QVariant& value);
    /// Put something from the effects library at a place on a track, or, with no track, where
    /// its kind goes: a title above the playhead, an effect on the selection.
    Q_INVOKABLE bool addFromLibrary(const QString& kind, const QString& type,
                                    const QString& trackId = {}, int frame = -1);
    /// The effects library: headings and rows.
    Q_INVOKABLE [[nodiscard]] QVariantList library() const;
    /// [{id, name}]: what this page can play its sound on.
    Q_INVOKABLE [[nodiscard]] QVariantList speakers() const;
    /// The one with this id, or the system's own choice when it is not there.
    Q_INVOKABLE [[nodiscard]] QAudioDevice speaker(const QString& id) const;

    /// Whether a clip's file is not there to be read.
    Q_INVOKABLE [[nodiscard]] bool offline(const QString& path) const;
    /// Point the selected clip, and every other made from the same file, at another one.
    Q_INVOKABLE void relink(const QString& path);

    /// Make the selected clips one, in a timeline of their own.
    Q_INVOKABLE void compoundSelection(const QString& name = {});
    /// Put a compound clip's contents back where it was.
    Q_INVOKABLE void decompose();
    Q_INVOKABLE void openInTimeline();
    /// A timeline by its file, wherever it is open or not, for drawing one inside another.
    [[nodiscard]] std::shared_ptr<const ldoc::Timeline> nested(const std::string& path) const;
    Q_INVOKABLE QString timecode(int frame) const;
    Q_INVOKABLE void addTrack(const QString& kind);
    /// Where the artwork for a clip lives, for the timeline to draw into it. Empty until the
    /// cache has built it, which is why the panel asks again on `ClipArt::ready`.
    Q_INVOKABLE [[nodiscard]] QString clipArt(const QString& source, bool audio) const;
    /// How many of *this timeline's* frames the whole media file spans, or 0 until it has been
    /// looked at. What the panel needs to place artwork under a clip that has been trimmed.
    Q_INVOKABLE [[nodiscard]] int sourceFrames(const QString& source) const;
    Q_INVOKABLE void selectClip(const QString& trackId, const QString& clipId);
    Q_INVOKABLE void removeSelectedClip();
    /// Put a media file on a track at a frame. The asset is registered with the project if it
    /// is not already known, so the clip has something that survives a reload.
    Q_INVOKABLE void appendMedia(const QString& path, const QString& trackId);
    /// Append to the first track that will take it: video for a file with a picture, audio for
    /// one without. What a double-click in the bins means, where there is no track to name.
    Q_INVOKABLE void appendToFirstTrack(const QString& path);

    // ---- track headers ------------------------------------------------------------------

    /// Toggle one of a track's flags: "enabled", "locked", "muted", "solo".
    Q_INVOKABLE void toggleTrack(const QString& trackId, const QString& flag);
    Q_INVOKABLE void setTrackGain(const QString& trackId, double db);
    /// Pan a track between the speakers: -1 hard left, 0 centre, +1 hard right.
    Q_INVOKABLE void setTrackPan(const QString& trackId, double pan);
    /// "off", "read", "touch", "latch" or "write".
    Q_INVOKABLE void setTrackAutomation(const QString& trackId, const QString& mode);
    Q_INVOKABLE void renameTrack(const QString& trackId, const QString& name);
    Q_INVOKABLE void removeTrack(const QString& trackId);
    Q_INVOKABLE void setMasterGain(double db);

    // ---- edit operations ----------------------------------------------------------------

    /// Remove the selected clip and close the gap it leaves, which is what "ripple" means.
    Q_INVOKABLE void rippleDeleteSelectedClip();
    /// Cut every unlocked track at the playhead, which is what a razor does when nothing is
    /// selected in particular.
    Q_INVOKABLE void razorAtPlayhead();
    /// Put an effect from the catalogue on the selected clip.
    Q_INVOKABLE void addClipEffect(const QString& type);
    /// Take one off again, by its id.
    Q_INVOKABLE void removeClipEffect(const QString& id);
    /// Turn one off without removing it, which is how an editor compares with and without.
    Q_INVOKABLE void toggleClipEffect(const QString& id);
    /// Earlier or later in the order the clip's effects are done.
    Q_INVOKABLE void moveClipEffect(const QString& id, int by);
    /// Change one parameter of one effect on the selected clip.
    Q_INVOKABLE void setClipEffectParam(const QString& id, const QString& key,
                                        const QVariant& value);
    /// The renderer's filter catalogue: what could be put on a clip.
    Q_INVOKABLE [[nodiscard]] QVariantList effectCatalogue() const;
    // ---- the Source viewer ----------------------------------------------------------------
    //
    // Three-point editing: open a file here, mark the part of it you want, then insert or
    // overwrite that part into the sequence at the playhead.

    /// Load a file into the Source viewer. Its range starts as the whole file.
    /// By the pool's name for a clip, or any file's path.
    Q_INVOKABLE void openSource(const QString& key);
    Q_INVOKABLE void closeSource();
    /// Go to this many seconds into what is open.
    Q_INVOKABLE void seekSource(double seconds);
    /// Read again what the pool has to say about what is open.
    void refreshSource();
    /// Give the viewer the timeline again: what it is to be watched from has changed.
    void refeed() { feedEngine(); }
    /// A marker on what is open, where its playhead is; and what is marked of it, as a clip of
    /// its own.
    void markSource();
    void subclipSource();
    /// Mark the Source viewer's in or out at a frame of the *file*.
    Q_INVOKABLE void setSourceIn(int frame);
    Q_INVOKABLE void setSourceOut(int frame);
    Q_INVOKABLE void clearSourceRange();
    void clearSourceOut();
    /// Where the Source viewer is, which I, O, F and a replace edit all need to know.
    Q_PROPERTY(int sourcePosition READ sourcePosition WRITE setSourcePosition NOTIFY
                   sourcePositionChanged)
    [[nodiscard]] int sourcePosition() const { return static_cast<int>(source_position_); }
    void setSourcePosition(int frame);
    /// What is being dragged out of the Source viewer, or empty.
    ///
    /// The marked range is snapshotted when the drag starts, not read when it is dropped: an
    /// operator who nudges the in point while dragging means to place what they picked up.
    Q_PROPERTY(QVariantMap dragPayload READ dragPayload NOTIFY dragPayloadChanged)

    /// Begin dragging the Source viewer's marked range. `video` and `audio` pick which
    /// halves go, as the three drag buttons every NLE's source monitor has.
    Q_INVOKABLE void beginSourceDrag(bool video, bool audio);
    /// Begin dragging a whole file, both halves it has: a clip carried straight out of the
    /// Media Pool, with no Source viewer marks to take a range from.
    /// `rest` is whatever else is being carried with it, to be laid down after it.
    Q_INVOKABLE void beginFileDrag(const QString& key, const QStringList& rest = {});
    [[nodiscard]] ldoc::Frame dragLength() const;
    /// Clips of the pool's, one after another: "insert" at the playhead or "append" at the end.
    Q_INVOKABLE bool placeClips(const QStringList& keys, const QString& how);
    /// A new timeline with these on it, the shape and speed of the first.
    Q_INVOKABLE QString timelineFromClips(const QStringList& keys, const QString& name);
    /// Every stretch of every file that is on a timeline of this project's, in seconds.
    [[nodiscard]] QHash<QString, QVector<QPair<double, double>>> mediaUse() const;
    [[nodiscard]] QStringList missingMedia() const;
    /// Point every clip on every timeline at where its file is now.
    void relinkAll(const QHash<QString, QString>& moved);
    /// Whether an action is one the Source viewer answers to, timeline or no timeline.
    [[nodiscard]] static bool drivesSource(const QString& verb);
    Q_INVOKABLE void cancelSourceDrag();
    /// Drop what is being dragged onto a track at a frame. `overwrite` records over what is
    /// there; otherwise the clips after it are pushed back.
    Q_INVOKABLE bool dropOnTimeline(const QString& trackId, int frame, bool overwrite);


    Q_INVOKABLE void setInPoint();
    Q_INVOKABLE void setOutPoint();
    Q_INVOKABLE void clearRange();
    Q_INVOKABLE void addMarkerAtPlayhead();

    // ---- transport ----------------------------------------------------------------------

    /// Playback runs the playhead on a timer; the monitor follows it.
    Q_INVOKABLE void play();
    Q_INVOKABLE void pause();
    Q_INVOKABLE void togglePlay();
    /// Move by whole frames, for the arrow keys and the step buttons.
    Q_INVOKABLE void step(int frames);
    /// J-K-L: negative is backwards, 0 stops, and repeated presses multiply the rate.
    Q_INVOKABLE void shuttle(int direction);
    /// The rate one more J (-1) or L (+1) press gives from `current`. Shared by every player,
    /// so the timeline's transport and the file viewers' shuttle step through the same gears.
    Q_INVOKABLE [[nodiscard]] double shuttleRate(double current, int direction) const;
    /// The closed hand while something is being dragged out of the pool or the Source picture.
    Q_INVOKABLE void setDragCursor(bool on);
    Q_INVOKABLE void goToStart();
    Q_INVOKABLE void goToEnd();
    /// The next or previous edit point on any track, which is how an editor walks a sequence.
    Q_INVOKABLE void stepEdit(bool forward);
    /// The clip the playhead is over, with the second of its media that is showing, for the
    /// monitor. Empty when nothing is under it.
    Q_INVOKABLE [[nodiscard]] QVariantMap clipUnderPlayheadMap() const;

    /// Called by Document when a project opens or closes.
    /// What makes the picture and the sound under the playhead. Made when first asked for: a
    /// show that never opens this page never starts it.
    [[nodiscard]] class EditEngine* engine();
    /// How loud the mix is: `left` and `right` in dB, and the peak each has held.
    Q_PROPERTY(QVariantMap masterLevel READ masterLevel NOTIFY levelsChanged)
    [[nodiscard]] QVariantMap masterLevel() const;

    // ---- export ----
    /// What the timeline can be exported as: `id`, `title` and `suffix`.
    Q_INVOKABLE [[nodiscard]] QVariantList deliveryFormats() const;
    /// Put the open timeline in the export queue, as it is now. `options` has `name`,
    /// `format`, `height` (0 is the timeline's own) and `range`, true for in to out.
    /// The queued job's id, or empty.
    Q_INVOKABLE QString deliver(const QVariantMap& options);

    void setProject(const std::filesystem::path& dir);
    /// Where the Workbench lives, so Document can ask what still has unsaved work.
    [[nodiscard]] ldoc::Workbench& workbench() { return bench_; }

    /// Playing: another screenful is being put together. Moves the playhead for it.
    void screenful();

signals:
    /// One of the page's commands was asked for, by key, menu or button.
    void performed(const QString& action);
    void changed();
    void playheadChanged();
    void modeChanged();
    void previewChanged();
    void clipboardChanged();
    /// For the view: "zoom-in", "zoom-out", "zoom-fit", "reveal".
    void viewRequested(const QString& what);
    /// For the Source viewer, when it is the one being driven: "reverse", "stop", "forward",
    /// "toggle", "mark-in", "mark-out", "step:-1" and so on.
    void sourceRequested(const QString& what);
    /// For the page: "marker", "speed", "rename", "delivery".
    void dialogRequested(const QString& what, const QString& id);
    /// Bring the inspector up, for a clip that was double-clicked.
    void inspectorRequested();
    void inspectorChanged();
    void transportChanged();
    void levelsChanged();
    void listChanged();
    void selectionChanged();
    void sourceChanged();
    void sourcePositionChanged();
    void dragPayloadChanged();
    void notice(const QString& text);
    /// A timeline was created, removed or renamed: the project's manifest has to follow.
    void manifestChanged();

private:
    void tick(bool on_screen);
    /// Tell the inspector when what it is about has changed with the playhead.
    void inspectUnderPlayhead();
    /// Where the playhead was when it began to play. With nothing picked the inspector stays on
    /// the clip there until it stops, so what is shown and what it sets are the same clip.
    ldoc::Frame inspecting_at_ = 0;
    /// Private so that `create` is the only way in.
    ///
    /// A QML singleton with a public default constructor gets default-constructed, and the
    /// `create` overload -- which is where it is wired to `Document` -- is never called. That
    /// fails quietly: the workspace comes up with no project and refuses every edit, saying
    /// only "open a project first" about one that is already open.
    explicit Edit(QObject* parent = nullptr);

    [[nodiscard]] ldoc::TimelineHistory* history();
    [[nodiscard]] const ldoc::TimelineHistory* history() const;
    /// Apply, report a refusal, and tell QML. Every edit goes through here so that none of them
    /// can forget to do one of the three.
    void run(const ldoc::TimelineCommand& command, const QString& gesture = {});

    /// Advance the playhead by one tick of playback. Bound to a timer rather than driven by
    /// the monitor, so the timeline keeps time even where the monitor has nothing to show.
    /// Give the engine the timeline as it is shown, and the timelines inside it.
    void feedEngine();
    /// The timelines inside a timeline's compound clips, however deep, by path.
    [[nodiscard]] NestedTimelines inside(const ldoc::Timeline& timeline) const;
    void readMeters();
    struct Meter {
        double left = -100.0;
        double right = -100.0;
        double peak = -100.0;
        qint64 peak_ms = 0;
    };
    /// One for each of the timeline's tracks, and the master's after them.
    std::vector<Meter> meters_;
    qint64 metered_ms_ = 0;
    class EditEngine* engine_ = nullptr;
    /// Set the rate and start or stop the timer behind it.
    void setRate(double rate);

    /// What a drag out of the Source viewer is carrying, snapshotted at its start.
    QString drag_path_;
    ldoc::Frame drag_in_ = 0;
    ldoc::Frame drag_out_ = 0;
    bool drag_video_ = false;
    bool drag_audio_ = false;
    /// The pool's name for it, and for whatever else was carried along with it.
    QString drag_key_;
    QStringList drag_rest_;

    /// The Source viewer's file and its marked range, in that file's own frames.
    QString source_path_;
    /// The pool's name for what is open: the path again, unless it is part of a file.
    QString source_key_;
    ldoc::Frame source_in_ = 0;
    ldoc::Frame source_out_ = 0;
    ldoc::Frame source_position_ = 0;

    class Document* document_ = nullptr;
    /// The selected clip, or nothing. Every effect command needs it.
    [[nodiscard]] const ldoc::Clip* selectedClip_() const;
    /// Let go of anything selected that an edit has taken away.
    void prune();
    void syncPrimary();
    /// Settle a playhead, a selection and a repaint after the document has moved on.
    void speedPoints(const std::string& label,
                     const std::function<ldoc::Edited(ldoc::Timeline&, const ldoc::Id&)>& change,
                     const QString& gesture = {});
    /// A project that has been moved or renamed takes its media with it: files that are not
    /// where the timeline left them are looked for in the same place inside the project.
    void bringHome(ldoc::Timeline& timeline) const;
    void settle();
    /// The timeline is not what it was: say so.
    void touched();
    /// Where a source edit goes and how much of the source it uses, by the three-point rules.
    struct Incoming {
        QString path;
        QString key;
        ldoc::Frame in = 0;
        ldoc::Frame length = 0;
        ldoc::Frame at = 0;
        bool video = false;
        bool audio = false;
        /// The timeline's own range decided the length.
        bool ranged = false;
        ldoc::Frame range_out = 0;
    };
    [[nodiscard]] std::optional<Incoming> incoming();
    /// A clip of the pool's, as much of it as is marked. Nothing if there is nothing to take.
    [[nodiscard]] std::optional<Incoming> fromPool(const QString& key) const;
    [[nodiscard]] class Media* media() const;
    void keepMarks();
    [[nodiscard]] std::vector<ldoc::Placement> place(const Incoming& what,
                                                     const ldoc::Id& video,
                                                     const ldoc::Id& audio) const;
    [[nodiscard]] ldoc::Id destination(const ldoc::Timeline& t, ldoc::TrackKind kind) const;
    [[nodiscard]] std::vector<ldoc::Id> targets(ldoc::TrackKind kind) const;
    [[nodiscard]] const ldoc::Clip* findClip(const ldoc::Id& id) const;
    [[nodiscard]] ldoc::Clip clipOf(const QString& path, ldoc::Frame at, ldoc::Frame in,
                                    ldoc::Frame length) const;
    ldoc::Id freeAudioTrack(ldoc::Timeline& t, ldoc::Frame from, ldoc::Frame to) const;
    /// The track that is `lane` of its kind, made if there are not so many.
    ldoc::Id laneTrack(ldoc::Timeline& t, ldoc::TrackKind kind, int lane) const;
    [[nodiscard]] std::vector<ldoc::Placement> pasted(ldoc::Timeline& t, ldoc::Frame at) const;
    void changeTracks(const std::string& label,
                      const std::function<bool(ldoc::Track&, int)>& change,
                      const QString& gesture = {});
    void changeEffects(const QString& id,
                       const std::function<bool(std::vector<ldoc::Effect>&, std::size_t)>& change,
                       const QString& gesture = {});
    void changeMarker(const QString& id, const std::string& label,
                      const std::function<bool(ldoc::Marker&, const ldoc::Clip*)>& change,
                      const QString& gesture = {});
    [[nodiscard]] std::shared_ptr<const ldoc::Timeline> readTimeline(
        const std::string& path) const;
    void jump(bool forward, const std::vector<ldoc::Frame>& stops);
    void drive(const QString& source, void (Edit::*timeline)());
    void stepOrAsk(int frames);
    void reverse() { shuttle(-1); }
    void forward() { shuttle(1); }
    void selectNearestClip();
    void selectFrom(bool forward, bool all);
    void swapSelected(int towards);
    void moveLanes(int up);
    void trimTo(ldoc::Edge edge);
    void fadeToPlayhead(bool head);
    void stepVolume(double db);
    [[nodiscard]] std::optional<std::pair<ldoc::Frame, ldoc::Frame>> selectedSpan() const;
    [[nodiscard]] QString markerNear() const;
    [[nodiscard]] std::vector<ldoc::Frame> markerStops() const;
    [[nodiscard]] std::vector<ldoc::Frame> keyStops() const;
    [[nodiscard]] std::vector<ldoc::Frame> gapStops() const;
    void matchFrame();
    void nudge(ldoc::Frame by);
    void selectNearestEdit();
    void cycleEdges();
    void setTrackNumber(const QString& verb, ldoc::TrackKind kind, int number);
    void copySelection();
    void paste(bool inserting);
    void playRange(ldoc::Frame from, ldoc::Frame to);
    /// The clip the inspector's picture or sound tab is about.
    [[nodiscard]] const ldoc::Clip* inspectedClip(ldoc::TrackKind kind) const;
    [[nodiscard]] std::vector<ldoc::Id> inspectedClips(const QString& param) const;
    [[nodiscard]] bool isAudioClip(const ldoc::Id& id) const;

    double monitor_volume_ = 1.0;
    bool monitor_muted_ = false;
    int marker_color_ = 0x2A7FDB;
    int flag_color_ = 0x2A7FDB;
    QString tool_ = QStringLiteral("select");
    bool dynamic_trim_ = false;
    bool slide_mode_ = false;
    bool snapping_ = true;
    bool linked_selection_ = true;
    bool looping_ = false;
    QString trim_side_ = QStringLiteral("both");
    QString viewer_ = QStringLiteral("timeline");
    std::vector<ldoc::Id> selection_;
    std::vector<ldoc::ClipEdge> edges_;
    std::optional<std::pair<ldoc::Id, ldoc::Frame>> gap_;
    ldoc::Id transition_;
    std::shared_ptr<ldoc::Timeline> preview_;
    std::string preview_label_;
    std::shared_ptr<const ldoc::Timeline> engine_timeline_;
    std::vector<ldoc::Id> tabs_;
    QString pool_timeline_;
    /// A stretch being played once: play around, play in to out.
    std::optional<std::pair<ldoc::Frame, ldoc::Frame>> play_range_;
    /// Where a dynamic trim began.
    std::optional<ldoc::Frame> trimming_from_;
    struct Copied {
        ldoc::TrackKind kind = ldoc::TrackKind::Video;
        int lane = 0;
        ldoc::Clip clip;
    };
    std::vector<Copied> copied_;
    mutable QHash<QString, double> seconds_;
    mutable QHash<QString, Probe> probes_;
    mutable QVariantMap timeline_cache_;
    mutable bool timeline_stale_ = true;
    mutable QVariantMap summary_cache_;
    mutable bool summary_stale_ = true;
    int revision_ = 0;
    mutable QVariantMap inspected_cache_;
    mutable bool inspected_stale_ = true;
    ldoc::Id last_inspected_video_;
    ldoc::Id last_inspected_audio_;
    bool last_inspected_under_ = false;
    /// Which files were missing when last looked for, and when that was.
    mutable QHash<QString, std::pair<qint64, bool>> missing_;
    mutable std::map<std::string, std::pair<std::uint64_t, std::shared_ptr<const ldoc::Timeline>>>
        nested_;

    class ClipArt* art_ = nullptr;
    class Preferences* preferences_ = nullptr;
    ldoc::Workbench bench_;
    QTimer* transport_ = nullptr;
    double rate_ = 0.0;
    bool drag_cursor_ = false;
    /// When the current playback run started, so the playhead follows the clock rather than
    /// counting timer ticks -- which drift, and drift differently under load.
    QElapsedTimer started_;
    QElapsedTimer screenful_;
    ldoc::Frame started_frame_ = 0;
    ldoc::Id open_;
    ldoc::Id selected_clip_;
    ldoc::Id selected_track_;
    std::filesystem::path dir_;
    /// Where each open timeline is saved: `<project>/Timelines/<name>.mtime`.
    std::map<ldoc::Id, std::filesystem::path> files_;
    [[nodiscard]] std::filesystem::path timelinesDir() const;
    /// A free file name in Timelines/ for a timeline called `name`.
    [[nodiscard]] std::filesystem::path fileFor(const std::string& name) const;
    /// Write one open timeline to its file. Reports and returns false on failure.
    bool write(const ldoc::Timeline& timeline);
};

} // namespace munkicast::ui
