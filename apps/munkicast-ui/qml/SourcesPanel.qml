// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// What is in the selected scene: its sources, flattened with indentation.
///
/// Anything that can go into a scene is a source -- a capture card, a webcam, a browser, a flat
/// colour. They differ by *type*, not by kind, and there is no second word for any of them.
///
/// Each row is a *source node* -- a source placed in this scene -- or a group of them. Which of
/// the two "source" things is which is explained once, in `ldoc/node.hpp` at `SourceData`, where
/// the types meet. Here it is enough that `Document.nodes` feeds the list while
/// `Document.sources` feeds the "existing" half of the add menu -- the first is this scene, the
/// second is the project.
///
/// The top row is the front-most source, matching `roots[0]` in the document (ADR-0021).
/// Reversing it for display would mean every other piece of UI reverses it too, and one of them
/// eventually forgets.
Item {
    id: panel

    /// Which canvas's selected scene this tree belongs to. Empty means the first canvas --
    /// the plain "sources" panel id. Titled "Sources: Vertical" in the tab, so two canvases
    /// can be worked on side by side rather than one at a time (ADR-0027).
    property string canvasId: ""
    // Each canvas keeps its own scene selection. Looking at an empty secondary canvas must
    // not hide Main's sources or disable Main's Add button. Selection and document changes
    // both invalidate the lookup; opening a collection can replace every canvas ID.
    property string selectedScene: ""
    function refreshSelection() { selectedScene = Document.selectedSceneOn(panel.canvasId); }
    Component.onCompleted: refreshSelection()
    onCanvasIdChanged: refreshSelection()
    Connections {
        target: Document
        function onChanged() { panel.refreshSelection(); }
        function onSelectionChanged() {
            panel.refreshSelection();
            panel.refreshPreview();
        }
    }

    /// Make this panel's canvas the one the shell is working on, before doing something to
    /// it. The node commands act on "the selected node of the current canvas's scene", so a
    /// second Sources panel has to say which canvas it means before it adds or moves
    /// anything -- otherwise the + on "Sources: Vertical" would quietly build Main's scene.
    function use() {
        Document.selectCanvas(panel.canvasId);
    }

    objectName: "sourcesPanel"

    /// Canvas key of the hidden canvas the renderer draws the selected node into, or empty.
    /// One slot per panel instance, so "Sources: Vertical" previewing its own selection does
    /// not take the key out from under Main's panel. Released when the panel goes away, or the
    /// renderer would keep compositing a preview nobody is looking at.
    property string previewKey: ""
    readonly property string previewSlot: "sources:" + panel.canvasId
    function refreshPreview() {
        panel.previewKey = Preview.setPreviewTarget(panel.previewSlot,
                                                    panel.visible ? Document.selectedNode : "");
    }
    onVisibleChanged: panel.refreshPreview()
    Component.onDestruction: Preview.setPreviewTarget(panel.previewSlot, "")

    /// The add menu is open. Closed by picking something, or by the + again.
    property bool adding: false

    /// The node whose name is being typed over, or empty. Held here rather than in the row so
    /// that something outside the row -- F2 -- can start a rename, and so that two rows cannot
    /// both be in edit at once.
    property string renaming: ""

    /// Dragging a row, the way a layers panel does (ADR-0038). `dragNode` is what was picked
    /// up, `dropTarget` and `dropZone` are where it would land -- "above", "below" or "into".
    /// Held here rather than in the row, because the row under the pointer is not the row that
    /// was pressed.
    property string dragNode: ""
    property string dropTarget: ""
    property string dropZone: ""
    readonly property bool dragging: panel.dragNode !== ""

    /// Open a source's settings. Takes the source id rather than the node's, because that is
    /// what is being configured: one camera in six scenes has one set of settings, and editing
    /// it from any of the six is editing the same thing.
    function configure(sourceId) {
        if (sourceId !== "")
            settingsDialog.open(sourceId);
    }

    // Renaming has to stay reachable now that double-click opens the settings instead. F2 is
    // where every file manager and every NLE put it, and it acts on the selected row wherever
    // the pointer is.
    Shortcut {
        sequence: "F2"
        enabled: Document.selectedNode !== ""
        onActivated: panel.renaming = Document.selectedNode
    }

    // The canvas menu has no row to type into. It asks, and the list does the rename.
    Connections {
        target: Document
        function onRenameRequested(nodeId) {
            panel.renaming = nodeId;
        }
    }

    Text {
        anchors.centerIn: parent
        visible: panel.selectedScene === ""
        text: qsTr("No scene selected")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    /// Which row the pointer is over, and which third of it -- the three zones a layers panel
    /// has: above, into, below. A row that is not a group has no middle third, because there
    /// is nothing to go inside; its whole height splits in two (ADR-0038).
    /// Rows are not all one height: one naming its source is taller than one that does not.
    /// Both the row index and the zone come from the view's own geometry, because assuming a
    /// fixed height drifted further down the list with every tall row, landing drops and the
    /// line inside the wrong row.
    function updateDrop(yInList) {
        const y = yInList + list.contentY;
        const at = list.indexAt(1, y);
        if (at < 0 || at >= list.count) {
            panel.dropTarget = "";
            return;
        }
        const hit = Document.nodeAtRow(at);
        if (hit.id === undefined) {
            panel.dropTarget = "";
            return;
        }
        const target = hit.id;
        const isGroup = hit.isGroup;
        const item = list.itemAtIndex(at);
        const height = item ? item.height : 26;
        const within = y - (item ? item.y : at * 26);
        let zone;
        if (isGroup)
            zone = within < height * 0.27 ? "above" : within > height * 0.73 ? "below" : "into";
        else
            zone = within < height / 2 ? "above" : "below";

        if (!Document.canDropAt(target, zone)) {
            panel.dropTarget = "";
            return;
        }
        panel.dropTarget = target;
        panel.dropZone = zone;
    }

    function endDrag() {
        panel.dragNode = "";
        panel.dropTarget = "";
        panel.dropZone = "";
    }

    Rectangle {
        anchors.fill: list
        visible: list.activeFocus
        color: "transparent"
        border.width: 1
        border.color: Theme.c.accent
        z: 10
    }

    ListView {
        id: list

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: footer.top
        clip: true
        visible: panel.selectedScene !== ""
        // Keep revision in the expression's result: an unused dependency read can disappear
        // during QML compilation. Within one collection the returned model stays identical.
        model: Document.revision >= 0 ? Document.nodesFor(panel.canvasId) : null
        boundsBehavior: Flickable.StopAtBounds
        // Nothing here scrolls by being dragged (ADR-0039). The wheel has to come back,
        // because Flickable drops it along with the drag.
        interactive: false

        NoDragScroll {}

        // Keyboard: Up/Down move the selection, Enter opens settings, Space toggles
        // visibility, Left/Right collapse/expand a group, F2 renames (shortcut above).
        activeFocusOnTab: true
        Accessible.role: Accessible.List
        Accessible.name: qsTr("Sources")
        function rowAt(i) { return list.itemAtIndex(i); }
        function selectedRow() {
            for (let i = 0; i < list.count; ++i) {
                const r = list.rowAt(i);
                if (r && r.nodeId === Document.selectedNode)
                    return i;
            }
            return -1;
        }
        Keys.onPressed: event => {
            const at = list.selectedRow();
            const row = at >= 0 ? list.rowAt(at) : null;
            if (event.key === Qt.Key_Up || event.key === Qt.Key_Down) {
                const next = Math.max(0, Math.min(list.count - 1,
                    at < 0 ? 0 : at + (event.key === Qt.Key_Down ? 1 : -1)));
                list.positionViewAtIndex(next, ListView.Contain);
                const r = list.rowAt(next);
                if (r)
                    Document.selectNodeOn(panel.canvasId, r.nodeId);
            } else if (row && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)) {
                panel.configure(row.sourceId);
            } else if (row && event.key === Qt.Key_Space) {
                Document.setNodeVisible(row.nodeId, !row.nodeVisible);
            } else if (row && row.isGroup && (event.key === Qt.Key_Left || event.key === Qt.Key_Right)
                       && row.expanded === (event.key === Qt.Key_Left)) {
                Document.toggleGroupExpanded(panel.canvasId, row.nodeId);
            } else {
                return;
            }
            event.accepted = true;
        }

        delegate: Rectangle {
            id: row

            objectName: "sourceRow"

            required property int index
            required property string nodeId
            required property string name
            required property string kind
            required property string sourceType
            required property string sourceName
            required property string sourceId
            required property int depth
            required property bool nodeVisible
            required property bool locked
            required property bool expanded
            required property bool isGroup
            required property int effectCount
            // Declared like every other role: this delegate is `ComponentBehavior: Bound`, so
            // a role that is not a required property of the row is simply undefined inside it
            // -- which read as "every indicator is grey" rather than as an error.
            required property bool cacheable
            required property bool cacheUsed
            required property string cacheState

            readonly property bool selected: Document.selectedNode === row.nodeId
            /// Selected, but not the one panels are following. Drawn a shade down from the
            /// leader so a range reads as a range and it is still obvious which node the
            /// Properties panel would be showing if one were (ADR-0037).
            readonly property bool alsoSelected: !row.selected &&
                                                 Document.selectedNodes.indexOf(row.nodeId) >= 0
            readonly property bool editing: panel.renaming === row.nodeId

            width: ListView.view.width
            height: row.sourceName !== "" ? 36 : 26
            readonly property bool dropInto: panel.dropTarget === row.nodeId &&
                                             panel.dropZone === "into"

            color: row.dropInto ? Theme.c.accent
                 : row.selected ? Theme.c.accent
                 : row.alsoSelected ? Theme.c.panelHeaderActive
                 : mouse.containsMouse ? Theme.c.panelHeaderActive
                 : "transparent"
            // A group about to receive the drop is outlined rather than only tinted, so
            // "inside this" cannot be mistaken for "selected".
            border.width: row.dropInto ? 1 : 0
            border.color: Theme.c.text

            // The box's own surface, inset at the bottom so neighbouring rows are separated
            // by a visible gap and the drop line lands on an edge, never through a name.
            // Skipped when the row is coloured, which already shows where it begins and ends.
            Rectangle {
                anchors.fill: parent
                anchors.bottomMargin: 1
                visible: row.color.toString() === "#00000000" && !row.dropInto
                color: Theme.c.panelHeader
                radius: 3
                z: -1
            }
            // The rows being carried fade, which is what says they are in flight rather than
            // still where they were.
            opacity: panel.dragging && Document.selectedNodes.indexOf(row.nodeId) >= 0 ? 0.4
                   : row.alsoSelected ? 0.85
                   : 1.0

            MouseArea {
                id: mouse

                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.LeftButton | Qt.RightButton

                /// Where the press landed, so a drag can start only after the pointer has
                /// actually moved. Without that every click would begin a drag and the panel
                /// would feel like it was catching on things.
                property real pressY: -1
                property real pressX: -1
                property bool moved: false

                onPressed: (ev) => {
                    mouse.pressX = ev.x;
                    mouse.pressY = ev.y;
                    mouse.moved = false;
                    if (ev.button === Qt.LeftButton &&
                        ((ev.modifiers & (Qt.ControlModifier | Qt.ShiftModifier)) !== 0 ||
                         Document.selectedNodes.indexOf(row.nodeId) < 0)) {
                        Document.selectNodeExtended(panel.canvasId, row.nodeId,
                                                    (ev.modifiers & Qt.ControlModifier) !== 0,
                                                    (ev.modifiers & Qt.ShiftModifier) !== 0);
                    }
                }

                onPositionChanged: (ev) => {
                    if (ev.buttons !== Qt.LeftButton || mouse.pressY < 0)
                        return;
                    if (!panel.dragging) {
                        // Use the platform threshold so a shaky Shift-click stays a click.
                        if (Math.abs(ev.y - mouse.pressY) < Qt.styleHints.startDragDistance &&
                            Math.abs(ev.x - mouse.pressX) < Qt.styleHints.startDragDistance)
                            return;
                        // Dragging something outside the selection takes just that one, which
                        // is what a layers panel does -- the selection is not a cargo net.
                        if (Document.selectedNodes.indexOf(row.nodeId) < 0)
                            Document.selectNodeOn(panel.canvasId, row.nodeId);
                        mouse.moved = true;
                        panel.dragNode = row.nodeId;
                    }
                    panel.updateDrop(mapToItem(list, ev.x, ev.y).y);
                }

                onReleased: {
                    mouse.pressY = -1;
                    if (!panel.dragging)
                        return;
                    if (panel.dropTarget !== "")
                        Document.dropSelectedAt(panel.dropTarget, panel.dropZone);
                    panel.endDrag();
                }

                onCanceled: {
                    mouse.pressY = -1;
                    panel.endDrag();
                }

                onClicked: (ev) => {
                    // Ctrl toggles one, Shift takes the run between the anchor and here --
                    // what every other list does. A right-click never changes the selection
                    // when it lands on something already in it, so the menu can act on all
                    // of them (ADR-0037).
                    if (mouse.moved)
                        return;
                    if (ev.button === Qt.RightButton) {
                        if (Document.selectedNodes.indexOf(row.nodeId) < 0)
                            Document.selectNodeOn(panel.canvasId, row.nodeId);
                    } else if ((ev.modifiers & (Qt.ControlModifier | Qt.ShiftModifier)) === 0) {
                        Document.selectNodeOn(panel.canvasId, row.nodeId);
                    }
                    if (ev.button !== Qt.RightButton)
                        return;
                    const at = mapToItem(nodeMenu, ev.x, ev.y);
                    const rows = [{
                        text: Document.selectedNodes.length > 1
                              ? qsTr("Copy %1 sources").arg(Document.selectedNodes.length)
                              : qsTr("Copy"),
                        checked: false,
                        action: () => Document.copySelectedNodes()
                    }];
                    rows.push(transformMenu.menu());
                    if (row.cacheable) {
                        const paths = Document.sourceAssetPaths(row.sourceId);
                        rows.push({
                            text: qsTr("Create / rebuild cache"),
                            enabled: !AssetCache.building && paths.length > 0,
                            action: () => AssetCache.build(true, paths)
                        });
                    }
                    // Rename, which was double-click and F2 only. A right-click is where
                    // people look for it.
                    // Delete, where a right-click menu is expected to have it, and acting
                    // on the whole selection like the footer's button.
                    rows.push({
                        text: Document.selectedNodes.length > 1
                              ? qsTr("Remove %1 sources").arg(Document.selectedNodes.length)
                              : qsTr("Remove from scene"),
                        checked: false,
                        action: () => Document.removeSelectedNodes()
                    });
                    if (Document.selectedNodes.length <= 1) {
                        const filterTarget = row.nodeId;
                        rows.push({text: qsTr("Filters"), checked: false,
                                   action: () => Document.showFilters(filterTarget)});
                        rows.push({
                            text: qsTr("Rename"),
                            checked: false,
                            action: () => {
                                panel.renaming = row.nodeId;
                            }
                        });
                    }
                    // Moving into a group is a drag now, not a menu of every group in the
                    // scene -- that list grows with the project and the gesture people reach
                    // for is the drag (ADR-0038). Out of a group stays, because there is
                    // nothing above the top level to drop onto.
                    if (Document.parentOfNode(row.nodeId) !== "") {
                        rows.push({
                            text: qsTr("Move out of group"),
                            checked: false,
                            action: () => Document.moveSelectedIntoGroup("")
                        });
                    }
                    // Taking a group apart, beside the gesture that makes one.
                    if (row.isGroup) {
                        rows.push({
                            text: qsTr("Ungroup"),
                            checked: false,
                            action: () => Document.ungroupNode(row.nodeId)
                        });
                    }
                    // Only with something to group. One node in a group of its own is a
                    // legitimate thing to want, so this appears for one as well as for six.
                    if (Document.selectedNodes.length > 0) {
                        rows.push({
                            text: Document.selectedNodes.length > 1
                                  ? qsTr("Group %1 sources").arg(
                                        Document.selectedNodes.length)
                                  : qsTr("Group"),
                            checked: false,
                            action: () => Document.groupSelectedNodes()
                        });
                    }
                    // Pasting a source into a scene cannot miss the canvas in a way worth
                    // warning about the way a whole scene can -- it is one thing and the
                    // operator can see where it landed -- so this goes straight through.
                    if (Document.pasteDescription() !== "") {
                        rows.push({
                            text: Document.pasteDescription(),
                            checked: false,
                            action: () => Document.paste()
                        });
                    }
                    nodeMenu.popup(at.x, at.y, rows);
                }
                // Double-click opens the settings for what the row is bound to, which is what
                // OBS does and what the operator asked for. A group, or a source node bound to
                // nothing, has no settings to open -- so there it still starts a rename, which
                // is the only thing a double-click could usefully mean on one.
                onDoubleClicked: (ev) => {
                    if ((ev.modifiers & (Qt.ControlModifier | Qt.ShiftModifier)) !== 0) {
                        ev.accepted = false;
                        return;
                    }
                    Document.selectNodeOn(panel.canvasId, row.nodeId);
                    if (row.sourceId !== "")
                        panel.configure(row.sourceId);
                    else
                        panel.renaming = row.nodeId;
                }
            }

            ToolButton {
                id: groupToggle
                objectName: "sourceGroupToggle"
                visible: row.isGroup
                x: 4 + row.depth * 20
                anchors.verticalCenter: parent.verticalCenter
                width: 18
                height: 18
                label: row.expanded ? "▾" : "▸"
                tip: row.expanded ? qsTr("Collapse group") : qsTr("Expand group")
                Accessible.description: row.expanded ? qsTr("Expanded group") : qsTr("Collapsed group")
                // Qt 6.8 exposes the action/name; newer Qt also exposes expansion state.
                Binding {
                    target: "expandable" in groupToggle.Accessible ? groupToggle.Accessible : null
                    property: "expandable"
                    value: true
                }
                Binding {
                    target: "expanded" in groupToggle.Accessible ? groupToggle.Accessible : null
                    property: "expanded"
                    value: row.expanded
                }
                onClicked: Document.toggleGroupExpanded(panel.canvasId, row.nodeId)
            }

            // Visibility, first and widest, because it is the control that gets used constantly.
            Rectangle {
                id: eye

                x: 24 + row.depth * 20
                anchors.verticalCenter: parent.verticalCenter
                width: 18
                height: 18
                radius: 2
                color: eyeMouse.containsMouse ? Qt.rgba(Theme.c.window.r, Theme.c.window.g,
                                                        Theme.c.window.b, 0.35)
                                              : "transparent"

                Text {
                    anchors.centerIn: parent
                    text: row.nodeVisible ? "◉" : "○"
                    font.pixelSize: 12
                    color: row.selected ? Theme.c.window
                         : row.nodeVisible ? Theme.c.text
                         : Theme.c.textMuted
                }

                MouseArea {
                    id: eyeMouse

                    anchors.fill: parent
                    hoverEnabled: true
                        onClicked: {
                        panel.use();
                        Document.setNodeVisible(row.nodeId, !row.nodeVisible);
                    }
                }
            }

            // A picture of the row's own source, so a scene of six camera angles can be told
            // apart without clicking each one. Only the selected row is live: each live preview
            // costs the renderer one composite per tick, and a panel of them would cost as much
            // as the programme itself. The rest keep the last frame they were given.
            Rectangle {
                id: shot

                visible: row.sourceName !== "" && !row.isGroup
                x: eye.x + eye.width + 6
                anchors.verticalCenter: parent.verticalCenter
                width: visible ? 44 : 0
                height: 26
                color: Theme.c.panelHeader
                radius: 2

                readonly property string key: row.selected ? panel.previewKey : ""

                Image {
                    objectName: "sourceThumb"
                    anchors.fill: parent
                    anchors.margins: 1
                    fillMode: Image.PreserveAspectFit
                    // The provider hands back an image it already holds, so an asynchronous
                    // reload would only add a frame of blank.
                    asynchronous: false
                    cache: false
                    source: shot.key !== "" && Preview.hasFrame(shot.key)
                            ? "image://program/" + shot.key + "/" + Preview.generation : ""
                }
            }

            Column {
                anchors.left: shot.visible ? shot.right : eye.right
                anchors.leftMargin: 6
                anchors.right: badges.left
                anchors.rightMargin: 4
                anchors.verticalCenter: parent.verticalCenter
                spacing: 0

                Text {
                    width: parent.width
                    visible: !row.editing
                    objectName: "sourcePrimaryLabel"
                    text: row.name
                    font.pixelSize: 12
                    font.weight: row.isGroup ? Font.DemiBold : Font.Normal
                    color: row.selected ? Theme.c.window
                         : row.nodeVisible ? Theme.c.text
                         : Theme.c.textMuted
                    elide: Text.ElideRight
                }

                Text {
                    width: parent.width
                    visible: !row.editing && row.sourceName !== ""
                    objectName: "sourceTypeLabel"
                    text: row.sourceType
                    font.pixelSize: 9
                    color: row.selected ? Theme.c.window : Theme.c.textMuted
                    opacity: 0.75
                    elide: Text.ElideRight
                }
            }

            TextInput {
                id: rename

                anchors.left: eye.right
                anchors.leftMargin: 6
                anchors.right: badges.left
                anchors.verticalCenter: parent.verticalCenter
                visible: row.editing
                font.pixelSize: 12
                color: row.selected ? Theme.c.window : Theme.c.text
                selectionColor: Theme.c.accent
                selectByMouse: true

                onVisibleChanged: {
                    if (visible) {
                        text = row.name;
                        forceActiveFocus();
                        selectAll();
                    }
                }
                onAccepted: {
                    panel.renaming = "";
                    if (text !== row.name) {
                        if (row.sourceId !== "")
                            Document.renameSource(row.sourceId, text);
                        else
                            Document.renameNode(row.nodeId, text);
                    }
                }
                onActiveFocusChanged: {
                    if (!activeFocus && row.editing)
                        panel.renaming = "";
                }
                Keys.onEscapePressed: panel.renaming = ""
            }

            Row {
                id: badges

                anchors.right: parent.right
                anchors.rightMargin: 6
                anchors.verticalCenter: parent.verticalCenter
                spacing: 5

                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    visible: row.kind !== "source"
                    text: row.kind
                    font.pixelSize: 9
                    color: row.selected ? Theme.c.window : Theme.c.textMuted
                    opacity: 0.8
                }

                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    visible: row.effectCount > 0
                    text: qsTr("fx %1").arg(row.effectCount)
                    font.pixelSize: 9
                    color: row.selected ? Theme.c.window : Theme.c.accent
                }

                // Immediately left of the lock, as the operator asked. Only on rows whose
                // source is file-backed: a flat colour has nothing to prepare, and a grey box
                // on every row would be noise rather than information.
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    visible: row.cacheable
                    width: 34; height: 12
                    radius: 2
                    color: "transparent"
                    border.width: 1
                    border.color: row.selected ? Theme.c.window : cacheInk.colour

                    Text {
                        id: cacheInk

                        // Yellow is the operator's own #DCA70C rather than the theme's
                        // warning: a theme may put warning anywhere, and "valid but the
                        // original moved on" has to stay distinguishable from red at a glance.
                        readonly property color colour:
                              row.cacheState === "ok" ? Theme.c.good
                            : row.cacheState === "stale" ? "#DCA70C"
                            : row.cacheState === "error" ? Theme.c.error
                            : Theme.c.textMuted

                        anchors.centerIn: parent
                        text: qsTr("CACHE")
                        font.pixelSize: 7
                        color: row.selected ? Theme.c.window : cacheInk.colour
                        opacity: row.cacheState === "off" ? 0.45 : 1.0
                    }

                    MouseArea {
                        anchors.fill: parent
                        anchors.margins: -2
                        hoverEnabled: true
                        onClicked: {
                            if (row.sourceId === "")
                                return;
                            cacheState.open(row.sourceName,
                                            AssetCache.worstStateOf(
                                                Document.sourceAssetPaths(row.sourceId)));
                        }
                    }
                }

                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: row.locked ? "■" : "□"
                    font.pixelSize: 10
                    color: row.selected ? Theme.c.window
                         : row.locked ? Theme.c.warning
                         : Theme.c.textMuted
                    opacity: row.locked ? 1.0 : (lockMouse.containsMouse ? 0.9 : 0.35)

                    MouseArea {
                        id: lockMouse

                        anchors.fill: parent
                        anchors.margins: -4
                        hoverEnabled: true
                        onClicked: Document.setNodeLocked(row.nodeId, !row.locked)
                    }
                }
            }
        }
    }

    MouseArea {
        anchors.fill: list
        acceptedButtons: Qt.RightButton
        onPressed: ev => {
            // Let source rows keep their own context menu.
            if (list.indexAt(ev.x + list.contentX, ev.y + list.contentY) >= 0)
                ev.accepted = false;
        }
        onClicked: ev => {
            panel.use();
            const at = mapToItem(nodeMenu, ev.x, ev.y);
            nodeMenu.popup(at.x, at.y, [{
                text: Document.pasteDescription() || qsTr("Paste"),
                enabled: Document.selectedScene !== "" && Document.pasteDescription() !== "",
                action: () => {
                    panel.use();
                    Document.selectNode("");
                    Document.paste();
                }
            }]);
        }
    }

    // Choosing what to add is a browse, not a menu: ten types, each with its own set of
    // sources you already made. So it is the dialog in AddSourceDialog.qml.
    //
    // Parented to the window's content item, like ToolTipText, so it is not clipped by this
    // panel -- and still inside the one surface, so ADR-0015 holds and it cannot end up on
    // another monitor or behind the application.
    AddSourceDialog {
        id: addDialog

        objectName: "addSourceDialog"
        parent: panel.Window.contentItem
        onClosed: panel.adding = false
        onCreated: sourceId => panel.configure(sourceId)
    }

    /// Where the drop would land, drawn between rows the way a layers panel does. Only for
    /// above and below -- "into" is shown by outlining the group itself, because a line at
    /// the top of a group would be indistinguishable from "above it" (ADR-0038).
    Rectangle {
        objectName: "dropLine"
        parent: list
        visible: panel.dragging && panel.dropTarget !== "" && panel.dropZone !== "into"
        x: 0
        width: list.width
        height: 2
        color: Theme.c.accent
        z: 10
        y: {
            if (!visible)
                return 0;
            // Reads contentY so the line follows a scroll while the drag is held.
            const scrolled = list.contentY;
            const at = Document.rowOfNode(panel.dropTarget);
            if (at < 0)
                return 0;
            const item = list.itemAtIndex(at);
            if (!item)
                return 0;
            // On the row's own edge, so it reads as the gap between two boxes.
            return panel.dropZone === "below" ? item.y + item.height - scrolled - 1
                                             : item.y - scrolled - 1;
        }
    }

    TransformMenu { id: transformMenu }

    StripMenu {
        id: nodeMenu

        objectName: "nodeMenu"
        parent: panel.Window.contentItem
        z: 40
    }

    // The gear's panel, parented the same way and for the same reasons.
    SourceSettingsDialog {
        id: settingsDialog

        objectName: "sourceSettingsDialog"
        parent: panel.Window.contentItem
    }

    // Parented to the window, like the two above: an overlay clipped to a dock would be
    // unreadable in a narrow Sources panel. The build progress overlay is *not* here -- there
    // is one Sources panel per canvas, so it would be instantiated twice. It lives in Main.
    CacheStateDialog {
        id: cacheState

        objectName: "cacheStateDialog"
        parent: panel.Window.contentItem
        z: 10000
    }

    Rectangle {
        id: footer

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 26
        color: Theme.c.panelHeader

        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: 1
            color: Theme.c.border
        }

        Row {
            anchors.left: parent.left
            anchors.leftMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4

            ToolButton {
                objectName: "addSourceButton"
                label: "+"
                tip: qsTr("Add a source")
                enabled: panel.selectedScene !== ""
                onClicked: {
                    panel.use();
                    panel.adding = true;
                    addDialog.open();
                }
            }

            // Remove sits next to add, and the group button on the far side: the two that
            // create something are not what you want either side of the one that destroys.
            ToolButton {
                label: "−"
                tip: Document.selectedNodes.length > 1
                     ? qsTr("Remove %1 sources").arg(Document.selectedNodes.length)
                     : qsTr("Remove")
                enabled: Document.selectedNode !== ""
                onClicked: {
                        panel.use();
                        Document.removeSelectedNodes();
                    }
            }

            ToolButton {
                label: "▣"
                tip: qsTr("Add group")
                enabled: panel.selectedScene !== ""
                onClicked: {
                        panel.use();
                        Document.addGroup("");
                    }
            }

            // The gear, where OBS puts it: what the selected row is *bound to*, not the row.
            // Disabled on a group and on a source node bound to nothing, because neither has
            // anything to configure, and the tip says which it is rather than leaving a dead
            // button to be poked at.
            ToolButton {
                objectName: "sourceSettingsButton"
                label: "⚙"
                tip: Document.selectedNode === "" ? qsTr("Settings")
                   : Document.nodeProperties.sourceId === ""
                     ? qsTr("This has no source to configure")
                     : qsTr("Settings for %1").arg(Document.nodeProperties.name)
                enabled: Document.selectedNode !== "" &&
                         Document.nodeProperties.sourceId !== ""
                onClicked: panel.configure(Document.nodeProperties.sourceId)
            }
        }

        Row {
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4

            ToolButton {
                label: "▲"
                tip: qsTr("Move forward")
                enabled: Document.selectedNode !== ""
                onClicked: {
                        panel.use();
                        Document.moveNode(Document.selectedNode, -1);
                    }
            }

            ToolButton {
                label: "▼"
                tip: qsTr("Move back")
                enabled: Document.selectedNode !== ""
                onClicked: {
                        panel.use();
                        Document.moveNode(Document.selectedNode, 1);
                    }
            }
        }
    }
}
