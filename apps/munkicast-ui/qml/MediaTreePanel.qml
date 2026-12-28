// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Window
import MunkiCast

/// Media Storage: the disks, for media that is not in the project yet.
///
/// Anything here can be looked at in the viewer without being brought in. Dragged onto a bin it
/// is linked from where it is, and a folder becomes a bin with its folders inside it.
Item {
    id: panel

    property var picked: []
    property string anchor: ""
    readonly property bool atPlaces: Storage.folder === ""
    readonly property var places: {
        const rows = Copier.volumes().map(v => ({
            path: v.path, name: v.name, dir: true, kind: "disk", size: v.free ? qsTr("%1 free").arg(v.free) : ""}));
        // Use Document.openProjectPath rather than Media.hasProject so bin-count updates never
        // re-evaluate mounted volumes on the UI thread.
        if (Document.openProjectPath)
            rows.unshift({path: Document.openProjectPath, name: qsTr("This Project"), dir: true, kind: "project", size: ""});
        return panel.looked >= 0 ? rows : [];
    }
    /// Counts the times the disks have been asked after: a card goes in without a word.
    property int looked: 0
    readonly property var rows: panel.atPlaces
        ? panel.places.concat(Storage.favourites.map(f => ({
              path: f, name: f.split("/").pop() || f, dir: true, kind: "favourite", size: ""})))
        : Storage.entries

    Timer {
        interval: 3000
        repeat: true
        running: panel.visible && panel.atPlaces
        onTriggered: ++panel.looked
    }
    Connections {
        target: Storage
        function onChanged() { panel.picked = []; }
    }
    Connections {
        target: Media
        // A clip picked in the pool is the one being looked at now.
        function onCurrentChanged() { panel.picked = []; }
    }

    function pick(row, mods) {
        const path = panel.rows[row].path;
        if (mods & Qt.ControlModifier) {
            panel.picked = panel.picked.includes(path) ? panel.picked.filter(p => p !== path)
                                                       : panel.picked.concat([path]);
        } else if (mods & Qt.ShiftModifier) {
            const from = Math.max(0, panel.rows.findIndex(r => r.path === panel.anchor));
            panel.picked = panel.rows.slice(Math.min(from, row), Math.max(from, row) + 1).map(r => r.path);
        } else {
            panel.picked = [path];
        }
        if (!(mods & Qt.ShiftModifier))
            panel.anchor = path;
        Media.look(panel.rows.filter(r => !r.dir && panel.picked.includes(r.path)).map(r => r.path));
    }
    function bring(paths) { Media.takeIn(paths, Media.openBin); }

    function menuFor(item, ev, entry) {
        const at = item.mapToItem(menu, ev.x, ev.y);
        const paths = panel.picked;
        const kept = entry && Storage.favourites.includes(entry.path);
        const rows = [];
        if (entry)
            rows.push(
                {text: entry.dir ? qsTr("Add Folder as Bins") : qsTr("Add to Media Pool"),
                 enabled: Media.hasProject, action: () => panel.bring(paths)},
                {text: qsTr("Copy Into Project…"), enabled: Media.hasProject && !entry.dir,
                 action: () => importer.take(paths, Media.openBin)},
                {separator: true});
        if (entry && entry.dir)
            rows.push(
                {text: qsTr("Copy and Verify…"), action: () => copy.open(entry.path)},
                {text: kept ? qsTr("Remove From Favourites") : qsTr("Add to Favourites"),
                 enabled: entry.kind !== "disk", action: () => Storage.setFavourite(entry.path, !kept)},
                {text: qsTr("Find Missing Media Here"), enabled: Media.hasProject,
                 action: () => Media.relinkFrom(entry.path)});
        if (entry)
            rows.push({text: qsTr("Show in File Manager"), action: () => Storage.reveal(entry.path)},
                      {separator: true});
        rows.push({text: qsTr("Go to Folder…"), action: () => {
                      const to = FileDialog.directory(qsTr("Go to Folder"), Storage.folder);
                      if (to)
                          Storage.open(to);
                  }},
                  {text: qsTr("Read Again"), action: () => { ++panel.looked; Storage.refresh(); }});
        menu.popup(at.x, at.y, rows);
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.panelBackground
    }

    Rectangle {
        id: bar
        anchors { left: parent.left; right: parent.right; top: parent.top }
        height: 26
        color: Theme.c.panelHeader
        EditButton {
            id: up
            objectName: "storageUp"
            anchors { left: parent.left; leftMargin: 4; verticalCenter: parent.verticalCenter }
            icon: "left"; iconSize: 12
            enabled: !panel.atPlaces
            tip: qsTr("Up a folder")
            onClicked: Storage.up()
        }
        Text {
            anchors { left: up.right; leftMargin: 4; right: buttons.left; rightMargin: 6; verticalCenter: parent.verticalCenter }
            text: panel.atPlaces ? qsTr("Places") : Storage.folder.split("/").pop() || "/"
            font.pixelSize: 11
            font.weight: Font.DemiBold
            color: Theme.c.text
            elide: Text.ElideMiddle
            MouseArea {
                id: titleMouse
                anchors.fill: parent
                hoverEnabled: true
                onClicked: Storage.open("")
            }
            ToolTipText { text: Storage.folder; visible: titleMouse.containsMouse && !panel.atPlaces; hoverArea: titleMouse }
        }
        Row {
            id: buttons
            anchors { right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }
            EditButton {
                icon: "disk"; iconSize: 14; active: panel.atPlaces
                tip: qsTr("Disks and favourites")
                onClicked: Storage.open("")
            }
            EditButton {
                visible: !panel.atPlaces
                readonly property bool kept: Storage.favourites.includes(Storage.folder)
                icon: "star"; iconSize: 13; active: kept; activeColor: Theme.c.warning
                tip: kept ? qsTr("Remove from favourites") : qsTr("Keep this folder to hand")
                onClicked: Storage.setFavourite(Storage.folder, !kept)
            }
            EditButton {
                id: more
                icon: "more"; iconSize: 14
                tip: qsTr("More")
                onClicked: panel.menuFor(more, Qt.point(0, more.height), null)
            }
        }
    }

    MouseArea {
        id: ground
        anchors { left: parent.left; right: parent.right; top: bar.bottom; bottom: parent.bottom }
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        onPressed: { Workspace.focusPanel("media-tree"); panel.forceActiveFocus(); }
        onClicked: ev => {
            if (ev.button === Qt.RightButton)
                panel.menuFor(ground, ev, null);
            else
                panel.picked = [];
        }
    }
    ListView {
        id: list
        objectName: "storageList"
        anchors { left: parent.left; right: parent.right; top: bar.bottom; bottom: parent.bottom }
        clip: true
        model: panel.rows.length
        interactive: false
        boundsBehavior: Flickable.StopAtBounds
        NoDragScroll {}

        delegate: Rectangle {
            id: row
            required property int index
            readonly property var modelData: panel.rows[row.index] || ({path: "", name: "", kind: "", size: ""})
            objectName: "storageRow"
            readonly property string path: row.modelData.path
            readonly property bool chosen: panel.picked.includes(row.modelData.path)
            readonly property bool inPool: !row.modelData.dir && row.modelData.kind !== ""
            width: ListView.view.width
            height: row.modelData.kind === "video" || row.modelData.kind === "still" ? 38 : 22
            color: row.chosen ? Qt.alpha(Theme.c.accent, 0.28)
                 : mouse.containsMouse ? Qt.alpha(Theme.c.text, 0.08) : "transparent"

            Item {
                id: poster
                x: 8
                anchors.verticalCenter: parent.verticalCenter
                width: row.height > 30 ? 56 : 14
                height: row.height > 30 ? 32 : 14
                clip: true
                Rectangle { anchors.fill: parent; visible: row.height > 30; color: Theme.c.window }
                Image {
                    id: strip
                    readonly property real frame: strip.implicitHeight > 0
                        ? strip.height * strip.implicitWidth / strip.implicitHeight / 24 : 1
                    visible: row.modelData.kind === "video"
                    height: parent.height
                    width: strip.frame * 24
                    x: (poster.width - strip.frame) / 2 - strip.frame * (mouse.containsMouse
                        ? Math.max(0, Math.min(23, Math.floor(mouse.mouseX / row.width * 24))) : 1)
                    cache: false
                    property int artRev: 0
                    source: strip.artRev >= 0 && row.modelData.kind === "video"
                        ? Edit.clipArt(row.modelData.path, false) : ""
                    Connections {
                        target: ClipArt
                        function onReadyFor(readyPath, isAudio) {
                            if (!isAudio && readyPath === row.modelData.path)
                                strip.artRev++;
                        }
                    }
                }
                Image {
                    anchors.fill: parent
                    visible: row.modelData.kind === "still"
                    asynchronous: true
                    fillMode: Image.PreserveAspectFit
                    sourceSize.width: 120
                    source: row.modelData.kind === "still" ? Media.playUrl(row.modelData.path) : ""
                }
                EditIcon {
                    anchors.centerIn: parent
                    visible: row.height <= 30
                    name: row.modelData.kind === "audio" ? "note" : row.modelData.kind === "disk" ? "disk"
                        : row.modelData.kind === "favourite" ? "star" : "folder"
                    size: 13
                    color: row.modelData.kind === "favourite" ? Theme.c.warning : Theme.c.textMuted
                }
            }
            Text {
                anchors { left: poster.right; leftMargin: 8; right: size.left; rightMargin: 6; verticalCenter: parent.verticalCenter }
                text: row.modelData.name
                font.pixelSize: 11
                color: Theme.c.text
                elide: Text.ElideMiddle
            }
            Text {
                id: size
                anchors { right: parent.right; rightMargin: 8; verticalCenter: parent.verticalCenter }
                text: row.modelData.size
                font.pixelSize: 10
                color: Theme.c.textMuted
            }
            MouseArea {
                id: mouse
                property point from
                property bool dragged: false
                anchors.fill: parent
                hoverEnabled: true
                preventStealing: true
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                onPressed: ev => {
                    Workspace.focusPanel("media-tree");
                    panel.forceActiveFocus();
                    mouse.from = Qt.point(ev.x, ev.y);
                    mouse.dragged = false;
                }
                onPositionChanged: ev => {
                    if (!(mouse.pressedButtons & Qt.LeftButton))
                        return;
                    if (!ghost.dragging) {
                        if (Math.abs(ev.x - mouse.from.x) + Math.abs(ev.y - mouse.from.y) < 6)
                            return;
                        if (!row.chosen)
                            panel.pick(row.index, 0);
                        ghost.path = row.modelData.dir ? "" : row.modelData.path;
                        ghost.keys = panel.picked;
                        ghost.label = panel.picked.length > 1 ? qsTr("%1 items").arg(panel.picked.length)
                                                              : row.modelData.name;
                        ghost.itemSize = Qt.size(row.width, row.height);
                        ghost.grabbed = mouse.from;
                        ghost.dragging = mouse.dragged = true;
                    }
                    const p = mouse.mapToItem(ghost.parent, ev.x, ev.y);
                    ghost.x = p.x - ghost.grabbed.x;
                    ghost.y = p.y - ghost.grabbed.y;
                }
                onReleased: {
                    if (ghost.dragging) {
                        ghost.Drag.drop();
                        ghost.dragging = false;
                    }
                }
                onClicked: ev => {
                    if (mouse.dragged)
                        return;
                    if (ev.button === Qt.RightButton) {
                        if (!row.chosen)
                            panel.pick(row.index, 0);
                        panel.menuFor(mouse, ev, row.modelData);
                        return;
                    }
                    panel.pick(row.index, ev.modifiers);
                    // Looked at from where it is; nothing is brought in by looking.
                    if (!row.modelData.dir && !(ev.modifiers & (Qt.ControlModifier | Qt.ShiftModifier)))
                        Edit.openSource(row.modelData.path);
                }
                onDoubleClicked: ev => {
                    if (ev.button !== Qt.LeftButton)
                        return;
                    if (row.modelData.dir)
                        Storage.open(row.modelData.path);
                    else
                        panel.bring([row.modelData.path]);
                }
            }
        }
    }
    Text {
        anchors.centerIn: list
        visible: !panel.atPlaces && panel.rows.length === 0
        text: Storage.loading ? qsTr("Reading…") : qsTr("No media in this folder")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    PoolDragGhost {
        id: ghost
        parent: panel.Window.contentItem
        objectName: "storageDragGhost"
    }
    StripMenu {
        id: menu
        objectName: "storageMenu"
        parent: panel.Window.contentItem
        z: 40
    }
    MediaImportDialog { id: importer; objectName: "storageImport"; parent: panel.Window.contentItem }
    MediaCopyDialog { id: copy; parent: panel.Window.contentItem }
}
