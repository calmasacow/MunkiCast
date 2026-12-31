// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "documentmodels.hpp"
#include "connectors.hpp"

#include "lsession/local_session.hpp"

#include <QJsonObject>
#include <QAbstractItemModel>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QObject>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <thread>

class QJSEngine;
class QQmlEngine;

namespace munkicast::ui {

/// The QML-facing face of the document, and the only route the UI has to it.
///
/// Everything here turns a gesture into an `ldoc::Command` and hands it to the session. Nothing
/// in this class, and nothing in QML, holds a mutable `Project` -- ADR-0024's first rule, and the
/// reason the document can move to another process later without the UI noticing.
///
/// Models are rebuilt from the session's change notification rather than from the return value of
/// the call that caused it. That is ADR-0024's second rule, and it is what makes a remote session
/// a drop-in: the notification is the only thing that is guaranteed to arrive after the document
/// has actually changed.
class Document : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(QAbstractItemModel* scenes READ scenesModel CONSTANT)
    Q_PROPERTY(QAbstractItemModel* nodes READ nodesModel CONSTANT)
    Q_PROPERTY(QAbstractItemModel* sources READ sourcesModel CONSTANT)
    Q_PROPERTY(QAbstractItemModel* buses READ busesModel CONSTANT)
    /// The scene list filtered to the starred ones. A second model rather than a filter proxy
    /// in QML: the favourites panel must not be able to change the scene list's own selection
    /// or ordering by being looked at.
    Q_PROPERTY(QAbstractItemModel* favouriteScenes READ favouriteScenesModel CONSTANT)
    Q_PROPERTY(QAbstractItemModel* decks READ decksModel CONSTANT)
    Q_PROPERTY(QAbstractItemModel* outputs READ outputsModel CONSTANT)
    Q_PROPERTY(QAbstractItemModel* canvases READ canvasesModel CONSTANT)
    /// The source strips: one per source node with audio in the scene on screen. Separate from
    /// `buses` because they are different things, not two views of one -- a strip is a place
    /// audio comes from and a bus is where it goes.
    Q_PROPERTY(QAbstractItemModel* mixerStrips READ mixerStripsModel CONSTANT)
    Q_PROPERTY(QAbstractItemModel* encodes READ encodesModel CONSTANT)
    Q_PROPERTY(QAbstractItemModel* audioEncodes READ audioEncodesModel CONSTANT)

    Q_PROPERTY(QVariantList collections READ collections NOTIFY collectionsChanged)
    Q_PROPERTY(QString collectionReport READ collectionReport NOTIFY collectionsChanged)
    /// The open *scene collection* -- one show's scenes, sources and outputs.
    ///
    /// Not the project. A project contains collections along with the recordings, timelines,
    /// graphics and settings that go with them; these two name the collection inside it, and
    /// are kept under these names because every binding in the shell already reads them.
    Q_PROPERTY(QString projectName READ projectName NOTIFY changed)
    Q_PROPERTY(QString projectPath READ projectPath NOTIFY changed)

    /// The open project: the outer construct that holds the collections and everything else.
    Q_PROPERTY(QString openProjectName READ openProjectName NOTIFY projectChanged)
    Q_PROPERTY(QString openProjectPath READ openProjectPath NOTIFY projectChanged)
    Q_PROPERTY(bool hasProject READ hasProject NOTIFY projectChanged)
    /// The projects this machine has opened before, most recent first.
    Q_PROPERTY(QVariantList recentProjects READ recentProjects NOTIFY projectChanged)
    Q_PROPERTY(bool dirty READ dirty NOTIFY changed)
    Q_PROPERTY(int revision READ revision NOTIFY changed)

    Q_PROPERTY(bool canUndo READ canUndo NOTIFY changed)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY changed)
    Q_PROPERTY(QString undoDescription READ undoDescription NOTIFY changed)
    Q_PROPERTY(QString redoDescription READ redoDescription NOTIFY changed)

    Q_PROPERTY(QString selectedScene READ selectedScene NOTIFY selectionChanged)
    Q_PROPERTY(QString selectedNode READ selectedNode NOTIFY selectionChanged)
    /// Every selected node, in the order the scene holds them. `selectedNode` is the last one
    /// clicked and stays the one panels follow; this is what operations act on (ADR-0037).
    Q_PROPERTY(QStringList selectedNodes READ selectedNodes NOTIFY selectionChanged)
    /// Everything the properties panel shows about the selected node, or empty when nothing is
    /// selected.
    Q_PROPERTY(QVariantMap nodeProperties READ nodeProperties NOTIFY selectionChanged)

    /// The canvas every canvas-shaped panel in the shell is working on: which scenes the
    /// scenes panel lists, where a new scene lands, which canvas the emergency button
    /// designates on. Selection, not document state -- it is not saved with the project.
    Q_PROPERTY(QString currentCanvas READ currentCanvas NOTIFY canvasChanged)
    Q_PROPERTY(QString currentCanvasName READ currentCanvasName NOTIFY canvasChanged)
    /// The current canvas is the first one. Linking is a secondary canvas's function, so the
    /// scenes panel shows no link control at all while this is true (ADR-0027).
    Q_PROPERTY(bool currentCanvasIsMain READ currentCanvasIsMain NOTIFY canvasChanged)
    /// How many scenes belong to the current canvas. A canvas still holding scenes cannot be
    /// removed, so the panel greys its own button rather than offering a refused press.
    Q_PROPERTY(int currentCanvasSceneCount READ currentCanvasSceneCount NOTIFY changed)

    Q_PROPERTY(QStringList problems READ problems NOTIFY problemsChanged)
    /// How many more there are that the operator chose not to see.
    Q_PROPERTY(int hiddenProblems READ hiddenProblems NOTIFY problemsChanged)
    Q_PROPERTY(QString monitoringOutput READ monitoringOutput NOTIFY changed)
    Q_PROPERTY(QStringList blendModes READ blendModes CONSTANT)
    Q_PROPERTY(QVariantList countdowns READ countdowns NOTIFY changed)

public:
    explicit Document(QObject* parent = nullptr);
    ~Document() override;
    [[nodiscard]] QVariantList countdowns() const;
    /// Whether a capture device reads through CoreMediaIO by default (external, non-Apple).
    Q_INVOKABLE bool coreMediaIODefault(const QString& device) const;
    Q_INVOKABLE QVariantList countdownTextSources() const;
    Q_INVOKABLE QVariantList countdownScenes() const;
    Q_INVOKABLE QString addCountdown(const QString& sourceId);
    Q_INVOKABLE void configureCountdown(const QString& sourceId, const QVariantMap& settings);
    Q_INVOKABLE void controlCountdown(const QString& sourceId, const QString& action);
    /// Swap this timer with its neighbour in the dock's order. Not a reorder of the project's
    /// source list, which belongs to the sources panel.
    Q_INVOKABLE void moveCountdown(const QString& sourceId, bool up);
    /// The dock's play-all and stop-all, which only appear once there is more than one timer.
    Q_INVOKABLE void controlAllCountdowns(const QString& action);
    Q_INVOKABLE QVariantMap countdownStatus(const QString& sourceId) const;
    Q_INVOKABLE void removeCountdown(const QString& sourceId);
    Q_INVOKABLE bool importCountdowns(const QString& path);

    /// Where to open from. Empty means a new, unsaved document. Call before the QML engine
    /// instantiates the singleton.
    static void configure(std::filesystem::path project_dir);
    static Document* create(QQmlEngine*, QJSEngine*);

    /// The current canvas's pair. The `scenes` and `nodes` QML properties and the self-check
    /// go through these; a panel bound to one particular canvas uses scenesFor/nodesFor.
    [[nodiscard]] QAbstractItemModel* scenesModel() { return scenesFor(current_canvas_); }
    [[nodiscard]] QAbstractItemModel* nodesModel() { return nodesFor(current_canvas_); }
    [[nodiscard]] QAbstractItemModel* sourcesModel() { return &sources_; }
    [[nodiscard]] QAbstractItemModel* busesModel() { return &buses_; }
    [[nodiscard]] QAbstractItemModel* favouriteScenesModel() { return &favourites_; }
    [[nodiscard]] QAbstractItemModel* decksModel() { return &decks_; }
    [[nodiscard]] QAbstractItemModel* outputsModel() { return &outputs_; }
    [[nodiscard]] QAbstractItemModel* canvasesModel() { return &canvases_; }
    [[nodiscard]] QAbstractItemModel* mixerStripsModel() { return &mixer_strips_; }

    /// The scene list of one canvas, and the node tree of that canvas's selected scene.
    ///
    /// Each canvas gets its own pair of panels -- "Scenes: Main", "Sources: Vertical" -- so
    /// each needs its own model and its own selected scene. An empty `canvasId` means the
    /// first canvas, which is how the layout's plain "scenes" and "sources" panel ids keep
    /// working: Main is `canvases[0]` and the command layer will not let it be otherwise
    /// (ADR-0027), so it is the one canvas whose panel id can be a constant.
    Q_INVOKABLE [[nodiscard]] QAbstractItemModel* scenesFor(const QString& canvasId);
    Q_INVOKABLE [[nodiscard]] QAbstractItemModel* nodesFor(const QString& canvasId);
    /// Which scene that canvas's panels are showing.
    Q_INVOKABLE [[nodiscard]] QString selectedSceneOn(const QString& canvasId) const;
    /// Select a scene in a particular canvas's list. The canvas the shell is working on
    /// follows: clicking a row in "Scenes: Vertical" is how an operator says "Vertical now".
    Q_INVOKABLE void selectSceneOn(const QString& canvasId, const QString& sceneId);
    /// The name a panel title puts after "Scenes: ". Empty `canvasId` means the first canvas.
    Q_INVOKABLE [[nodiscard]] QString canvasNameOf(const QString& canvasId) const;
    /// That canvas's pixel size, so its Program panel can be drawn the shape it really is.
    /// Empty `canvasId` means the first canvas; an unknown one gives an invalid size.
    Q_INVOKABLE [[nodiscard]] QSize canvasSizeOf(const QString& canvasId) const;
    /// A canvas's frame rate as a number, for a panel that wants to say "60.0". Empty id means
    /// the first canvas; an unknown one gives zero. Exact arithmetic stays in the document --
    /// 59.94 is 60000/1001 and this is only for showing.
    Q_INVOKABLE [[nodiscard]] double canvasFpsOf(const QString& canvasId) const;
    /// The rectangle the program picture draws for this node, in canvas pixels, and the terms a
    /// resize needs to keep the opposite edge still. Empty when this canvas's program scene does
    /// not draw that node.
    /// The pixel size of the surface a node is positioned against, as `width` and `height`.
    ///
    /// The document stores a position and box as fractions of that surface (ADR-0070), so
    /// anything speaking pixels -- the OBS protocol, which does -- multiplies and divides by
    /// this. Unlike `placedRect` it names the scene rather than assuming the canvas's program
    /// scene, and it answers for a node that is not currently drawable. Empty when the scene,
    /// the node or a sized canvas is missing.
    Q_INVOKABLE [[nodiscard]] QVariantMap nodeSpace(const QString& sceneId,
                                                    const QString& nodeId) const;
    Q_INVOKABLE [[nodiscard]] QVariantMap placedRect(const QString& canvasId,
                                                     const QString& nodeId) const;
    /// Every such rectangle in the program scene, topmost first, so a click can find a source.
    Q_INVOKABLE [[nodiscard]] QVariantList placedNodes(const QString& canvasId) const;
    /// Select that node, and the program scene the picture is of, so a drag edits the picture.
    Q_INVOKABLE void focusPlacedNode(const QString& canvasId, const QString& nodeId);
    /// Every canvas id, first one first. Drives the per-canvas panels the workspace keeps.
    Q_INVOKABLE [[nodiscard]] QStringList canvasIds() const;
    /// The same list, by name, in the same order.
    Q_INVOKABLE [[nodiscard]] QStringList canvasNames() const;
    [[nodiscard]] QAbstractItemModel* encodesModel() { return &encodes_; }
    [[nodiscard]] QAbstractItemModel* audioEncodesModel() { return &audio_encodes_; }

    [[nodiscard]] QString projectName() const;
    [[nodiscard]] QString projectPath() const;
    [[nodiscard]] bool dirty() const;
    [[nodiscard]] int revision() const;
    [[nodiscard]] bool canUndo() const;
    [[nodiscard]] bool canRedo() const;
    [[nodiscard]] QString undoDescription() const;
    [[nodiscard]] QString redoDescription() const;
    /// The current canvas's selected scene. Properties, Controls and the emergency
    /// designation all mean this one; a panel bound to a particular canvas asks
    /// selectedSceneOn instead.
    [[nodiscard]] QString selectedScene() const { return selectedSceneOn(current_canvas_); }
    [[nodiscard]] QString selectedNode() const { return selected_node_; }
    [[nodiscard]] QStringList selectedNodes() const;

    /// Extend or narrow the selection, the way every list in every other application does.
    /// `ctrl` toggles one node, `shift` takes everything between the anchor and this one.
    /// Neither means a plain click, which selects just this one.
    Q_INVOKABLE void selectNodeExtended(const QString& canvasId, const QString& nodeId,
                                        bool ctrl, bool shift);
    /// Put the selected nodes in a new group, at the topmost one's place (Ctrl+G).
    Q_INVOKABLE void groupSelectedNodes();
    /// The group a node sits in, or "" when it sits at the top of the scene.
    Q_INVOKABLE [[nodiscard]] QString parentOfNode(const QString& nodeId) const;
    /// Take a group apart: its children move to where it was, in order, and the group goes.
    /// The children keep their own transforms, so what the group's transform was doing to
    /// them is lost -- see ADR-0037.
    Q_INVOKABLE void ungroupNode(const QString& nodeId);

    /// Remove every selected source, as one undoable step. A node inside another selected node
    /// is left to its parent rather than removed twice (ADR-0037).
    Q_INVOKABLE void removeSelectedNodes();
    /// Copy every selected source. Pasting puts them all back, in scene order.
    Q_INVOKABLE void copySelectedNodes();
    /// Select every source in the scene on screen (Ctrl+A). Top-level nodes only: taking the
    /// children as well would mean a group and its contents both selected, which every
    /// operation then has to undo again (ADR-0037).
    Q_INVOKABLE void selectAllNodes();

    /// Move every selected source into `groupId`, or out to the top of the scene when it is
    /// empty. The gesture the Sources panel has instead of dragging, which it cannot do yet.
    Q_INVOKABLE void moveSelectedIntoGroup(const QString& groupId);

    /// Drop the selected sources at a row, the way a layers panel does (ADR-0038).
    ///
    /// `zone` is "above", "below" or "into": above and below put them beside `targetId` among
    /// its own siblings, into puts them inside it when it is a group. Refused when the target
    /// is inside what is being dragged -- a node cannot be moved into itself.
    Q_INVOKABLE void dropSelectedAt(const QString& targetId, const QString& zone);
    /// Whether that drop would do anything, so the panel can draw the line only where one
    /// would land.
    Q_INVOKABLE [[nodiscard]] bool canDropAt(const QString& targetId, const QString& zone) const;
    /// The node at a row of the current canvas's flattened tree, and whether it is a group:
    /// {id, isGroup}. What the panel needs to turn a pointer position into a drop target
    /// without reaching into model roles by number.
    Q_INVOKABLE void toggleGroupExpanded(const QString& canvasId, const QString& nodeId);
    Q_INVOKABLE [[nodiscard]] QVariantMap nodeAtRow(int row) const;
    /// The row a node occupies in that flattened tree, or -1. The inverse of `nodeAtRow`,
    /// for drawing the drop line.
    Q_INVOKABLE [[nodiscard]] int rowOfNode(const QString& nodeId) const;

    [[nodiscard]] QVariantMap nodeProperties() const;
    [[nodiscard]] QStringList problems() const;
    [[nodiscard]] int hiddenProblems() const;
    /// Takes a line of `problems` off the list: until MunkiCast restarts, or for good.
    Q_INVOKABLE void hideProblem(const QString& line, bool always);
    /// Puts back every hidden problem this project still has.
    Q_INVOKABLE void showHiddenProblems();
    /// Whether a media file is there, from memory. Looked for on another thread, because on a
    /// network drive every look is a wait; a file not looked for yet counts as there.
    [[nodiscard]] bool mediaPresent(const std::string& path) const;
    void lookForMedia() const;
    [[nodiscard]] QString monitoringOutput() const;
    Q_INVOKABLE [[nodiscard]] QVariantMap monitoringOutputChoices() const;
    Q_INVOKABLE void setMonitoringOutput(const QString& output);
    [[nodiscard]] QStringList blendModes() const;
    [[nodiscard]] QString currentCanvas() const { return current_canvas_; }
    [[nodiscard]] QString currentCanvasName() const;
    [[nodiscard]] bool currentCanvasIsMain() const;
    [[nodiscard]] int currentCanvasSceneCount() const;

    // ---- selection (UI state, not document state) -------------------------------------------

    Q_INVOKABLE void selectScene(const QString& id);
    Q_INVOKABLE void activateScene(const QString& id);
    Q_INVOKABLE void selectNode(const QString& id);
    Q_INVOKABLE void selectCanvas(const QString& id);

    // ---- canvases ----------------------------------------------------------------------------

    /// Connected: with an encoder and a destination of its own. Otherwise the canvas alone.
    Q_INVOKABLE void addCanvas(const QString& name, int width, int height, double fps,
                               bool connected);
    /// The size and rate in Preferences, connected.
    void addCanvas(const QString& name, bool vertical = false);
    Q_INVOKABLE void removeCanvas(const QString& id);
    Q_INVOKABLE void renameCanvas(const QString& id, const QString& name);
    Q_INVOKABLE void setCanvasSize(const QString& id, int width, int height);
    /// The rate as a fraction, because 60000/1001 is a different clock from 60/1 and rounding
    /// it to 59.94 at the model boundary would lose which one the operator meant.
    Q_INVOKABLE void setCanvasFps(const QString& id, int num, int den);

    // ---- scene links -------------------------------------------------------------------------

    /// Secondary canvases offered by the scene linker, as {id, name}.
    Q_INVOKABLE [[nodiscard]] QVariantList sceneLinkCanvases() const;
    /// Every scene on Main, as {id, name, ticked, takenBy}, for the link popup of `sceneId`.
    /// `ticked` is true when that Main scene already brings this scene up; `takenBy` names the
    /// scene it currently brings up on this canvas instead, and is empty when it is free.
    Q_INVOKABLE [[nodiscard]] QVariantList mainScenesForLink(const QString& sceneId) const;
    /// Commit a whole tick-list as one undo step. Links not in the list are removed, links in
    /// it that point elsewhere on this canvas are moved, and the notice names what moved.
    Q_INVOKABLE void commitSceneLinks(const QString& sceneId, const QStringList& mainSceneIds);
    /// How many Main scenes bring `sceneId` up. Drives the chain icon's colour.
    Q_INVOKABLE [[nodiscard]] int sceneLinkCount(const QString& sceneId) const;

    // ---- scenes -----------------------------------------------------------------------------

    Q_INVOKABLE void addScene(const QString& name);
    /// Add a scene to a named canvas. Empty `canvasId` means the first one.
    Q_INVOKABLE void addSceneOn(const QString& canvasId, const QString& name);
    /// Select a node in a particular canvas's tree. The canvas the shell is working on
    /// follows, exactly as it does for a scene.
    Q_INVOKABLE void selectNodeOn(const QString& canvasId, const QString& nodeId);
    Q_INVOKABLE void removeScene(const QString& id);
    Q_INVOKABLE void renameScene(const QString& id, const QString& name);
    Q_INVOKABLE void duplicateScene(const QString& id);
    /// Negative moves it towards the top of the list.
    Q_INVOKABLE void moveScene(const QString& id, int delta);
    Q_INVOKABLE void reorderScene(const QString& id, const QString& target, bool after,
                                 bool favourites = false);
    Q_INVOKABLE void moveSceneInList(const QString& id, int delta, bool favourites = false);
    /// Mark a scene as one to reach for. Favourites are part of the document, not the layout:
    /// they travel with the project and are the same set whichever workspace is on screen.
    Q_INVOKABLE void setSceneFavourite(const QString& id, bool favourite);
    /// Make a scene this canvas's safety net (ADR-0025). Checks suitability first and reports
    /// what is wrong rather than silently accepting a net that will not hold.
    Q_INVOKABLE void setEmergencyScene(const QString& id);
    /// What is wrong with using this scene as a safety net, for the confirmation the designation
    /// flow shows. Empty when it is suitable.
    Q_INVOKABLE [[nodiscard]] QStringList emergencySceneProblems(const QString& id) const;

    // ---- sources (project level; a source node binds one) -------------------------------------

    /// The source types this build can hold in a document. A colour is drawn by the program
    /// preview; nothing else is. The list is here because a document that cannot name what it
    /// is waiting for is harder to build a pipeline against than one that can.
    /// What the add dialog lists down its left side: every source type, plus "Scene".
    ///
    /// Separate from `sourceTypes` deliberately. A scene is not a source -- it has no settings
    /// schema, cannot be created from the "+ Add new" row and is not stored in
    /// `Project::sources` -- so putting it in that list would make every consumer of it treat
    /// a precomp as a kind of source. The dialog is a dialog; this is the dialog's list.
    Q_PROPERTY(QVariantList addableKinds READ addableKinds CONSTANT)
    [[nodiscard]] QVariantList addableKinds() const;

    Q_PROPERTY(QVariantList sourceTypes READ sourceTypes CONSTANT)
    [[nodiscard]] QVariantList sourceTypes() const;

    /// Put a new source of this type into the current scene: make the source, make a source
    /// node, bind them. One `Batch`, so it is one undo step -- nobody pressing Ctrl+Z after
    /// adding a camera wants the node back without its source.
    Q_INVOKABLE void addNewSourceToScene(const QString& name, const QString& type,
                                         bool visible = true);
    /// Put a source the project already has into the current scene. Also one step, and
    /// deliberately does not create a second source: one camera, opened once, in six scenes.
    Q_INVOKABLE void addExistingSourceToScene(const QString& sourceId, bool visible = true);

    /// Put a whole scene into the current scene as one node -- a precomp (ADR-0034).
    ///
    /// A live reference, not a copy: editing the referenced scene changes every scene showing
    /// it. The node carries its own size, where (0,0) means "the canvas I am composited into",
    /// which is how a 2560x1440 overlay scene sits correctly inside a vertical one.
    Q_INVOKABLE void addSceneToScene(const QString& sceneId, bool visible = true);

    // ---- the clipboard ------------------------------------------------------------------
    //
    // Shell state, not document state, and not the system clipboard: what is held is a node or
    // a scene out of *this* project, and pasting it into another process would mean a
    // serialisation format nothing else can read. It is deliberately not in the layout either
    // -- a copied source is not worth restoring on the next launch (ADR-0036).

    /// Copy the selected source node. Empty when nothing is selected.
    Q_INVOKABLE void copySelectedNode();
    /// Copy a whole scene, to be pasted onto any canvas.
    Q_INVOKABLE void copyScene(const QString& sceneId);
    /// Paste what was copied. A node goes into the current scene, a scene onto the current
    /// canvas as a new scene.
    Q_INVOKABLE void paste();
    /// What `paste()` would do, for the menu item: "" when there is nothing to paste.
    Q_INVOKABLE [[nodiscard]] QString pasteDescription() const;
    /// How many sources would land outside the canvas being pasted onto. The paste asks before
    /// it goes ahead when this is not zero -- a landscape layout dropped onto a vertical canvas
    /// mostly misses.
    Q_INVOKABLE [[nodiscard]] int pasteWouldMissCanvas() const;
    /// The scenes that can be put into the current one: every scene except the current scene
    /// itself and any that would make a loop. Each entry is {id, name, canvasName}.
    Q_INVOKABLE [[nodiscard]] QVariantList scenesForPrecomp() const;

    /// Every source of one type, for the add dialog's right-hand grid. Each entry carries what
    /// the tile needs to draw itself: `id`, `name`, `typeTitle`, `useCount`, `selfContained`,
    /// and `swatch` -- a colour string when the source is one we can honestly preview without a
    /// renderer, empty otherwise, in which case the tile falls back to the type's glyph.
    Q_INVOKABLE [[nodiscard]] QVariantList sourcesOfType(const QString& type) const;
    /// The most recently created sources, newest first, whatever their type. Sources are
    /// appended to the project, so this is the tail reversed -- the real order, not a guess.
    Q_INVOKABLE [[nodiscard]] QVariantList recentSources(int limit) const;

    // ---- a source's own settings, behind the gear in the Sources panel ----------------------
    //
    // A source's settings are document state, not pipeline state: they are what the render
    // process will be told to open when it exists, and they serialise into the project today.
    // So editing them now is real work rather than a mock-up -- the same reasoning that applies
    // to the outputs panel, which configures encoders no encoder reads yet.

    /// What a source of this type is configured by, in the order the dialog should draw it.
    /// Each entry carries `key`, `label`, `kind` and `value` -- the type's default -- plus
    /// `choices` and `suffix` where the kind uses them.
    ///
    /// A `note` entry has no key and no value: it is a line of prose the dialog prints above
    /// the field it is about. They are in the schema rather than looked up separately so that
    /// a note sits where it belongs instead of all of them piling up at the top.
    Q_INVOKABLE [[nodiscard]] QVariantList sourceSettingsSchema(const QString& type) const;
    /// Every file this source reads, for asking `AssetCache` about its cache state. Empty for
    /// a source type that is not file-backed, and for one that has gone from the project.
    Q_INVOKABLE [[nodiscard]] QStringList sourceAssetPaths(const QString& id) const;
    Q_INVOKABLE void showFilters(const QString& target);
    Q_INVOKABLE QVariantMap filterDetails(const QString& target) const;
    Q_INVOKABLE QVariantList filterTypes(const QString& owner) const;
    /// The editable fields of an effect of this type, carrying these values.
    ///
    /// For clip effects on the Edit tab, which present the same schema a source's effects do.
    Q_INVOKABLE QVariantList clipEffectFields(const QString& type,
                                              const QVariantMap& params) const;
    Q_INVOKABLE void addFilter(const QString& owner, const QString& type);
    Q_INVOKABLE void editFilter(const QString& owner, const QString& effect, const QString& name,
                                bool enabled, const QVariantMap& values);
    Q_INVOKABLE void moveFilter(const QString& owner, const QString& effect, int offset);
    Q_INVOKABLE void removeFilter(const QString& owner, const QString& effect);
    Q_INVOKABLE [[nodiscard]] QVariantMap videoFormatChoices(const QString& device) const;

    /// What the compositor says about one monitor: name, description, size and refresh. Empty
    /// when that connector is not connected, which is what the settings dialog shows instead of
    /// a preview it cannot draw. An empty connector means the first screen (ADR-0041).
    Q_INVOKABLE [[nodiscard]] QVariantMap screenDetails(const QString& connector) const;

    /// Whether any canvas's program scene holds a source whose picture changes on its own -- a
    /// screen, a window, a camera, a browser, a playing file. The preview republishes on a timer
    /// only while this is true (ADR-0024 keeps the document the only other reason to republish).
    [[nodiscard]] bool hasLiveSource() const;
    /// Everything the settings dialog needs: the tile fields plus `settings`, which is the
    /// stored values with the type's defaults showing through wherever a key is absent.
    Q_INVOKABLE [[nodiscard]] QVariantMap sourceDetails(const QString& id) const;
    /// Commit a dialog's worth of edits as one `SetSource`, and so one undo step.
    ///
    /// Values are coerced to the kind the schema declares for each key, which is what stops a
    /// field from changing which alternative of `ParamValue` a setting is stored as merely by
    /// being typed into. Keys the schema does not name are left exactly as they were: a project
    /// written by a later build keeps settings this one cannot draw.
    Q_INVOKABLE void applySourceSettings(const QString& id, const QString& name,
                                         const QVariantMap& values);

    /// Add a source to the *project* only: nothing appears in any scene. Not `addSourceNode`,
    /// which is the other half -- a node in the current scene, bound to nothing -- and not
    /// `addNewSourceToScene`, which is both at once and is what the add dialog uses.
    Q_INVOKABLE void addSource(const QString& name, const QString& type);
    Q_INVOKABLE void removeSource(const QString& id);
    /// The scenes holding a node bound to this source, by name, each listed once however many
    /// times it appears there. What the delete confirmation shows before it is agreed to.
    Q_INVOKABLE [[nodiscard]] QStringList scenesUsing(const QString& sourceId) const;
    /// The same question, answered with enough to act on: each scene's id, name, canvas and how
    /// many nodes in it are bound to this source. For the "Used by" menu, which selects one.
    Q_INVOKABLE [[nodiscard]] QVariantList scenesUsingDetail(const QString& sourceId) const;
    /// Select a scene, and its canvas with it, without closing whatever is on top. Selection is
    /// not an edit, so this makes no undo step: it moves what is being looked at behind the
    /// dialog, ready for when the operator closes it.
    Q_INVOKABLE void showSceneInBackground(const QString& sceneId);
    /// Delete the source *and* every node bound to it, as one undoable step (ADR-0033). The
    /// bare `removeSource` leaves those nodes bound to nothing on purpose; the manager does
    /// not, because "remove it from those scenes" is what the operator was shown and agreed to.
    Q_INVOKABLE void removeSourceAndUses(const QString& id);
    Q_INVOKABLE void renameSource(const QString& id, const QString& name);
    /// Bind the selected source node to this source, or to nothing when the id is empty.
    Q_INVOKABLE void bindSelectedNode(const QString& sourceId);

    // ---- buses (the audio graph) -------------------------------------------------------------
    //
    // Nothing here makes a sound: there is no audio host yet, so the mixer edits routing and
    // levels in the document and says plainly that it is not metering anything. The alternative
    // -- drawing moving meters off a timer -- would make the panel look finished and make it
    // impossible to tell later which half works.

    /// The bus kinds a document can hold, as {id, title, note} for the add menu.
    Q_PROPERTY(QVariantList busKinds READ busKinds CONSTANT)
    [[nodiscard]] QVariantList busKinds() const;

    Q_INVOKABLE void addBus(const QString& name, const QString& kind);
    Q_INVOKABLE void removeBus(const QString& id);
    Q_INVOKABLE void renameBus(const QString& id, const QString& name);
    /// `dragging` true while the fader is under the pointer: the whole drag becomes one undo
    /// step that lands back where it started. The caller must finish with `endGesture()`.
    Q_INVOKABLE void setBusGain(const QString& id, double gainDb, bool dragging = false);
    /// The operator let go. Harmless if no drag was in progress.
    Q_INVOKABLE void endGesture();
    Q_INVOKABLE void setBusPan(const QString& id, double pan);
    Q_INVOKABLE void setBusMute(const QString& id, bool mute);
    /// Heard locally. Never changes the program mix, and there is deliberately no solo
    /// (ADR-0031): solo here would be document state, so it would silence other buses on air.
    Q_INVOKABLE void setBusMonitor(const QString& id, bool monitor);
    /// Hides the strip and nothing else: still routed, still on air (ADR-0032).
    Q_INVOKABLE void setBusHidden(const QString& id, bool hidden);
    /// How many strips are hidden, both halves counted. Asked of the document rather than
    /// counted in QML, which would have to name model roles by numeric offset -- the exact
    /// thing that silently re-pointed four self-check assertions when a role was inserted.
    Q_INVOKABLE [[nodiscard]] int hiddenStripCount() const;
    /// Stops the fader and nothing else. Mute still works.
    Q_INVOKABLE void setBusLevelLocked(const QString& id, bool locked);

    /// Route this source in every scene, or disconnect it everywhere when the id is empty.
    /// Unrouted is not the same as muted, and the mixer says which it is.
    Q_INVOKABLE void routeSelectedNode(const QString& busId);
    Q_INVOKABLE void setSelectedNodeGain(double gainDb);
    Q_INVOKABLE void setSelectedNodeMute(bool mute);

    /// The same two edits, keyed by node, for the mixer: it draws many strips and none of them
    /// is the selection, so routing a strip must not require selecting it first.
    Q_INVOKABLE void setNodeGain(const QString& sceneId, const QString& nodeId, double gainDb,
                                 bool dragging = false);
    Q_INVOKABLE void setNodeMute(const QString& sceneId, const QString& nodeId, bool mute);
    Q_INVOKABLE void setNodeMonitor(const QString& sceneId, const QString& nodeId,
                                    bool monitor);
    Q_INVOKABLE void setNodeHidden(const QString& sceneId, const QString& nodeId, bool hidden);
    Q_INVOKABLE void setNodeLevelLocked(const QString& sceneId, const QString& nodeId,
                                        bool locked);
    Q_INVOKABLE void routeNode(const QString& sceneId, const QString& nodeId,
                               const QString& busId);

    // ---- decks and outputs (the controls panel) ---------------------------------------------
    //
    // Nothing here starts a broadcast. The render process draws the program preview and does
    // not encode or send, and this panel does not start it. What these edit is the document --
    // which scene is on program, which is staged on preview, what each output would encode and
    // where it would send it. That is the state a later encode will read.

    /// Transitions this build can name, as {id, title}. One of them is a cut, which is the only
    /// one that needs no renderer to be honest about.
    Q_PROPERTY(QVariantList transitions READ transitions NOTIFY changed)
    [[nodiscard]] QVariantList transitions() const;
    Q_INVOKABLE QVariantMap stingerSettings(const QString& deckId) const;
    Q_INVOKABLE void setStingerTiming(const QString& deckId, int cutMs, int durationMs);
    Q_INVOKABLE bool saveStinger(const QString& deckId, const QString& name, const QString& path,
                                 int cutMs, int durationMs, const QString& sourceId);
    Q_PROPERTY(Connectors* connectors READ connectors CONSTANT)
    Connectors* connectors() { return &connectors_; }
    Q_INVOKABLE void setOutputService(const QString& id, const QString& service);
    Q_INVOKABLE void connectOutputAccount(const QString& id);
    Q_PROPERTY(QVariantList destinationKinds READ destinationKinds CONSTANT)
    [[nodiscard]] QVariantList destinationKinds() const;
    /// Every encoder a document may name, whichever computer it was made on.
    [[nodiscard]] QVariantList codecs() const;
    /// The ones that work on this computer, which are the ones to offer.
    Q_PROPERTY(QVariantList encoders READ encoders NOTIFY encodersChanged)
    /// A recording's file name from the pattern in Preferences: {output}, {date} and {time}.
    Q_INVOKABLE [[nodiscard]] static QString recordingName(const QString& pattern,
                                                           const QString& output,
                                                           const QDateTime& when);
    [[nodiscard]] QVariantList encoders() const;
    /// False until the graphics cards have been asked, when the list is only a start.
    Q_PROPERTY(bool encodersKnown READ encodersKnown NOTIFY encodersChanged)
    [[nodiscard]] bool encodersKnown() const;
    /// The `id` in `encoders` for what a document says, or empty when it is not on this computer.
    Q_INVOKABLE [[nodiscard]] QString encoderFor(const QString& codec,
                                                 const QString& implementation,
                                                 const QString& device = {}) const;
    /// What an export in `format` ("h264", "h265") can be encoded with, as {id, title}: the best
    /// there is, each graphics card, the processor. Empty for the formats with one way only.
    Q_INVOKABLE [[nodiscard]] QVariantList exportEncoders(const QString& format) const;
    /// The best one here for a document whose own is missing.
    Q_INVOKABLE [[nodiscard]] QVariantMap encoderInstead(const QString& codec) const;
    Q_INVOKABLE [[nodiscard]] QString encoderTitle(const QString& codec,
                                                   const QString& implementation) const;

    Q_INVOKABLE void setDeckProgram(const QString& deckId, const QString& sceneId);
    Q_INVOKABLE void setDeckPreview(const QString& deckId, const QString& sceneId);
    /// Put what is on preview onto program. The transition itself is the renderer's job; what
    /// this does is move the pointer, which is the part that lives in the document.
    Q_PROPERTY(QVariantMap mainDeck READ mainDeck NOTIFY changed)
    [[nodiscard]] QVariantMap mainDeck() const;
    Q_PROPERTY(QVariantList quickTransitions READ quickTransitions NOTIFY changed)
    [[nodiscard]] QVariantList quickTransitions() const;
    Q_INVOKABLE void setQuickTransition(int index, const QString& transition, int durationMs);
    Q_INVOKABLE void removeQuickTransition(int index);
    Q_INVOKABLE void triggerQuickTransition(int index);
    Q_INVOKABLE void takeDeck(const QString& deckId);
    Q_INVOKABLE void setDeckStudioMode(const QString& deckId, bool studio);
    Q_INVOKABLE void setDeckTransition(const QString& deckId, const QString& transition,
                                       int durationMs);

    /// How many distinct encodes the project asks of the GPU. Not the number of outputs:
    /// destinations sharing one encode cost one (ADR-0029).
    Q_INVOKABLE [[nodiscard]] int encodeCount() const;
    Q_INVOKABLE void addOutput(const QString& name);
    Q_INVOKABLE void removeOutput(const QString& id);
    /// The replay buffer and the last recorder are always there.
    Q_INVOKABLE [[nodiscard]] bool canRemoveOutput(const QString& id) const;
    /// Another recorder, and another destination. Nothing is connected to either, or armed: what
    /// goes where is for the operator to say.
    Q_INVOKABLE void addRecorder();
    Q_INVOKABLE void addDestination();
    /// Every armed and connected recorder as {output, encode, path}: what Record starts. Each
    /// call gives out new file names, and says which armed ones are missing a connection.
    Q_INVOKABLE [[nodiscard]] QVariantList recordingTargets();
    Q_INVOKABLE void renameOutput(const QString& id, const QString& name);
    Q_INVOKABLE void setOutputEnabled(const QString& id, bool enabled);
    /// Arm or disarm every streaming destination in one undo step. Recording and Backtrack are
    /// untouched; destinations with no URL yet are skipped rather than failing the batch.
    Q_INVOKABLE void setAllOutputsEnabled(bool enabled);
    Q_INVOKABLE void setReplaySettings(const QString& id, int seconds, int memoryMB);
    Q_INVOKABLE QString replayOutputId() const;
    Q_INVOKABLE QString replayPath() const;
    Q_INVOKABLE void setOutputBitrate(const QString& id, int kbps);
    Q_INVOKABLE void setOutputEncoder(const QString& id, const QString& codec,
                                      const QString& implementation);
    /// Destination kind and URL. Keys go to Secret Service, never the project (ADR-0049).
    Q_INVOKABLE void setOutputDestination(const QString& id, const QString& kind,
                                          const QString& url);
    Q_INVOKABLE QVariantList encodeChoices() const;
    Q_INVOKABLE QVariantMap outputEncoderSettings(const QString& id) const;
    Q_INVOKABLE void setOutputEncodingOptions(const QString& id, const QString& rateControl,
                                             const QString& preset, int keyframeMs);
    Q_INVOKABLE void makeOutputEncodeIndependent(const QString& id);
    Q_INVOKABLE void setOutputEncoderExtra(const QString& id, const QString& key,
                                           const QVariant& value);
    Q_INVOKABLE void saveOutputKey(const QString& id, const QString& key);
    Q_INVOKABLE void setOutputCredentialRef(const QString& id, const QString& ref);
    /// Point an output at an encode that already exists -- the Aitum case: encode 1080p once,
    /// send it to Twitch and Kick (ADR-0029). The outputs manager window is where this lives.
    Q_INVOKABLE void setOutputEncode(const QString& outputId, const QString& encodeId);
    /// A new destination hung straight off an existing encode, which is the same reuse said
    /// the other way round.
    Q_INVOKABLE void addOutputOnEncode(const QString& encodeId, const QString& name);
    /// A new encode of the current canvas, with one unconfigured destination.
    Q_INVOKABLE void addEncode();
    Q_INVOKABLE void initializeEncodeGraph();
    Q_INVOKABLE void disconnectGraphPort(const QString& kind, const QString& id,
                                         const QString& port);
    Q_INVOKABLE bool connectGraphPorts(const QString& sourceKind, const QString& sourceId,
                                       const QString& targetKind, const QString& targetId,
                                       const QString& targetPort);
    Q_INVOKABLE QString recordingEncodeId() const;
    Q_INVOKABLE QVariantMap streamingTarget() const;
    Q_INVOKABLE void removeEncode(const QString& id);
    Q_INVOKABLE QVariantMap encodeSettings(const QString& id) const;
    Q_INVOKABLE void setEncodeBitrate(const QString& id, int kbps);
    Q_INVOKABLE void setEncodeEncoder(const QString& id, const QString& codec,
                                      const QString& implementation, const QString& device = {});
    Q_INVOKABLE void setEncodeOptions(const QString& id, const QString& rateControl,
                                      const QString& preset, int keyframeMs);
    Q_INVOKABLE void setEncodeExtra(const QString& id, const QString& key, const QVariant& value);
    static void configurePresets(std::filesystem::path path);
    Q_PROPERTY(QStringList encoderPresetNames READ encoderPresetNames NOTIFY encoderPresetsChanged)
    QStringList encoderPresetNames() const;
    Q_INVOKABLE bool saveEncoderPreset(const QString& encodeId, const QString& name, bool overwrite = false);
    Q_INVOKABLE bool applyEncoderPreset(const QString& encodeId, const QString& name);
    Q_INVOKABLE bool removeEncoderPreset(const QString& name);
    static ldoc::Encode defaultEncode(const ldoc::Canvas& canvas);
    /// A scene collection as a new one starts out.
    static ldoc::Project studioProject(std::string name);

    /// Point an encode at a different canvas. Without this a second canvas can never be
    /// streamed: `addEncode` uses whichever canvas is current and nothing could change it
    /// afterwards (ADR-0035).
    Q_INVOKABLE void setEncodeCanvas(const QString& id, const QString& canvasId);
    Q_INVOKABLE void renameEncode(const QString& id, const QString& name);
    Q_INVOKABLE void setEncodeRescale(const QString& id, int width, int height,
                                     const QString& filter = {});

    // ---- audio encodes ----------------------------------------------------------------------
    //
    // The audio half of ADR-0029, and the same shape: one bitstream, named, that any number of
    // destinations receive. These were four string keys inside EncoderConfig::extra until
    // schema 4, which could not say that several destinations share one AAC stream.

    /// A new audio encode of the program bus, named for what it is.
    Q_INVOKABLE void addAudioEncode();
    Q_INVOKABLE void removeAudioEncode(const QString& id);
    Q_INVOKABLE void renameAudioEncode(const QString& id, const QString& name);
    Q_INVOKABLE void setAudioEncodeBus(const QString& id, const QString& busId);
    Q_INVOKABLE void setAudioEncodeCodec(const QString& id, const QString& codec);
    Q_INVOKABLE void setAudioEncodeBitrate(const QString& id, int kbps);
    Q_INVOKABLE [[nodiscard]] QVariantMap audioEncodeSettings(const QString& id) const;
    /// {id, name} for every audio encode, for a dropdown to choose between them.
    Q_INVOKABLE [[nodiscard]] QVariantList audioEncodeChoices() const;
    /// Which bus each audio encode could read: the program and track buses, by {id, name}.
    Q_INVOKABLE [[nodiscard]] QVariantList audioBusChoices() const;
    /// Point a destination at an audio bitstream, or at none when the id is empty. None is a
    /// destination that goes out silent, which validate() warns about rather than refusing.
    Q_INVOKABLE void setOutputAudioEncode(const QString& outputId, const QString& audioEncodeId);
    /// Which audio encode a destination names, or empty for none. A call rather than a model
    /// role lookup, because QML reading a role by its integer offset breaks the moment a role
    /// is inserted above it.
    Q_INVOKABLE [[nodiscard]] QString outputAudioEncode(const QString& outputId) const;
    /// Where a recording of this encode would be written: beside the project when there is
    /// one, in the home directory when there is not, stamped so a second take does not
    /// overwrite the first. Empty when the encode is not in the project.
    /// The styles a font family actually has -- "Regular", "Bold", "Oblique" and whatever else
    /// the face ships. Asked of the family rather than offered as a fixed list, because a face
    /// with no italic must not be offered one: Qt would synthesise a slanted Regular and the
    /// result is not the same thing as a drawn italic.
    Q_INVOKABLE [[nodiscard]] QStringList fontStyles(const QString& family) const;

    Q_INVOKABLE void setRecordingDirectory(const QString& outputId, const QString& path);
    Q_INVOKABLE [[nodiscard]] QString recordingDirectory() const;
    Q_INVOKABLE [[nodiscard]] QString recordingPathFor(const QString& encodeId,
                                                       const QString& outputId = {}) const;
    /// Which canvas an encode reads. For the graph, which draws that as an edge.
    Q_INVOKABLE [[nodiscard]] QString encodeCanvasOf(const QString& encodeId) const;
    /// {id, audioEncode} for every destination that carries audio. The graph's other edge;
    /// destinations with no audio are simply absent rather than listed with an empty field.
    Q_INVOKABLE [[nodiscard]] QVariantList outputsWithAudio() const;

    /// Move a node on the Encode workspace's graph. `kind` is "encode", "audio-encode" or
    /// "output".
    ///
    /// `dragging` is true while the pointer is still down, so a whole drag becomes one undo
    /// step and lands back where it started -- the same gesture handling as setBusGain and
    /// setNodeFrame. The caller must finish with endGesture().
    Q_INVOKABLE void setGraphPosition(const QString& kind, const QString& id, double x, double y,
                                      bool dragging = false);

    // ---- the nodes of the current scene ------------------------------------------------------
    //
    // "Node" rather than "source" in these names because they act on whatever is selected,
    // groups included, and match the `SetNode*` commands underneath. Only `addSourceNode` is
    // about one kind: a source node bound to nothing yet, for `bindSelectedNode` to fill.

    Q_INVOKABLE void addSourceNode(const QString& name);
    Q_INVOKABLE void addGroup(const QString& name);
    Q_INVOKABLE void removeNode(const QString& id);
    Q_INVOKABLE void renameNode(const QString& id, const QString& name);
    Q_INVOKABLE void setNodeVisible(const QString& id, bool visible);
    Q_INVOKABLE void setNodeLocked(const QString& id, bool locked);
    /// Negative moves towards the front of the list, which is towards the top of the stack.
    Q_INVOKABLE void moveNode(const QString& id, int delta);

    // ---- the selected node's properties ------------------------------------------------------

    /// In canvas pixels, like everything else the shell exposes; converted to the stored
    /// fraction on the way in (ADR-0070).
    Q_INVOKABLE void setNodePosition(double x, double y);
    /// Position and scale together. `dragging` makes the whole gesture one undo step; the caller
    /// finishes with `endGesture()`. A canvas handle changes scale, not the layout box: with the
    /// default fit the box is not the rectangle on screen.
    ///
    /// **`x` and `y` here are fractions of the containing space, not pixels**, because the only
    /// thing that ever fed them was `solve_drawn_rect`, which now returns fractions. Nothing
    /// calls this today -- `setDrawnRect` is what the canvas handles use -- so it is left as it
    /// is rather than given a pixel boundary no caller would exercise.
    Q_INVOKABLE void setNodeFrame(double x, double y, double scaleX, double scaleY,
                                  bool dragging = false);
    /// The drawn rectangle, in canvas pixels. Rotation stays, and so does the sign of the
    /// scale. Position and scale are solved so the picture lands on this rectangle. `dragging`
    /// is the same one-undo gesture as `setNodeFrame`.
    Q_INVOKABLE void setDrawnRect(double x, double y, double width, double height,
                                  bool dragging = false);
    Q_INVOKABLE void resetTransform();
    Q_INVOKABLE void rotateBy(double degrees);
    Q_INVOKABLE void flipHorizontal();
    Q_INVOKABLE void flipVertical();
    /// `stretch` fills the canvas on both axes. Otherwise the picture keeps its aspect and sits
    /// in the middle.
    Q_INVOKABLE void fitToCanvas(bool stretch);
    Q_INVOKABLE void centerOnCanvas(bool horizontal, bool vertical);
    Q_INVOKABLE void copyTransform();
    Q_INVOKABLE void pasteTransform();
    Q_INVOKABLE [[nodiscard]] bool hasCopiedTransform() const;
    /// `front` is the top of the stack, index 0. One undo either way.
    Q_INVOKABLE void moveSelectedToEnd(bool front);
    /// Ask the sources list to rename the selection. The canvas has no text field of its own.
    Q_INVOKABLE void requestRename();
    Q_INVOKABLE void setNodeScale(double x, double y);
    Q_INVOKABLE void setNodeRotation(double degrees);
    Q_INVOKABLE void setNodeOpacity(double opacity);
    Q_INVOKABLE void setNodeBlendMode(const QString& mode);
    /// How the content fills the node's box, which is a different thing from where the box sits.
    Q_INVOKABLE void setNodeFit(const QString& fit);
    Q_INVOKABLE void setNodeBoxSize(double w, double h);
    Q_INVOKABLE void setNodeCrop(double left, double top, double right, double bottom);
    Q_INVOKABLE void setNodeAlignment(double x, double y);
    /// Which point of the drawn content the position locates: `{0,0}` top-left (the default and
    /// what every node did before), `{0.5,0.5}` centre, `{1,1}` bottom-right. Corrects the
    /// position so the content does not move when the anchor does.
    Q_INVOKABLE void setNodeAnchor(double x, double y);
    /// The same anchor on every node drawing this source, as one undo step. What the source
    /// settings page calls Anchor, because that page edits all the places a source is used.
    Q_INVOKABLE void setSourceAnchor(const QString& sourceId, double x, double y);

    Q_PROPERTY(QStringList fitModes READ fitModes CONSTANT)
    [[nodiscard]] QStringList fitModes() const;

    // ---- history and persistence -------------------------------------------------------------

    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    Q_INVOKABLE void save();
    /// Recording or streaming. While live nothing is saved -- edits stay safe in the journal --
    /// and a save asked for meanwhile happens once this goes false.
    void setLive(bool live);
    [[nodiscard]] bool live() const { return live_; }
    /// Finish any background save; used before quitting and before switching collections.
    void flushSaves();
    static void configureCollections(std::filesystem::path root, std::filesystem::path catalog);
    static std::filesystem::path lastCollection();
    /// The project's own, or every one there is when none is open.
    QVariantList collections() const;
    /// The ones that belong to no project, which every project can use. Also when none is open.
    Q_PROPERTY(QVariantList globalCollections READ globalCollections NOTIFY collectionsChanged)
    QVariantList globalCollections() const;
    /// Where a new global one would go: beside the open one, or beside the last there is.
    Q_PROPERTY(QString collectionFolder READ collectionFolder NOTIFY collectionsChanged)
    QString collectionFolder() const;
    QString collectionReport() const { return collection_report_; }
    /// Into the project, or as a global one into `folder`. So do the others that take one.
    Q_INVOKABLE bool createCollection(const QString& name, bool duplicate = false,
                                      const QString& folder = {});
    Q_INVOKABLE bool renameCollection(const QString& name);
    Q_INVOKABLE bool openCollection(const QString& path);
    Q_INVOKABLE bool removeCollection();
    /// The same for one that need not be open.
    Q_INVOKABLE bool renameCollectionAt(const QString& path, const QString& name);
    Q_INVOKABLE bool removeCollectionAt(const QString& path);
    /// List a global one that is on a disk already, or stop listing it. Its files stay as they are.
    Q_INVOKABLE bool addCollection(const QString& path);
    Q_INVOKABLE bool forgetCollection(const QString& path);
    Q_INVOKABLE bool importCollection(const QString& path, bool obs, const QString& name,
                                      int width, int height, int fpsNum, int fpsDen,
                                      const QString& folder = {});
    Q_INVOKABLE bool exportCollection(const QString& path, bool obs);

    /// Copy one, open or not, and with `media` every file it uses too, into the copy's own
    /// SourceMedia. The original and the open one stay as they are. Goes on by itself and ends in
    /// `collectionCopied`.
    Q_INVOKABLE bool copyCollectionTo(const QString& from, const QString& name,
                                      const QString& folder, bool media);
    Q_INVOKABLE void cancelCollectionCopy();
    /// {name, file, progress} of the copy being made, or empty.
    Q_PROPERTY(QVariantMap collectionCopy READ collectionCopy NOTIFY collectionCopyChanged)
    QVariantMap collectionCopy() const { return collection_copy_; }
    /// Find out what a copy would take, which `collectionMeasured` says.
    Q_INVOKABLE void measureCollection(const QString& path);

    // ---- profiles ---------------------------------------------------------------------------

    static void configureProfiles(std::filesystem::path path);
    /// Every profile on this computer as {id, name}, and the one in use: where it streams to. The
    /// encoders are the project's.
    Q_PROPERTY(QVariantList profiles READ profiles NOTIFY profilesChanged)
    Q_PROPERTY(QString profile READ profile NOTIFY profilesChanged)
    Q_PROPERTY(QString profileName READ profileName NOTIFY profilesChanged)
    [[nodiscard]] QVariantList profiles() const;
    [[nodiscard]] QString profile() const { return profile_; }
    [[nodiscard]] QString profileName() const;
    /// Use another one. The scene collection stays as it is.
    Q_INVOKABLE bool switchProfile(const QString& id);
    /// Make one and use it, with the destinations there are now or with none.
    Q_INVOKABLE bool createProfile(const QString& name, bool copy);
    Q_INVOKABLE bool renameProfile(const QString& name);
    /// Remove the one in use, for another. The last one stays.
    Q_INVOKABLE bool removeProfile();
    /// Open the project's own directory in the desktop's file manager.
    ///
    /// The Maya-style tree -- Recordings, Exports, Graphics and the rest -- is a place the
    /// operator works in by hand as well as through this shell, so it needs a way out to it.
    Q_INVOKABLE bool showProjectFolder();

    // ---- projects ---------------------------------------------------------------------
    //
    // A project is not a scene collection. It is the directory the work lives in: the
    // collections, the timelines cut in them, the graphics authored for them, the recordings
    // made, the media cached and the settings in force. Creating one makes that tree;
    // opening one points the collection catalogue, the media cache and the sub-document
    // workbench at it.

    /// Make a project directory at `path` and open it, on a global collection or a blank one of its
    /// own, with a profile or the one in use.
    Q_INVOKABLE bool createProject(const QString& path, const QString& name,
                                   const QString& collection = {}, const QString& profile = {});
    /// Open an existing project directory.
    Q_INVOKABLE bool openProject(const QString& path);
    /// Open the project's own folder in the desktop's file manager.
    Q_INVOKABLE bool showOpenProjectFolder();
    /// Open the last one used, unless Preferences says not to.
    void reopenLastProject();
    /// Whether the window waits for a project. Set by the program, and not by its checks, most of
    /// which work on a bare collection.
    void requireProject(bool required);
    Q_PROPERTY(bool needsProject READ needsProject NOTIFY projectChanged)
    [[nodiscard]] bool needsProject() const { return project_required_ && !hasProject(); }
    /// Forget a project in the recent list. The directory is not touched.
    Q_INVOKABLE void forgetProject(const QString& path);

    [[nodiscard]] QString openProjectName() const;
    [[nodiscard]] QString openProjectPath() const;
    [[nodiscard]] bool hasProject() const;
    [[nodiscard]] QVariantList recentProjects() const;
    /// Point the collection catalogue at this project's Collections folder.
    void useCollectionRoot(std::filesystem::path root);
    /// Record which collection is open in the project's manifest.
    /// ... and which profile. One that is not on this computer stays named, for the computer it is
    /// on, until another is `chosen`.
    void noteOpenCollection(bool chosen = false);


    // ---- for other C++ bridges, deliberately not Q_INVOKABLE -------------------------------
    //
    // Reachable from C++ so that Shortcuts can resolve an action against the real project and
    // hand back the command it produced; not reachable from QML, which must keep going through
    // the typed invokables above. A const reference either way: nothing outside the session
    // holds a mutable Project.

    [[nodiscard]] const ldoc::Project& projectForBindings() const;
    /// The open project's directory, or empty for one never saved.
    ///
    /// Distinct from `projectPath`, which is for display and says "(unsaved)". This is the
    /// path the sub-document workspaces write their files into, so it has to be a real path
    /// or nothing at all.
    [[nodiscard]] QString projectDirectory() const;
    void runCommand(const ldoc::Command& command);
    std::expected<std::string, std::string> remoteCommand(const ldoc::Command& command);
    /// Rebuilds the row models without the project having changed. For `AssetCache`: a prepared
    /// file appearing or going stale changes what a Sources row's indicator should say, and
    /// nothing in the document moved to make the usual rebuild happen.
    void refreshRows();

signals:
  void filtersRequested(const QString& owner);
  void collectionsChanged();
  void collectionCopyChanged();
  /// The copy is there, or was not made when `path` is empty.
  void collectionCopied(const QString& path);
  /// {path, own, media, mediaSize, missing, pages}
  void collectionMeasured(const QVariantMap& found);
  void profilesChanged();
  /// A project was created, opened, or its recent list changed.
  void projectChanged();
  void encoderPresetsChanged();
  void encodersChanged();
  void changed();
  /// With every `changed`, and when a media file turns out to be missing or back.
  void problemsChanged();
  void selectionChanged();
  /// The shell is now working on a different canvas.
  void canvasChanged();
  /// Something to say in the status bar: a refused command, a failed save, a recovered journal.
  void notice(const QString& text);
  void outputKeySaveFinished(const QString& outputId, bool saved);
  /// A different project is now open, with its directory, or empty for one never saved.
  ///
  /// A signal rather than a call into the workspaces that need it: the Media, Edit and
  /// Graphics singletons each keep their own state against a project, and `Document` has no
  /// business knowing they exist.
  void projectOpened(const QString& directory);
  /// About to save the project: workspaces flush their own documents (timelines, graphics).
  void saving();
  /// The sources list should start renaming this node.
  void renameRequested(const QString& nodeId);

private:
    struct MediaFile {
        bool present = true;
        QDeadlineTimer good;
    };
    mutable std::map<std::string, MediaFile> media_files_;
    mutable std::set<std::string> media_wanted_;
    mutable bool looking_for_media_ = false;

    struct ProblemLine {
        QString text;
        QString key;
        bool hidden = false;
    };
    [[nodiscard]] std::vector<ProblemLine> problemLines() const;
    /// Problems hidden until the restart. The ones hidden for good are in the preferences.
    std::set<QString> hidden_for_now_;

    void rebuild();
    void initCollections();

    /// The open project's directory and name. Empty when the shell was started on a
    /// bare collection rather than inside a project, which older setups still are.
    QString project_dir_;
    QString project_name_;
    bool project_required_ = false;
    bool rememberCollection();
    bool saveCurrentCollection();
    /// The same, but nothing for the blank one there is before a project is opened.
    bool leaveCollection();
    [[nodiscard]] ldoc::Project withoutEncoders(ldoc::Project project) const;
    /// Where a new one goes. Nothing, with a notice, when it cannot.
    std::optional<std::filesystem::path> newCollectionPath(const QString& name, const QString& folder);
    /// What is in one, open or not. Nothing, with a notice, when it cannot be read.
    std::optional<ldoc::Project> readCollection(const QString& path);
    /// Whether a collection is in the open project's folder.
    [[nodiscard]] bool inProject(const std::filesystem::path& path) const;
    void installSession(std::unique_ptr<lsession::Session> session);

    void loadProfiles();
    bool writeProfiles();
    void storeProfile(const QString& id, const QJsonObject& entry);
    [[nodiscard]] bool hasProfile(const QString& id) const;
    /// `except` may keep the name it has.
    bool validProfileName(const QString& name, const QString& except);
    /// Whether profiles can be changed now. Says why when not.
    bool profilesReady();
    QString profileFor(const ldoc::Project& project, const QString& wanted);
    void chooseProfile(const ldoc::Project& project);
    bool keepOwnEncoders(const lsession::Session& session, bool taken);
    [[nodiscard]] QString flowPath() const;
    void loadFlow();
    /// The one a new project in `path` starts with.
    void startFlow(const QString& path);
    bool writeFlow();
    /// Whether the project's encoders and the profile's destinations go into a collection. Into any,
    /// once there is a project.
    [[nodiscard]] bool ownsCollection(const std::filesystem::path& path) const;
    /// What the project calls it in `collections`: its own by folder name, so that the project can be
    /// moved, and a global one by where it is.
    [[nodiscard]] QString flowKey(const QString& path) const;
    /// Take the open collection's encoders and destinations back into the project and the profile.
    void keepFlow();
    /// Put the project's encoders and the profile's destinations into a collection.
    void applyFlow(lsession::Session& session);
    /// Whether another profile names this key too.
    [[nodiscard]] bool credentialShared(const QString& ref) const;
    /// The file: `profiles` by id, `active`, and `held` and `project`, what it was last put into.
    QJsonObject profiles_;
    QString profiles_error_;
    QString profile_;
    /// What a project that is being opened names, until its collection is.
    std::optional<QString> profile_named_;
    /// The project's: `encoders`, `folder` (where the project was), `profile`, `destinations` (what
    /// each profile's are connected to), `collections` (which canvases its encoders get in each),
    /// `arranged`, and `fresh` while a new project's are still the ones it started with.
    QJsonObject flow_;
    QString flow_error_;
    /// The collection that has them in it now.
    QString flow_held_;
    QVariantList collection_items_;
    QString collection_report_;
    QString collection_catalog_error_;

    void run(const ldoc::Command& command);
    [[nodiscard]] const ldoc::Scene* current_scene() const;
    [[nodiscard]] const ldoc::Scene* scene_of_canvas(const QString& canvasId) const;
    /// `canvasId`, or the first canvas's id when it is empty.
    [[nodiscard]] QString canvas_key(const QString& canvasId) const;
    [[nodiscard]] const ldoc::Node* current_node() const;
    /// The selection, when a transform edit is allowed. A locked node is refused out loud.
    bool prepare_transform(const ldoc::Scene*& scene, const ldoc::Node*& node);
    QVariantMap placed_rect(const ldoc::Scene& scene, const ldoc::Canvas& canvas,
                            const ldoc::Node& node) const;
    /// The pixel size of the surface the selection is positioned against -- the canvas, or a
    /// containing group's surface. The document stores position and box as fractions of it
    /// (ADR-0070); this is what the shell multiplies and divides by to keep showing pixels.
    [[nodiscard]] ldoc::Vec2 current_node_space() const;
    /// The canvas the shell is currently working against. One canvas until Phase 2 gives the UI
    /// a way to choose; taking the first is honest rather than pretending otherwise.
    [[nodiscard]] const ldoc::Canvas* current_canvas() const;

    /// Read-modify-write helpers. SetBus and SetNodeAudio carry a whole value rather than a
    /// delta, so every edit has to start from the current one; doing it in one place is what
    /// stops a setter that forgot a field from quietly resetting it.
    void edit_bus(const QString& id, const std::function<void(ldoc::Bus&)>& change,
                  std::string_view gesture = {});
    void edit_selected_audio(const std::function<void(ldoc::AudioRouting&)>& change);
    /// The node-keyed form the selection one is written in terms of. `gesture` collapses a
    /// fader drag into one undo step, exactly as the bus faders do.
    void edit_node_audio(const QString& sceneId, const QString& nodeId,
                         const std::function<void(ldoc::AudioRouting&)>& change,
                         std::string_view gesture = {});
    /// One entry for the add dialog's grid, built the same way wherever it is listed from.
    [[nodiscard]] QVariantMap source_tile(const ldoc::Source& src) const;

    void edit_deck(const QString& id, const std::function<void(ldoc::Deck&)>& change);
    void edit_output(const QString& id, const std::function<void(ldoc::Output&)>& change);
    void edit_encode(const QString& id, const std::function<void(ldoc::Encode&)>& change);
    void edit_audio_encode(const QString& id,
                           const std::function<void(ldoc::AudioEncode&)>& change,
                           std::string_view gesture = {});
    static std::optional<ldoc::ParamValue> encoderExtraValue(
        const QString& key, const QVariant& value);
    void edit_canvas(const QString& id, const std::function<void(ldoc::Canvas&)>& change);

    Connectors connectors_{this};
    std::unique_ptr<lsession::Session> session_;
    /// One per canvas, keyed by id, created on demand and owned by this object. Kept after a
    /// canvas goes rather than deleted: a panel can outlive its canvas by a frame, and an
    /// empty model is a better thing for it to be bound to than a dangling pointer.
    std::map<QString, SceneModel*> scenes_by_canvas_;
    std::map<QString, NodeModel*> nodes_by_canvas_;
    SceneModel favourites_;
    SourceModel sources_;
    /// What was copied, if anything: exactly one of these holds a value.
    /// What was copied. A list because the selection is one: copying three and pasting gives
    /// three. One copied node is a list of one rather than a separate case.
    std::vector<ldoc::Node> copied_nodes_;
    std::optional<ldoc::Scene> copied_scene_;
    /// A transform copied on its own, separate from a copied node (the menu's Copy Transform).
    std::optional<ldoc::Transform> copied_transform_;

    BusModel buses_;
    MixerStripModel mixer_strips_;
    DeckModel decks_;
    OutputModel outputs_;
    CanvasModel canvases_;
    EncodeModel encodes_;
    AudioEncodeModel audio_encodes_;

    /// Per canvas: each canvas's panels keep their own place in their own scene list.
    std::map<QString, QString> selected_scene_;
    QString selected_node_;
    /// The rest of the selection, never including `selected_node_`. Kept apart so that every
    /// existing reader of `selectedNode` keeps working unchanged: one click is still one node
    /// (ADR-0037).
    QStringList also_selected_;
    /// Where a shift-click measures from: the last node picked without shift.
    QString selection_anchor_;
    // Session-only presentation state; source visibility and saved scene data stay intact.
    QStringList collapsed_groups_;
    /// Empty means "the first canvas". Resolved on every read rather than stored as an id, so
    /// that removing the current canvas cannot leave the shell pointing at nothing.
    QString current_canvas_;
    QTimer autosave_;
    QTimer countdown_actions_;
    bool live_ = false;
    bool save_when_idle_ = false;
    void saveInBackground();

    QVariantMap collection_copy_;
    std::jthread copying_; ///< Last, so that it has ended before anything it tells is gone.
};

} // namespace munkicast::ui
