// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Window
import MunkiCast

/// The media pool: the bins a project's media is organised into, and what is in them.
///
/// One pool on two pages, each a view of `Media`: the bin that is open, what is picked and what
/// is being searched for are the same on both.
///
/// Three kinds of bin. Clips, Recordings and Graphics are windows onto the project's folders of
/// those names. A bin the operator makes holds references to files wherever they are, and may
/// have others inside it. A smart bin holds whatever passes its rules, and a live bin whatever
/// the open scene collection plays.
Item {
    id: panel

    property string panelId: ""
    property bool withTimelines: false
    /// The page is about this panel: what is said about clips is shown and not just kept.
    property bool roomForMore: false

    readonly property var place: Media.openPlace
    readonly property string currentBin: Media.openBin
    readonly property bool inFolder: panel.currentBin !== ""
    onCurrentBinChanged: {
        if (clips.item && clips.item.positionViewAtBeginning)
            clips.item.positionViewAtBeginning();
    }
    readonly property bool searching: Media.filter !== "" || Media.filterRules.length > 0
    readonly property var settings: Preferences.editPage
    /// Tiles or rows. The grid reads faster for pictures, the list for names and lengths.
    readonly property bool grid: panel.settings["poolList:" + panel.panelId] !== true
    readonly property real tileSize: Number(panel.settings["poolTile:" + panel.panelId])
                                     || (panel.roomForMore ? 150 : 92)
    /// Narrow, the list of bins gives its room to what is in them.
    readonly property bool roomy: panel.width > 270
    /// The bins inside the one that is open.
    readonly property var inside: panel.searching ? []
        : Media.bins.filter(b => b.parent === Media.openBin)

    /// The panel in use, and the keyboard with it: a field that was being typed in, here or on
    /// another panel, is done with.
    function take() {
        Workspace.focusPanel(panel.panelId);
        panel.forceActiveFocus();
        Edit.poolTimeline = "";
    }

    function keep(what, value) { Preferences.setEditPage(what + ":" + panel.panelId, value); }

    Connections {
        target: Media
        enabled: panel.visible
        function onAsked(what) {
            if (what === "find")
                panel.find();
            else if (what === "new-bin")
                panel.makeBin(panel.place && panel.place.kind === "bin" ? Media.openBin : "", false);
            else if (what === "import")
                panel.bringMedia(Media.openBin);
            else if (what === "new-smart-bin")
                smart.open("");
            else if (what === "new-shared-bin")
                panel.makeBin("", true);
            else if (what === "add-folder")
                panel.bringFolder("");
            else if (what === "find-missing")
                panel.findMissing();
            else if (what === "rename" && Media.selectedItem.key)
                panel.renameClip(Media.selectedItem.key, Media.selectedItem.name);
        }
        function onCurrentChanged() {
            const row = Media.selected;
            if (row >= 0 && clips.item)
                clips.item.positionViewAtIndex(row, GridView.Contain);
        }
        function onFilterChanged() {
            if (clips.item && clips.item.positionViewAtBeginning)
                clips.item.positionViewAtBeginning();
        }
    }

    function find() {
        tools.searching = true;
        search.forceActiveFocus();
        search.selectAll();
    }

    function makeBin(parent, shared) {
        namer.title = shared ? qsTr("New Shared Bin") : qsTr("New Bin");
        namer.verb = qsTr("Create");
        namer.open("", name => {
            const made = Media.createBin(name, parent, shared);
            if (made === "")
                return false;
            Media.openBinById(made);
        });
    }

    function rename(id, name) {
        namer.title = qsTr("Rename Bin");
        namer.verb = qsTr("Rename");
        namer.open(name, to => Media.renameBin(id, to));
    }

    function renameClip(key, name) {
        namer.title = qsTr("Rename Clip");
        namer.verb = qsTr("Rename");
        namer.open(name, to => Media.renameClip(key, to));
    }

    function bringMedia(id) {
        const takes = id === "Clips" || id === "Recordings" || id === "Graphics"
                    || Media.bins.some(b => b.id === id);
        importer.open(takes ? id : "Clips");
    }

    function bringFolder(id) {
        const from = FileDialog.directory(qsTr("Add a Folder and Its Folders as Bins"), "");
        if (from)
            Media.addFolder(from, id);
    }

    // ---- carrying clips ---------------------------------------------------------------------

    /// The one drag in flight, driven by whichever row was pressed.
    ///
    /// A property rather than a component per row: Qt drags an item by moving it, so the
    /// thing dragged has to be a real item with somewhere to go.
    readonly property var poolDragState: QtObject {
        property string path: ""
        property string bin: ""
        property var keys: []
        property point from: Qt.point(0, 0)
        property bool active: false
        /// True from the moment a drag passes the threshold until the click that follows the
        /// release has been swallowed, so that a drag does not also open the file.
        property bool wasDrag: false

        function press(filePath, label, at, from, local, keys, bin) {
            poolDragState.path = filePath;
            poolDragState.keys = keys || [filePath];
            poolDragState.bin = bin || "";
            poolDragState.from = at;
            poolDragState.active = false;
            poolDragState.wasDrag = false;
            poolDrag.label = label;
            poolDrag.itemSize = Qt.size(from.width, from.height);
            poolDrag.grabbed = local;
        }

        function move(at) {
            if (poolDragState.path === "" && poolDragState.bin === "")
                return;
            if (!poolDragState.active) {
                const dx = at.x - poolDragState.from.x;
                const dy = at.y - poolDragState.from.y;
                if (dx * dx + dy * dy < 36)
                    return; // inside the threshold: still a click
                poolDragState.active = true;
                poolDragState.wasDrag = true;
                poolDrag.path = poolDragState.path;
                poolDrag.keys = poolDragState.keys;
                poolDrag.bin = poolDragState.bin;
                poolDrag.dragging = true;
            }
            // The ghost lives on the window, so it is not clipped to the pool.
            const p = panel.mapToItem(poolDrag.parent, at.x, at.y);
            poolDrag.x = p.x - poolDrag.grabbed.x;
            poolDrag.y = p.y - poolDrag.grabbed.y;
        }

        function release() {
            if (poolDragState.active) {
                poolDrag.Drag.drop();
                poolDrag.dragging = false;
                poolDragState.active = false;
            }
            poolDragState.path = "";
            poolDragState.bin = "";
        }
    }

    /// What was let go over a bin: clips of the pool's, a bin, files from the storage browser, or
    /// files from outside the application altogether.
    function dropped(drop, id) {
        const from = drop.source;
        if (from && from.objectName === "poolDragGhost") {
            if (from.bin !== "")
                Media.moveBin(from.bin, id);
            else
                Media.moveToBin(from.keys, id);
        } else if (from && from.objectName === "storageDragGhost") {
            Media.takeIn(from.keys, id);
        } else if (drop.hasUrls) {
            Media.takeIn(Media.localPaths(drop.urls), id);
        }
        drop.accept();
    }

    // ---- menus ------------------------------------------------------------------------------

    /// Open the pool's menu. `bin` is the one under the pointer, or null for empty space.
    function showMenu(from, ev, bin) {
        const at = from.mapToItem(poolMenu, ev.x, ev.y);
        const kind = !bin ? "" : bin.kind || (bin.system ? "system" : "bin");
        const own = kind === "bin";
        const rows = [
            {text: own ? qsTr("New Bin Inside…") : qsTr("New Bin…"), enabled: Media.hasProject,
             action: function() { panel.makeBin(own ? bin.id : "", false); }},
            {text: qsTr("New Smart Bin…"), enabled: Media.hasProject,
             action: function() { smart.open(""); }},
            {text: qsTr("New Shared Bin…"), enabled: Media.hasProject,
             action: function() { panel.makeBin("", true); }},
            {separator: true},
            {text: qsTr("Import Media…"),
             enabled: Media.hasProject,
             action: function() { panel.bringMedia(own || kind === "system" ? bin.id : Media.openBin); }},
            {text: qsTr("Add Folder as Bins…"), enabled: Media.hasProject,
             action: function() { panel.bringFolder(own ? bin.id : ""); }},
            {text: qsTr("Find Missing Media…"), enabled: Media.hasProject,
             action: function() { panel.findMissing(); }}
        ];
        if (own || kind === "smart") {
            rows.push({separator: true});
            if (kind === "smart")
                rows.push({text: qsTr("Edit Rules…"), action: function() { smart.open(bin.id); }});
            rows.push({text: qsTr("Rename “%1”…").arg(bin.name),
                       action: function() { panel.rename(bin.id, bin.name); }});
            rows.push({text: qsTr("Bin Colour"), children:
                [{text: qsTr("Clear Colour"), action: () => Media.setBinColor(bin.id, 0)},
                 {separator: true}].concat(swatches.palette(swatches.clipColors, 0,
                                                            c => Media.setBinColor(bin.id, c)))});
            if (own && bin.parent)
                rows.push({text: qsTr("Move to Top"),
                           action: function() { Media.moveBin(bin.id, ""); }});
            rows.push({text: qsTr("Remove “%1”").arg(bin.name),
                       action: function() { Media.removeBin(bin.id); }});
        } else if (bin && kind === "system") {
            rows.push({separator: true});
            // Said rather than silently left out: an operator who right-clicks Recordings and
            // finds no Rename should know it is deliberate.
            rows.push({text: qsTr("“%1” is one of the project's own folders").arg(bin.name),
                       enabled: false});
        }
        rows.push({separator: true});
        rows.push({text: qsTr("Undo in Media Pool"), enabled: Media.canUndo,
                   action: () => Media.undo()});
        rows.push({text: qsTr("Redo in Media Pool"), enabled: Media.canRedo,
                   action: () => Media.redo()});
        poolMenu.popup(at.x, at.y, rows);
    }

    /// What small copies are made as from now on. Ones there already are used until made again.
    function proxyRows() {
        const kind = (text, format) => ({text: text, checked: Media.proxyFormat === format,
                                         action: () => Media.proxyFormat = format});
        const size = (text, height) => ({text: text, checked: Media.proxyHeight === height,
                                         action: () => Media.proxyHeight = height});
        return [kind(qsTr("H.264 (smallest)"), "h264"),
                kind(qsTr("ProRes 422 Proxy (smoothest to edit)"), "prores"),
                {separator: true},
                size(qsTr("540 lines"), 540), size(qsTr("720 lines"), 720),
                size(qsTr("1080 lines"), 1080), size(qsTr("Full size"), 0)];
    }

    function findMissing() {
        const from = FileDialog.directory(qsTr("Look for Missing Media In"), "");
        if (from)
            Media.relinkFrom(from);
    }

    /// The menu of a clip, for everything that is picked with it.
    function fileMenu(item, ev, key) {
        const at = item.mapToItem(poolMenu, ev.x, ev.y);
        const keys = Media.pickedKeys();
        const many = keys.length > 1;
        const one = Media.selectedItem;
        const all = Media.picked;
        const hand = panel.place.kind === "bin";
        const add = how => () => Edit.placeClips(Media.pickedKeys(), how);
        const rows = [
            {text: qsTr("Open in Source Viewer"), enabled: !many, action: () => Edit.openSource(key)},
            {separator: true},
            {text: many ? qsTr("Insert Selected Clips to Timeline")
                        : qsTr("Insert Selected Clip to Timeline"),
             enabled: Edit.hasTimeline, action: add("insert")},
            {text: many ? qsTr("Append Selected Clips to Timeline")
                        : qsTr("Append Selected Clip to Timeline"),
             enabled: Edit.hasTimeline, action: add("append")},
            {text: qsTr("New Timeline From Selection…"), action: () => panel.timelineFrom()},
            {separator: true},
            {text: qsTr("Rating"), children: [5, 4, 3, 2, 1, 0].map(n => ({
                text: n === 0 ? qsTr("None") : "★".repeat(n), checked: all.rating === n,
                shortcut: Shortcuts.keyFor("media.rate-" + n), action: () => Media.rate(n)}))},
            {text: qsTr("Good Take"), checked: all.good === 1,
             shortcut: Shortcuts.keyFor("media.good"), action: () => Media.setGood(all.good !== 1)},
            {text: qsTr("Rejected"), checked: all.rejected === 1,
             shortcut: Shortcuts.keyFor("media.reject"),
             action: () => Media.setRejected(all.rejected !== 1)},
            {text: qsTr("Clip Colour"), children:
                [{text: qsTr("Clear Colour"), action: () => Media.setColor(0)}, {separator: true}]
                .concat(swatches.palette(swatches.clipColors, 0, c => Media.setColor(c)))},
            {text: qsTr("Add to Bin"), children: panel.binRows()},
            {separator: true},
            {text: qsTr("Rename…"), enabled: !many, shortcut: Shortcuts.keyFor("media.rename"),
             action: () => panel.renameClip(key, one.name)},
            {text: qsTr("Find Scenes"), enabled: !many && one.kind === "video" && !one.offline,
             action: () => Media.findScenes(key)},
            {text: one.sound && !many ? qsTr("Unsync Sound") : qsTr("Sync Sound"),
             enabled: many || !!one.sound,
             action: () => one.sound && !many ? Media.unsyncSound() : Media.syncSound()},
            {text: qsTr("Make Proxies"), action: () => Media.makeProxies()},
            {text: qsTr("Proxy Settings"), children: panel.proxyRows()},
            {text: qsTr("Export As"), children: Media.presets.map(p => ({
                text: p, action: () => Media.enqueuePicked(p)}))},
            {separator: true},
            // What a source plays is changed where the source is.
            {text: qsTr("Relink…"), enabled: !many && panel.place.kind !== "live", action: () => {
                const to = FileDialog.pick(qsTr("Choose the file to use"), one.path, false);
                if (to)
                    Media.relinkTo(key, to);
            }},
            {text: qsTr("Show in Media Storage"), enabled: !many && !one.offline,
             action: () => {
                Workspace.showWorkspace("Media");
                if (!Workspace.layoutHasPanel("media-tree"))
                    Workspace.openPanel("media-tree");
                Storage.open(one.path.substring(0, one.path.lastIndexOf("/")));
            }},
            {text: qsTr("Show in File Manager"), enabled: !many && !one.offline,
             action: () => Storage.reveal(one.path)}
        ];
        if (hand || panel.place.kind === "keyword")
            rows.push({separator: true}, {text: qsTr("Remove From Bin"),
                       shortcut: Shortcuts.keyFor("media.remove"),
                       action: () => Media.removeFromBin()});
        if (one.subclip)
            rows.push({text: qsTr("Delete Subclip"),
                       action: () => Media.removeSubclips(Media.pickedKeys())});
        rows.push({separator: true},
            {text: qsTr("New Bin…"), action: () => panel.makeBin("", false)},
            {text: qsTr("Import Media…"), enabled: Media.hasProject,
             action: () => panel.bringMedia(Media.openBin)});
        poolMenu.popup(at.x, at.y, rows);
    }

    function binRows() {
        const rows = [{text: qsTr("New Bin…"), action: () => {
            const keys = Media.pickedKeys();
            namer.title = qsTr("New Bin With Selection");
            namer.verb = qsTr("Create");
            namer.open("", name => {
                const made = Media.createBin(name);
                if (made === "")
                    return false;
                Media.addToBin(keys, made);
            });
        }}, {separator: true}];
        for (const b of Media.bins)
            if (!b.system)
                rows.push({text: "    ".repeat(b.depth) + b.name, enabled: b.id !== Media.openBin,
                           action: () => Media.addToBin(Media.pickedKeys(), b.id)});
        return rows;
    }

    function timelineFrom() {
        const keys = Media.pickedKeys();
        namer.title = qsTr("New Timeline From Selection");
        namer.verb = qsTr("Create");
        namer.open(panel.place.name || qsTr("Timeline"), name => {
            if (Edit.timelineFromClips(keys, name) === "")
                return false;
            Workspace.showWorkspace("Edit");
        });
    }

    EditMenus { id: swatches; objectName: "poolSwatches" }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.panelBackground
    }
    MouseArea {
        anchors.fill: parent
        z: -2
        onPressed: event => { panel.take(); event.accepted = false; }
    }

    // ---- the bar: which bin, how it is shown, and search ------------------------------------
    Rectangle {
        id: bar

        anchors { left: parent.left; right: parent.right; top: parent.top }
        height: 26
        color: Theme.c.panelHeader

        EditButton {
            id: up
            objectName: "poolUp"
            anchors { left: parent.left; leftMargin: 4; verticalCenter: parent.verticalCenter }
            icon: "left"; iconSize: 12
            tip: qsTr("Up a bin")
            enabled: panel.inFolder
            onClicked: Media.closeBin()
        }
        Text {
            anchors { left: up.right; leftMargin: 4; right: tools.left; rightMargin: 6
                      verticalCenter: parent.verticalCenter }
            visible: !searchBox.visible
            text: panel.place.name || qsTr("Master")
            font.pixelSize: 11
            font.weight: Font.DemiBold
            color: Theme.c.text
            elide: Text.ElideRight
        }
        Rectangle {
            id: searchBox
            anchors { left: up.right; leftMargin: 4; right: tools.left; rightMargin: 6
                      verticalCenter: parent.verticalCenter }
            height: 20
            radius: 3
            visible: tools.searching || Media.filter !== ""
            color: Theme.c.window
            border.width: 1
            border.color: search.activeFocus ? Theme.c.accent : Theme.c.border

            TextInput {
                id: search
                objectName: "poolSearch"
                anchors { fill: parent; leftMargin: 6; rightMargin: 6 }
                verticalAlignment: TextInput.AlignVCenter
                font.pixelSize: 11
                color: Theme.c.text
                selectionColor: Theme.c.accent
                selectByMouse: true
                clip: true
                text: Media.filter
                onTextEdited: Media.filter = text
                Keys.onEscapePressed: { Media.filter = ""; tools.searching = false; search.focus = false; }
                Keys.onReturnPressed: { search.focus = false; Media.step(Media.selected < 0 ? 1 : 0); }

                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    visible: search.text === ""
                    text: qsTr("Search names, keywords and notes")
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                }
            }
        }
        Row {
            id: tools
            property bool searching: false
            anchors { right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }

            Item {
                visible: panel.roomForMore && panel.grid
                width: visible ? 84 : 0
                height: 24
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    x: 6
                    width: 68
                    height: 2
                    radius: 1
                    color: Theme.c.border
                }
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    x: 2 + (panel.tileSize - 80) / 220 * 68
                    width: 8; height: 8; radius: 4
                    color: Theme.c.textMuted
                }
                MouseArea {
                    id: sizer
                    objectName: "poolTileSize"
                    anchors.fill: parent
                    hoverEnabled: true
                    function set(x) {
                        panel.keep("poolTile", Math.round(80 + Math.max(0, Math.min(1, (x - 6) / 68)) * 220));
                    }
                    onPressed: ev => set(ev.x)
                    onPositionChanged: ev => { if (pressed) set(ev.x); }
                    ToolTipText { text: qsTr("Thumbnail size"); visible: sizer.containsMouse; hoverArea: sizer }
                }
            }
            EditButton {
                id: sorter
                objectName: "poolSort"
                icon: Media.sortDown ? "down" : "up"; iconSize: 12
                active: Media.sortKey !== ""
                activeColor: Theme.c.accent
                tip: qsTr("Sort")
                onClicked: {
                    const at = sorter.mapToItem(poolMenu, 0, sorter.height);
                    poolMenu.popup(at.x, at.y, [
                        {text: qsTr("Order in Bin"), checked: Media.sortKey === "",
                         action: () => Media.sortBy("")}, {separator: true}
                    ].concat(panel.columns.map(c => ({
                        text: c.title, checked: Media.sortKey === c.key,
                        action: () => Media.sortBy(c.key)}))));
                }
            }
            EditButton {
                id: filterer
                objectName: "poolFilter"
                icon: "filter"; iconSize: 14
                active: Media.filterRules.length > 0
                activeColor: Theme.c.accent
                tip: qsTr("Show only…")
                onClicked: panel.filterMenu(filterer)
            }
            EditButton {
                icon: "grid"; iconSize: 14; active: panel.grid
                tip: qsTr("Show as thumbnails")
                onClicked: panel.keep("poolList", false)
            }
            EditButton {
                objectName: "poolAsList"
                icon: "list"; iconSize: 14; active: !panel.grid
                tip: qsTr("Show as a list")
                onClicked: panel.keep("poolList", true)
            }
            EditButton {
                icon: "search"; iconSize: 14; active: searchBox.visible
                tip: qsTr("Search this bin")
                action: "media.find"
                onClicked: {
                    if (searchBox.visible) {
                        Media.filter = "";
                        tools.searching = false;
                    } else {
                        panel.find();
                    }
                }
            }
            EditButton {
                id: more
                objectName: "poolMore"
                icon: "more"; iconSize: 14
                tip: qsTr("New bin, or import media")
                onClicked: panel.showMenu(more, Qt.point(0, more.height), null)
            }
        }
    }

    function filterMenu(from) {
        const now = field => (Media.filterRules.find(r => r.field === field) || {value: ""}).value;
        const pick = (field, op, value, text) => ({
            text: text, checked: now(field) === value,
            action: () => Media.setFilterRule(field, op, now(field) === value ? "" : value)});
        const at = from.mapToItem(poolMenu, 0, from.height);
        poolMenu.popup(at.x, at.y, [
            pick("kind", "is", "video", qsTr("Video")),
            pick("kind", "is", "audio", qsTr("Sound")),
            pick("kind", "is", "still", qsTr("Stills")),
            {separator: true},
            {text: qsTr("Rated at Least"), children: [5, 4, 3, 2, 1].map(n =>
                pick("rating", "at-least", String(n), "★".repeat(n)))},
            pick("good", "is", "true", qsTr("Good Takes")),
            pick("rejected", "is", "false", qsTr("Hide Rejected")),
            pick("tagged", "is", "false", qsTr("Untagged")),
            pick("used", "is", "0", qsTr("Unused")),
            pick("offline", "is", "true", qsTr("Missing Files")),
            {separator: true},
            {text: qsTr("Keyword"), enabled: Media.keywords.length > 0,
             children: Media.keywords.map(w => pick("keyword", "is", w, w))},
            {separator: true},
            {text: qsTr("Save as Smart Bin…"), enabled: panel.searching,
             action: () => smart.openWith(Media.filterRules, Media.filter)},
            {text: qsTr("Clear"), enabled: panel.searching, action: () => Media.clearFilters()}
        ]);
    }

    // ---- the bins ---------------------------------------------------------------------------
    Item {
        id: side

        anchors { left: parent.left; top: bar.bottom; bottom: parent.bottom }
        width: !panel.roomy ? 0
             : Math.max(96, Math.min(panel.width * 0.5, Number(panel.settings["poolSide:" + panel.panelId])
                                     || (panel.roomForMore ? 190 : Math.min(150, panel.width * 0.28))))
        visible: panel.roomy
        clip: true

        DropArea {
            anchors.fill: parent
            keys: ["text/uri-list"]
            onDropped: drop => panel.dropped(drop, "")
        }
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.RightButton
            onClicked: ev => panel.showMenu(side, ev, null)
        }
        ListView {
            id: treeView
            objectName: "poolTree"
            anchors { fill: parent; topMargin: 4 }
            // How many, and not what: a row that is still there is not made again when a count
            // changes, which would lose a press that was half way through being a click.
            readonly property var tree: Media.tree
            model: treeView.tree.length
            interactive: false
            boundsBehavior: Flickable.StopAtBounds
            NoDragScroll {}

            delegate: Rectangle {
                id: place

                required property int index
                readonly property var modelData: treeView.tree[place.index] || ({id: "", name: "", kind: "", depth: 0, count: -1})
                objectName: "poolPlace"
                readonly property string binId: place.modelData.id
                readonly property bool heading: place.modelData.kind === "heading"
                readonly property bool takes: !!place.modelData.takes
                width: ListView.view.width
                height: 20
                color: place.modelData.current ? Theme.c.panelHeaderActive
                     : placeMouse.containsMouse ? Qt.alpha(Theme.c.text, 0.08) : "transparent"

                MouseArea {
                    id: placeMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    preventStealing: true
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    onPressed: ev => {
                        panel.take();
                        // A drag that was let go somewhere else left no click to clear it.
                        panel.poolDragState.wasDrag = false;
                        if (ev.button === Qt.LeftButton && place.modelData.kind === "bin")
                            panel.poolDragState.press("", place.modelData.name,
                                placeMouse.mapToItem(panel, ev.x, ev.y), placeMouse,
                                Qt.point(ev.x, ev.y), [], place.modelData.id);
                    }
                    onPositionChanged: ev => {
                        if (placeMouse.pressed)
                            panel.poolDragState.move(placeMouse.mapToItem(panel, ev.x, ev.y));
                    }
                    onReleased: panel.poolDragState.release()
                    onClicked: event => {
                        if (event.button === Qt.RightButton)
                            panel.showMenu(placeMouse, event, place.heading || place.modelData.kind === "master"
                                                              ? null : place.modelData);
                        else if (panel.poolDragState.wasDrag)
                            panel.poolDragState.wasDrag = false;
                        else if (place.heading)
                            Media.toggleBranch(place.modelData.id);
                        else
                            Media.openBinById(place.modelData.id);
                    }
                    onDoubleClicked: event => {
                        if (event.button === Qt.LeftButton && place.modelData.kind === "smart")
                            smart.open(place.modelData.id);
                    }
                }
                EditIcon {
                    id: twist
                    x: 4 + place.modelData.depth * 10
                    anchors.verticalCenter: parent.verticalCenter
                    visible: !!place.modelData.branch
                    name: place.modelData.open ? "down" : "right"
                    size: 10
                    color: Theme.c.textMuted
                    MouseArea {
                        anchors { fill: parent; margins: -4 }
                        onClicked: Media.toggleBranch(place.modelData.id)
                    }
                }
                Rectangle {
                    x: 8 + place.modelData.depth * 10
                    anchors.verticalCenter: parent.verticalCenter
                    visible: place.modelData.color > 0 && !place.modelData.branch
                    width: 6; height: 6; radius: 3
                    color: swatches.css(place.modelData.color)
                }
                Text {
                    anchors { left: parent.left; leftMargin: 18 + place.modelData.depth * 10; right: number.left
                              rightMargin: 4; verticalCenter: parent.verticalCenter }
                    text: place.modelData.name
                    font.pixelSize: 11
                    font.weight: place.heading ? Font.DemiBold : Font.Normal
                    color: place.heading ? Theme.c.textMuted : Theme.c.text
                    elide: Text.ElideRight
                }
                Text {
                    id: number
                    anchors { right: parent.right; rightMargin: 6; verticalCenter: parent.verticalCenter }
                    text: place.modelData.count >= 0 && !place.heading ? place.modelData.count : ""
                    font.pixelSize: 10
                    color: place.modelData.id === "stock:offline" && place.modelData.count > 0
                           ? Theme.c.error : Theme.c.textMuted
                }
                DropArea {
                    anchors.fill: parent
                    keys: ["text/uri-list"]
                    enabled: place.takes || place.modelData.kind === "master"
                    onDropped: drop => panel.dropped(drop, place.modelData.id)
                    Rectangle {
                        anchors.fill: parent
                        visible: parent.containsDrag
                        color: "transparent"
                        border.width: 1
                        border.color: Theme.c.accent
                    }
                }
            }
        }
        Rectangle {
            anchors { right: parent.right; top: parent.top; bottom: parent.bottom }
            width: 1
            color: Theme.c.border
        }
        GripDots {
            anchors { right: parent.right; rightMargin: 2; verticalCenter: parent.verticalCenter }
            lying: false
        }
        MouseArea {
            anchors { right: parent.right; top: parent.top; bottom: parent.bottom }
            width: 5
            cursorShape: Qt.SplitHCursor
            preventStealing: true
            onPositionChanged: ev => {
                if (pressed)
                    panel.keep("poolSide", Math.round(mapToItem(panel, ev.x, 0).x));
            }
        }
    }

    // ---- what is in the open one ------------------------------------------------------------

    readonly property var columns: [
        {key: "name", title: qsTr("Name"), width: 220}, {key: "rating", title: qsTr("Rating"), width: 64},
        {key: "duration", title: qsTr("Duration"), width: 64}, {key: "keywords", title: qsTr("Keywords"), width: 150},
        {key: "resolution", title: qsTr("Resolution"), width: 84}, {key: "fps", title: qsTr("FPS"), width: 52},
        {key: "codec", title: qsTr("Video"), width: 56}, {key: "audioCodec", title: qsTr("Sound"), width: 72},
        {key: "size", title: qsTr("Size"), width: 72}, {key: "modified", title: qsTr("Modified"), width: 116},
        {key: "used", title: qsTr("Used"), width: 44}, {key: "folder", title: qsTr("Folder"), width: 100},
        {key: "timecode", title: qsTr("Start TC"), width: 84},
        {key: "scene", title: qsTr("Scene"), width: 56}, {key: "shot", title: qsTr("Shot"), width: 56},
        {key: "take", title: qsTr("Take"), width: 48}, {key: "camera", title: qsTr("Camera"), width: 64},
        {key: "description", title: qsTr("Description"), width: 180},
        {key: "comments", title: qsTr("Comments"), width: 180}
    ]
    readonly property var chosen: panel.settings["poolColumns:" + panel.panelId]
        || (panel.roomForMore ? ["name", "rating", "duration", "keywords", "resolution", "fps", "codec",
                                 "audioCodec", "size", "modified", "used"] : ["name", "duration"])
    /// Dragged wider or narrower, by column. Kept here until the hand lets go.
    property var widths: panel.settings["poolWidths:" + panel.panelId] || ({})
    readonly property var shownColumns: panel.columns.filter(c => panel.chosen.includes(c.key))
    function widthOf(key) {
        const set = panel.widths[key];
        if (set)
            return set;
        // Alone with one other in a narrow panel, the name takes what is left.
        if (key === "name" && !panel.roomForMore)
            return Math.max(60, content.width - panel.shownColumns.reduce(
                (n, c) => n + (c.key === "name" ? 0 : panel.widths[c.key] || c.width), 0));
        return panel.columns.find(c => c.key === key).width;
    }

    Item {
        id: content

        anchors { left: side.right; right: parent.right; top: bar.bottom
                  bottom: panel.withTimelines ? timelinesHeader.top : status.top }

        DropArea {
            objectName: "poolContentDrop"
            anchors.fill: parent
            keys: ["text/uri-list"]
            onDropped: drop => {
                // Its own clips let go where they were are where they were.
                if (!(drop.source && drop.source.objectName === "poolDragGhost"))
                    panel.dropped(drop, Media.openBin);
            }
            Rectangle {
                anchors.fill: parent
                visible: parent.containsDrag && !poolDrag.dragging
                color: "transparent"
                border.width: 2
                border.color: Theme.c.accent
                z: 3
            }
        }
        MouseArea {
            objectName: "poolEmptySpace"
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onPressed: panel.take()
            onClicked: function(ev) {
                if (ev.button === Qt.RightButton)
                    panel.showMenu(this, ev, null);
                else
                    Media.pickNone();
            }
        }

        Flickable {
            id: folders

            anchors { left: parent.left; right: parent.right; top: parent.top }
            height: panel.inFolder ? Math.min(folderFlow.height, parent.height * 0.4) : parent.height
            visible: panel.inside.length > 0
            clip: true
            interactive: false
            contentHeight: folderFlow.height
            boundsBehavior: Flickable.StopAtBounds
            NoDragScroll {}

            Flow {
                id: folderFlow
                width: folders.width
                padding: 8
                spacing: 8

                Repeater {
                    model: panel.inside.length

                    delegate: Item {
                        id: tile

                        objectName: "binTile"
                        required property int index
                        readonly property var modelData: panel.inside[tile.index] || ({id: "", name: "", items: 0})

                        width: 92
                        height: 78

                        Rectangle {
                            anchors.fill: parent
                            radius: 3
                            color: tileMouse.containsMouse || tileDrop.containsDrag
                                   ? Qt.alpha(Theme.c.text, 0.08) : "transparent"
                            border.width: tileDrop.containsDrag ? 1 : 0
                            border.color: Theme.c.accent
                        }
                        // A folder, drawn: two rectangles say it as well as any picture.
                        Item {
                            id: glyph
                            readonly property color ink: tile.modelData.color
                                ? swatches.css(tile.modelData.color) : Theme.c.textMuted
                            anchors { horizontalCenter: parent.horizontalCenter; top: parent.top
                                      topMargin: 8 }
                            width: 52
                            height: 38
                            Rectangle {
                                width: 22
                                height: 8
                                radius: 2
                                color: Qt.tint(glyph.ink, Qt.alpha(Theme.c.window, 0.25))
                            }
                            Rectangle {
                                anchors.bottom: parent.bottom
                                width: parent.width
                                height: 33
                                radius: 2
                                color: glyph.ink
                            }
                            Text {
                                anchors { right: parent.right; bottom: parent.bottom; margins: 3 }
                                text: tile.modelData.items
                                font.pixelSize: 9
                                color: Theme.c.window
                            }
                        }
                        Text {
                            anchors { top: glyph.bottom; topMargin: 5
                                      horizontalCenter: parent.horizontalCenter }
                            width: parent.width - 4
                            horizontalAlignment: Text.AlignHCenter
                            text: tile.modelData.name
                            font.pixelSize: 11
                            color: Theme.c.text
                            elide: Text.ElideMiddle
                        }
                        MouseArea {
                            id: tileMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                            onPressed: panel.take()
                            onClicked: ev => {
                                if (ev.button === Qt.RightButton)
                                    panel.showMenu(tileMouse, ev, tile.modelData);
                                else
                                    Media.openBinById(tile.modelData.id);
                            }
                        }
                        DropArea {
                            id: tileDrop
                            anchors.fill: parent
                            keys: ["text/uri-list"]
                            onDropped: drop => panel.dropped(drop, tile.modelData.id)
                        }
                        ToolTipText {
                            text: tile.modelData.system
                                ? qsTr("%1 — the project's own folder").arg(tile.modelData.name)
                                : tile.modelData.name
                            visible: tileMouse.containsMouse
                            hoverArea: tileMouse
                        }
                    }
                }
            }
        }

        Loader {
            id: clips
            anchors { left: parent.left; right: parent.right; bottom: parent.bottom
                      top: folders.visible ? folders.bottom : parent.top }
            active: panel.inFolder || panel.searching
            sourceComponent: panel.grid ? gridView : listView
        }
    }

    component Badge: Rectangle {
        id: badge
        property string text: ""
        property string icon: ""
        property color ink: "#ffffff"
        width: badge.icon !== "" ? 14 : words.implicitWidth + 6
        height: 14
        radius: 2
        color: "#a0000000"
        Text {
            id: words
            anchors.centerIn: parent
            text: badge.text
            font.pixelSize: 9
            color: badge.ink
        }
        EditIcon {
            anchors.centerIn: parent
            visible: badge.icon !== ""
            name: badge.icon || "star"
            size: 10
            color: badge.ink
        }
    }

    /// The press, the drag and the menu, the same on a tile as on a row.
    component FileMouse: MouseArea {
        id: fileMouse

        required property int row
        required property string path
        required property string name
        required property bool picked

        // Kept from the panel stack's own gestures once a drag is under way.
        preventStealing: true
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.RightButton

        // The drag is run by the panel: one ghost, moved in panel coordinates. A ghost per row
        // was tried and cannot work -- Qt drags an item by moving it, and a one-pixel item
        // inside the delegate has nowhere to be moved to.
        onPressed: ev => {
            panel.take();
            if (ev.button === Qt.LeftButton) {
                const carried = fileMouse.picked ? Media.pickedKeys() : [fileMouse.path];
                panel.poolDragState.press(fileMouse.path,
                                          carried.length > 1 ? qsTr("%1 clips").arg(carried.length)
                                                             : fileMouse.name,
                                          fileMouse.mapToItem(panel, ev.x, ev.y), fileMouse,
                                          Qt.point(ev.x, ev.y), carried);
            }
        }
        onPositionChanged: ev => {
            if (fileMouse.pressed)
                panel.poolDragState.move(fileMouse.mapToItem(panel, ev.x, ev.y));
        }
        onReleased: panel.poolDragState.release()
        // Into the Source viewer, and not onto the timeline. A clip is looked at and marked up
        // before any of it is used; appending the whole of it because someone clicked it was an
        // edit they did not ask for.
        onClicked: ev => {
            if (ev.button === Qt.RightButton) {
                if (!fileMouse.picked)
                    Media.pick(fileMouse.row);
                panel.fileMenu(fileMouse, ev, fileMouse.path);
            } else if (panel.poolDragState.wasDrag) {
                panel.poolDragState.wasDrag = false;
            } else {
                Media.pick(fileMouse.row, ev.modifiers & Qt.ShiftModifier ? "range"
                                        : ev.modifiers & Qt.ControlModifier ? "toggle" : "");
                // Picked already, but something else may have been opened since.
                if (!(ev.modifiers & (Qt.ShiftModifier | Qt.ControlModifier))
                        && Edit.sourceKey !== fileMouse.path)
                    Edit.openSource(fileMouse.path);
            }
        }
        onDoubleClicked: ev => {
            if (ev.button === Qt.LeftButton)
                Edit.openSource(fileMouse.path);
        }
    }

    Component {
        id: gridView

        GridView {
            id: files
            objectName: "poolGrid"
            clip: true
            model: Media
            // Not flicked: a flick takes the press a drag needs (ADR-0039). The wheel
            // comes back through NoDragScroll.
            interactive: false
            cellWidth: Math.floor(files.width / Math.max(1, Math.floor(files.width / panel.tileSize)))
            // The picture at its usual shape, and a line for the name.
            cellHeight: Math.round((files.cellWidth - 10) * 9 / 16) + 26
            topMargin: 6
            cacheBuffer: 160
            boundsBehavior: Flickable.StopAtBounds

            NoDragScroll {}

            delegate: Item {
                id: gtile

                objectName: "poolFileRow"

                required property int index
                required property string key
                required property string path
                required property string name
                required property string kind
                required property string duration
                required property real seconds
                required property real inSeconds
                required property real outSeconds
                required property bool picked
                required property bool offline
                required property bool good
                required property bool rejected
                required property bool subclip
                required property bool synced
                required property bool proxy
                required property int rating
                required property int used
                required property int clipColor
                readonly property bool current: Edit.sourceKey === gtile.key
                readonly property bool sound: gtile.kind === "audio"
                readonly property bool still: gtile.kind === "still"

                width: GridView.view.cellWidth
                height: GridView.view.cellHeight - 2

                // One frame of the clip's filmstrip, and which one follows the pointer: a
                // clip is looked through by running the mouse across it.
                Rectangle {
                    id: poster

                    anchors { top: parent.top; topMargin: 2; horizontalCenter: parent.horizontalCenter }
                    width: parent.width - 10
                    height: parent.height - 24
                    clip: true
                    color: Theme.c.window
                    opacity: gtile.rejected ? 0.35 : 1

                    Image {
                        id: strip
                        objectName: "poolFilmstrip"
                        /// Which of the 24 pictures of the file: of a part of one, only its own.
                        readonly property real along: gridMouse.containsMouse
                            ? Math.max(0, Math.min(0.999, gridMouse.mouseX / gtile.width)) : 0.05
                        readonly property int shown: {
                            const whole = gtile.seconds;
                            const at = gtile.subclip && whole > 0
                                ? (gtile.inSeconds + strip.along * (gtile.outSeconds - gtile.inSeconds)) / whole
                                : strip.along;
                            return Math.max(0, Math.min(23, Math.floor(at * 24)));
                        }
                        readonly property real frame: strip.implicitHeight > 0
                            ? strip.height * strip.implicitWidth / strip.implicitHeight / 24 : 1
                        visible: !gtile.sound && !gtile.still
                        height: strip.implicitHeight > 0
                            ? Math.min(poster.height, poster.width * 24 * strip.implicitHeight / strip.implicitWidth)
                            : poster.height
                        width: strip.frame * 24
                        x: (poster.width - strip.frame) / 2 - strip.shown * strip.frame
                        y: (poster.height - strip.height) / 2
                        cache: false
                        property int artRev: 0
                        // Compared, not just named: the compiler leaves out a value nothing uses.
                        source: strip.artRev >= 0 && !gtile.offline && !gtile.sound && !gtile.still
                            ? Edit.clipArt(gtile.path, false) : ""
                        Connections {
                            target: ClipArt
                            function onReadyFor(readyPath, isAudio) {
                                if (!isAudio && readyPath === gtile.path)
                                    strip.artRev++;
                            }
                        }
                    }
                    Loader {
                        id: waveLoader
                        anchors { fill: parent; margins: 6 }
                        active: gtile.sound
                        sourceComponent: Image {
                            id: wave
                            property int artRev: 0
                            source: wave.artRev >= 0 && !gtile.offline ? Edit.clipArt(gtile.path, true) : ""
                            opacity: 0.7
                            Connections {
                                target: ClipArt
                                function onReadyFor(readyPath, isAudio) {
                                    if (isAudio && readyPath === gtile.path)
                                        wave.artRev++;
                                }
                            }
                        }
                    }
                    Loader {
                        id: pictureLoader
                        anchors.fill: parent
                        active: gtile.still
                        sourceComponent: Image {
                            asynchronous: true
                            fillMode: Image.PreserveAspectFit
                            sourceSize.width: 300
                            source: !gtile.offline ? Media.playUrl(gtile.path) : ""
                        }
                    }
                    // Only the one frame shows, whatever shape the clip is.
                    Rectangle {
                        visible: strip.visible
                        width: Math.max(0, (poster.width - strip.frame) / 2)
                        height: parent.height
                        color: Theme.c.window
                    }
                    Rectangle {
                        visible: strip.visible
                        anchors.right: parent.right
                        width: Math.max(0, (poster.width - strip.frame) / 2)
                        height: parent.height
                        color: Theme.c.window
                    }
                    EditIcon {
                        anchors.centerIn: parent
                        visible: strip.status !== Image.Ready
                                 && (!waveLoader.item || waveLoader.item.status !== Image.Ready)
                                 && (!pictureLoader.item || pictureLoader.item.status !== Image.Ready)
                        // A note for sound; anything else is on its way.
                        name: gtile.sound ? "note" : "pool"; size: 20
                        color: gtile.offline ? "#e05050" : gtile.sound ? Theme.c.good : Theme.c.textMuted
                    }
                    Text {
                        anchors { horizontalCenter: parent.horizontalCenter; bottom: parent.bottom; bottomMargin: 4 }
                        visible: gtile.offline
                        text: qsTr("Media Offline")
                        font.pixelSize: 9
                        color: "#e05050"
                    }
                    Rectangle {
                        visible: gridMouse.containsMouse && strip.status === Image.Ready
                        x: gridMouse.mouseX - 5
                        width: 1
                        height: parent.height
                        color: Theme.c.accent
                    }
                    Loader {
                        anchors { left: parent.left; top: parent.top; margins: 3 }
                        active: gtile.good || gtile.rejected || gtile.subclip || gtile.synced
                                || (gtile.proxy && Media.proxies)
                        sourceComponent: Row {
                            spacing: 2
                            Badge { visible: gtile.good; icon: "check"; ink: "#6fdc6f" }
                            Badge { visible: gtile.rejected; icon: "close"; ink: "#ff7070" }
                            Badge { visible: gtile.subclip; icon: "cut" }
                            Badge { visible: gtile.synced; icon: "note" }
                            Badge { visible: gtile.proxy && Media.proxies; text: qsTr("Proxy") }
                        }
                    }
                    Loader {
                        anchors { right: parent.right; top: parent.top; margins: 3 }
                        active: gtile.used > 0
                        sourceComponent: Badge {
                            icon: "timeline"
                            ink: Theme.c.accent
                        }
                    }
                    Loader {
                        anchors { left: parent.left; bottom: parent.bottom; margins: 3 }
                        active: gtile.rating > 0
                        sourceComponent: Rectangle {
                            width: tileStars.width + 4
                            height: 12
                            radius: 2
                            color: "#a0000000"
                            Stars { id: tileStars; anchors.centerIn: parent; rating: gtile.rating; size: 8 }
                        }
                    }
                    Text {
                        anchors { right: parent.right; bottom: parent.bottom; margins: 3 }
                        visible: gridMouse.containsMouse && !gtile.offline
                        text: gtile.duration
                        font.pixelSize: 9
                        color: "#ffffff"
                        style: Text.Outline
                        styleColor: "#000000"
                    }
                    Rectangle {
                        anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
                        height: 3
                        visible: gtile.clipColor > 0
                        color: swatches.css(gtile.clipColor)
                    }
                }
                Rectangle {
                    anchors { fill: poster; margins: -1 }
                    color: "transparent"
                    visible: gtile.current || gtile.picked || gridMouse.containsMouse
                    border.width: gtile.picked || gtile.current ? 2 : 1
                    border.color: gtile.picked || gtile.current ? Theme.c.accent : Theme.c.textMuted
                }
                Text {
                    anchors { top: poster.bottom; topMargin: 4; horizontalCenter: parent.horizontalCenter }
                    width: parent.width - 10
                    horizontalAlignment: Text.AlignHCenter
                    text: gtile.name
                    font.pixelSize: panel.tileSize > 130 ? 11 : 10
                    color: gtile.picked ? Theme.c.accent : Theme.c.text
                    elide: Text.ElideMiddle
                }
                FileMouse {
                    id: gridMouse
                    row: gtile.index
                    path: gtile.key
                    name: gtile.name
                    picked: gtile.picked
                }
            }
        }
    }

    Component {
        id: listView

        Item {
            id: table

            readonly property real total: panel.shownColumns.reduce((n, c) => n + panel.widthOf(c.key), 0)
            property real along: 0
            readonly property real furthest: Math.max(0, table.total - table.width)
            onFurthestChanged: table.along = Math.min(table.along, table.furthest)

            function positionViewAtIndex(row, how) { fileList.positionViewAtIndex(row, ListView.Contain); }
            function positionViewAtBeginning() { fileList.positionViewAtBeginning(); }

            WheelHandler {
                orientation: Qt.Horizontal
                acceptedDevices: PointerDevice.AllDevices
                onWheel: ev => table.along = Math.max(0, Math.min(table.furthest, table.along - ev.angleDelta.x / 2))
            }
            WheelHandler {
                acceptedModifiers: Qt.ShiftModifier
                onWheel: ev => table.along = Math.max(0, Math.min(table.furthest,
                    table.along - (ev.angleDelta.y || ev.angleDelta.x) / 2))
            }

            Rectangle {
                id: heads
                width: parent.width
                height: 20
                color: Theme.c.panelHeader
                clip: true
                z: 2

                Row {
                    x: -table.along
                    Repeater {
                        model: panel.shownColumns
                        delegate: Item {
                            id: head
                            required property var modelData
                            objectName: "poolColumn"
                            readonly property string column: head.modelData.key
                            width: panel.widthOf(head.modelData.key)
                            height: 20
                            Text {
                                anchors { left: parent.left; leftMargin: 8; right: arrow.left; verticalCenter: parent.verticalCenter }
                                text: head.modelData.title
                                font.pixelSize: 10
                                color: Media.sortKey === head.modelData.key ? Theme.c.text : Theme.c.textMuted
                                elide: Text.ElideRight
                            }
                            EditIcon {
                                id: arrow
                                anchors { right: parent.right; rightMargin: 6; verticalCenter: parent.verticalCenter }
                                visible: Media.sortKey === head.modelData.key
                                name: Media.sortDown ? "down" : "up"
                                size: 9
                                color: Theme.c.accent
                            }
                            MouseArea {
                                id: headMouse
                                anchors.fill: parent
                                acceptedButtons: Qt.LeftButton | Qt.RightButton
                                onClicked: ev => {
                                    if (ev.button === Qt.LeftButton)
                                        Media.sortBy(head.modelData.key);
                                    else
                                        panel.columnMenu(headMouse, ev);
                                }
                            }
                            Rectangle {
                                anchors { right: parent.right; verticalCenter: parent.verticalCenter }
                                width: 1; height: 12
                                color: Theme.c.border
                            }
                            MouseArea {
                                anchors { right: parent.right; top: parent.top; bottom: parent.bottom }
                                width: 6
                                cursorShape: Qt.SplitHCursor
                                preventStealing: true
                                onPositionChanged: ev => {
                                    if (!pressed)
                                        return;
                                    const next = Object.assign({}, panel.widths);
                                    next[head.modelData.key] = Math.max(32, Math.round(mapToItem(head, ev.x, 0).x));
                                    panel.widths = next;
                                }
                                onReleased: panel.keep("poolWidths", panel.widths)
                            }
                        }
                    }
                }
            }
            ListView {
                id: fileList
                objectName: "poolList"
                anchors { left: parent.left; right: parent.right; top: heads.bottom; bottom: parent.bottom }
                clip: true
                model: Media
                interactive: false
                cacheBuffer: 160
                boundsBehavior: Flickable.StopAtBounds

                NoDragScroll {}

                delegate: Rectangle {
                    id: file

                    objectName: "poolFileRow"
                    required property int index
                    required property var model
                    readonly property string key: file.model.key
                    readonly property string path: file.model.path
                    readonly property string name: file.model.name
                    readonly property bool picked: file.model.picked
                    readonly property bool current: Edit.sourceKey === file.key

                    width: ListView.view.width
                    height: 20
                    clip: true
                    color: file.picked ? Qt.alpha(Theme.c.accent, 0.28)
                         : file.current ? Theme.c.panelHeaderActive
                         : fileMouse.containsMouse ? Qt.alpha(Theme.c.text, 0.08)
                         : file.index % 2 ? Qt.alpha(Theme.c.text, 0.03) : "transparent"

                    Row {
                        x: -table.along
                        opacity: file.model.rejected ? 0.45 : 1
                        Repeater {
                            model: panel.shownColumns
                            delegate: Item {
                                id: cell
                                required property var modelData
                                readonly property bool first: cell.modelData.key === "name"
                                readonly property bool isRating: cell.modelData.key === "rating"
                                width: panel.widthOf(cell.modelData.key)
                                height: 20
                                Loader {
                                    active: cell.first
                                    x: 8
                                    anchors.verticalCenter: parent.verticalCenter
                                    sourceComponent: EditIcon {
                                        size: 11
                                        name: file.model.kind === "audio" ? "note" : file.model.subclip ? "cut" : "picture"
                                        color: file.model.offline ? "#e05050"
                                             : file.model.clipColor > 0 ? swatches.css(file.model.clipColor)
                                             : Theme.c.textMuted
                                    }
                                }
                                Loader {
                                    active: cell.isRating && file.model.rating > 0
                                    x: 8
                                    anchors.verticalCenter: parent.verticalCenter
                                    sourceComponent: Stars {
                                        rating: file.model.rating
                                        size: 9
                                    }
                                }
                                Loader {
                                    active: cell.first && (file.model.good || file.model.rejected)
                                    anchors { right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }
                                    sourceComponent: EditIcon {
                                        name: file.model.rejected ? "close" : "check"
                                        size: 11
                                        color: file.model.rejected ? "#e05050" : Theme.c.good
                                    }
                                }
                                Text {
                                    visible: !cell.isRating
                                    anchors { left: parent.left; leftMargin: cell.first ? 25 : 8; right: parent.right
                                              rightMargin: cell.first ? 18 : 4; verticalCenter: parent.verticalCenter }
                                    text: cell.modelData.key === "used" ? file.model.used || ""
                                                                        : file.model[cell.modelData.key] || ""
                                    font.pixelSize: 11
                                    font.features: ({"tnum": 1})
                                    color: cell.first ? Theme.c.text : Theme.c.textMuted
                                    elide: cell.first ? Text.ElideMiddle : Text.ElideRight
                                }
                            }
                        }
                    }
                    FileMouse {
                        id: fileMouse
                        row: file.index
                        path: file.key
                        name: file.name
                        picked: file.picked
                    }
                }
            }
        }
    }

    function columnMenu(from, ev) {
        const at = from.mapToItem(poolMenu, ev.x, ev.y);
        poolMenu.popup(at.x, at.y, panel.columns.map(c => ({
            text: c.title, checked: panel.chosen.includes(c.key), enabled: c.key !== "name",
            action: () => panel.keep("poolColumns", panel.chosen.includes(c.key)
                ? panel.chosen.filter(k => k !== c.key) : panel.chosen.concat([c.key]))
        })).concat([{separator: true}, {text: qsTr("Usual Columns"), action: () => {
            panel.keep("poolColumns", null);
            panel.widths = {};
            panel.keep("poolWidths", {});
        }}]));
    }

    Text {
        anchors.centerIn: content
        width: content.width - 24
        horizontalAlignment: Text.AlignHCenter
        visible: panel.inside.length === 0 && Media.count === 0
        wrapMode: Text.WordWrap
        text: !Media.hasProject ? qsTr("No Project")
            : panel.searching ? qsTr("Nothing here matches that")
            : panel.place.kind === "stock" || panel.place.kind === "smart" ? qsTr("Nothing fits this bin yet")
            : qsTr("No clips in this bin. Drag some in, or right-click to import.")
        // With nothing open this is a mark on the page, not a message about a bin.
        font.pixelSize: Media.hasProject ? 11 : 22
        opacity: Media.hasProject ? 1 : 0.4
        color: Theme.c.textMuted
    }

    // ---- how much there is, and what is going on -----------------------------------------------
    Rectangle {
        id: status
        anchors { left: side.right; right: parent.right; bottom: parent.bottom }
        height: visible ? 20 : 0
        visible: panel.roomForMore
        color: Theme.c.panelHeader
        Text {
            objectName: "poolStatus"
            anchors { left: parent.left; leftMargin: 10; verticalCenter: parent.verticalCenter }
            text: (Media.count === 1 ? qsTr("1 clip") : qsTr("%1 clips").arg(Media.count))
                  + (Media.pickedCount > 1 ? qsTr(", %1 selected").arg(Media.pickedCount) : "")
            font.pixelSize: 10
            color: Theme.c.textMuted
        }
        Row {
            anchors { right: parent.right; rightMargin: 8; verticalCenter: parent.verticalCenter }
            spacing: 10
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: Media.working
                visible: text !== ""
                font.pixelSize: 10
                color: Theme.c.accent
            }
            CheckLabel {
                objectName: "useProxies"
                text: qsTr("Use proxies")
                checked: Media.proxies
                onToggled: Media.proxies = !Media.proxies
            }
            EditButton {
                id: proxySettings
                objectName: "proxySettings"
                icon: "more"; iconSize: 12
                tip: qsTr("Proxy settings: format and size")
                onClicked: {
                    const at = proxySettings.mapToItem(poolMenu, 0, 0);
                    poolMenu.popup(at.x, at.y, panel.proxyRows());
                }
            }
            CheckLabel {
                objectName: "autoAdvance"
                text: qsTr("Next clip after rating")
                checked: Media.autoAdvance
                onToggled: Media.autoAdvance = !Media.autoAdvance
            }
        }
    }

    // ---- the project's timelines, always in view --------------------------------------------
    Rectangle {
        id: timelinesHeader

        anchors { left: side.right; right: parent.right; bottom: timelines.top }
        height: 22
        visible: panel.withTimelines
        color: Theme.c.panelHeader

        Text {
            anchors { left: parent.left; leftMargin: 10; verticalCenter: parent.verticalCenter }
            text: qsTr("Timelines")
            font.pixelSize: 11
            color: Theme.c.text
        }
        EditButton {
            anchors { right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }
            icon: "plus"; iconSize: 12
            tip: qsTr("New timeline")
            objectName: "newTimelineButton"
            onClicked: Media.hasProject ? newTimeline.open() : Media.asked("project")
        }
    }

    TimelineDialog { id: newTimeline; parent: panel.Window.contentItem }

    PoolDragGhost {
        id: poolDrag
        parent: panel.Window.contentItem
        objectName: "poolDragGhost"
    }
    StripMenu {
        id: poolMenu
        objectName: "poolMenu"
        parent: panel.Window.contentItem
        z: 40
    }

    NamePrompt {
        id: namer
        objectName: "newBinPrompt"
        fieldName: "newBinField"
        acceptName: "newBinAccept"
        home: panel
        parent: panel.Window.contentItem
    }
    SmartBinDialog { id: smart; home: panel; parent: panel.Window.contentItem }
    MediaImportDialog { id: importer; parent: panel.Window.contentItem }

    ListView {
        id: timelines

        anchors { left: side.right; right: parent.right; bottom: parent.bottom }
        height: visible ? Math.min(contentHeight, panel.height * 0.3) : 0
        visible: panel.withTimelines
        clip: true
        model: Edit.timelines
        boundsBehavior: Flickable.StopAtBounds

        NoDragScroll {}

        delegate: Rectangle {
            id: row

            required property var modelData

            objectName: "timelineRow"
            width: ListView.view.width
            height: 22
            color: row.modelData.open ? Theme.c.panelHeaderActive : mouse.containsMouse ? Qt.alpha(Theme.c.text, 0.08) : "transparent"

            EditIcon {
                id: film
                anchors { left: parent.left; leftMargin: 10; verticalCenter: parent.verticalCenter }
                name: "timeline"; size: 12
                color: row.modelData.open ? Theme.c.accent : Theme.c.textMuted
            }
            Text {
                anchors { left: film.right; leftMargin: 7; right: parent.right; rightMargin: 6
                          verticalCenter: parent.verticalCenter }
                text: row.modelData.name
                font.pixelSize: 11
                color: Theme.c.text
                elide: Text.ElideRight
            }
            MouseArea {
                id: mouse
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                onClicked: ev => {
                    const path = row.modelData.id;
                    panel.take();
                    Edit.poolTimeline = path;
                    if (ev.button === Qt.LeftButton) {
                        Edit.openTimeline(path);
                        return;
                    }
                    const at = mouse.mapToItem(poolMenu, ev.x, ev.y);
                    poolMenu.popup(at.x, at.y, [
                        {text: qsTr("Open"), action: () => Edit.openTimeline(path)},
                        {text: qsTr("Duplicate Timeline"), action: () => Edit.duplicateTimeline(path)},
                        {separator: true},
                        {text: qsTr("Delete Timeline…"),
                         shortcut: Shortcuts.keyFor("timeline.ripple-delete"),
                         action: () => Edit.dialogRequested("delete-timeline", path)}]);
                }
            }
        }
    }
}
