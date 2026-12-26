// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Window
import MunkiCast

/// The media pool: the bins a project's media is organised into, and what is in them.
///
/// Two kinds of bin, and the difference is worth knowing. Clips, Recordings and Graphics are
/// *system* bins -- each is a window onto the project folder of that name, so a file copied
/// in there by any means at all is simply in the pool, with no import step. A bin the
/// operator makes holds references to files wherever they are, which is what makes it an
/// arrangement rather than a second copy of the disk.
Item {
    id: panel

    /// Showing a folder's files rather than the folders themselves.
    // Held by Media, not here: the panel is rebuilt when the Edit tab is left, and a
    // flag of its own came back false, dropping the operator out of the bin they were in.
    readonly property bool inFolder: Media.openBin !== ""
    /// Tiles or rows. A grid reads faster for pictures, a list for names and lengths.
    property bool grid: true
    /// Narrow, the list of bins gives its room to what is in them.
    readonly property bool roomy: panel.width > 270
    readonly property var place: Media.bins.find(b => b.id === Media.openBin) || null
    /// Counts the pictures that have been made, which is what an address read once waits on.
    property int pictures: 0

    Connections {
        target: ClipArt
        function onReady() { ++panel.pictures; }
    }

    /// The one drag in flight, driven by whichever row was pressed.
    ///
    /// A property rather than a component per row: Qt drags an item by moving it, so the
    /// thing being dragged has to be a real item with somewhere to go.
    readonly property var poolDragState: QtObject {
        property string path: ""
        property point from: Qt.point(0, 0)
        property bool active: false
        /// True from the moment a drag passes the threshold until the click that follows the
        /// release has been swallowed, so a drag does not also open the file.
        property bool wasDrag: false

        function press(filePath, label, at, from, local) {
            poolDragState.path = filePath;
            poolDragState.from = at;
            poolDragState.active = false;
            poolDragState.wasDrag = false;
            poolDrag.label = label;
            poolDrag.path = filePath;
            poolDrag.itemSize = Qt.size(from.width, from.height);
            poolDrag.grabbed = local;
        }

        function move(at) {
            if (poolDragState.path === "")
                return;
            if (!poolDragState.active) {
                const dx = at.x - poolDragState.from.x;
                const dy = at.y - poolDragState.from.y;
                if (dx * dx + dy * dy < 36)
                    return; // inside the threshold: still a click
                poolDragState.active = true;
                poolDragState.wasDrag = true;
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
        }
    }

    /// Open the pool's menu. `bin` is the one under the pointer, or null for empty space.
    function showMenu(from, ev, bin) {
        const at = from.mapToItem(poolMenu, ev.x, ev.y);
        const rows = [
            {text: qsTr("New Bin…"), action: function() { newBin.open(); }},
            {text: qsTr("Import Media…"),
             enabled: Media.hasProject,
             action: function() { importer.open(bin ? bin.id : Media.openBin); }}
        ];
        if (bin && !bin.system) {
            rows.push({separator: true});
            rows.push({text: qsTr("Rename “%1”…").arg(bin.name),
                       action: function() { renameBin.open(bin.id, bin.name); }});
            rows.push({text: qsTr("Remove “%1”").arg(bin.name),
                       action: function() { Media.removeBin(bin.id); }});
        } else if (bin && bin.system) {
            rows.push({separator: true});
            // Said rather than silently left out: an operator who right-clicks Recordings
            // and finds no Rename should know it is deliberate.
            rows.push({text: qsTr("“%1” is one of the project's own folders").arg(bin.name),
                       enabled: false});
        }
        poolMenu.popup(at.x, at.y, rows);
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.panelBackground
    }

    MouseArea {
        anchors.fill: parent
        z: -2
        onPressed: event => { Workspace.focusPanel("edit-bins"); event.accepted = false; }
    }

    // ---- the bar: which bin, how it is shown, and a search ----
    Rectangle {
        id: bar

        anchors { left: parent.left; right: parent.right; top: parent.top }
        height: 26
        color: Theme.c.panelHeader

        EditButton {
            id: up
            anchors { left: parent.left; leftMargin: 4; verticalCenter: parent.verticalCenter }
            icon: "left"; iconSize: 12
            tip: qsTr("Back to the project's folders")
            enabled: panel.inFolder
            onClicked: Media.closeBin()
        }
        Text {
            anchors { left: up.right; leftMargin: 4; right: tools.left; rightMargin: 6
                      verticalCenter: parent.verticalCenter }
            visible: !searchBox.visible
            text: panel.place ? panel.place.name : qsTr("Master")
            font.pixelSize: 11
            font.weight: Font.DemiBold
            color: Theme.c.text
            elide: Text.ElideRight
        }
        Rectangle {
            id: searchBox
            anchors { left: up.right; leftMargin: 4; right: tools.left; rightMargin: 6
                      verticalCenter: parent.verticalCenter }
            visible: tools.searching
            height: 18
            radius: 2
            color: Theme.c.window
            border.width: search.activeFocus ? 1 : 0
            border.color: Theme.c.accent

            TextInput {
                id: search
                anchors { fill: parent; leftMargin: 6; rightMargin: 6 }
                verticalAlignment: TextInput.AlignVCenter
                font.pixelSize: 11
                color: Theme.c.text
                selectByMouse: true
                clip: true
                onTextChanged: Media.filter = text
                Keys.onEscapePressed: { search.text = ""; tools.searching = false; }

                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    visible: search.text === ""
                    text: qsTr("Search")
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                }
            }
        }
        Row {
            id: tools
            property bool searching: false
            anchors { right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }
            EditButton {
                icon: "grid"; iconSize: 14; active: panel.grid
                tip: qsTr("Show as thumbnails")
                onClicked: panel.grid = true
            }
            EditButton {
                icon: "list"; iconSize: 14; active: !panel.grid
                tip: qsTr("Show as a list")
                onClicked: panel.grid = false
            }
            EditButton {
                icon: "search"; iconSize: 14; active: tools.searching
                tip: qsTr("Search this bin")
                onClicked: {
                    tools.searching = !tools.searching;
                    search.text = "";
                    if (tools.searching)
                        search.forceActiveFocus();
                }
            }
            EditButton {
                id: more
                icon: "more"; iconSize: 14
                tip: qsTr("New bin, or import media")
                onClicked: panel.showMenu(more, Qt.point(0, more.height), panel.place)
            }
        }
    }

    component Place: Rectangle {
        id: place
        property string name
        property bool current: false
        property int depth: 0
        property int count: -1
        property string icon: ""
        signal chosen
        signal asked(var item, var event)
        width: parent ? parent.width : 0
        height: 20
        color: place.current ? Theme.c.panelHeaderActive : placeMouse.containsMouse ? Qt.alpha(Theme.c.text, 0.08) : "transparent"
        EditIcon {
            x: 6 + place.depth * 10
            anchors.verticalCenter: parent.verticalCenter
            visible: place.icon !== ""
            name: place.icon || "down"
            size: 10
            color: Theme.c.textMuted
        }
        Text {
            anchors { left: parent.left; leftMargin: 20 + place.depth * 10; right: number.left
                      rightMargin: 4; verticalCenter: parent.verticalCenter }
            text: place.name
            font.pixelSize: 11
            color: Theme.c.text
            elide: Text.ElideRight
        }
        Text {
            id: number
            anchors { right: parent.right; rightMargin: 6; verticalCenter: parent.verticalCenter }
            text: place.count >= 0 ? place.count : ""
            font.pixelSize: 10
            color: Theme.c.textMuted
        }
        MouseArea {
            id: placeMouse
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onClicked: event => {
                if (event.button === Qt.RightButton)
                    place.asked(placeMouse, event);
                else
                    place.chosen();
            }
        }
    }

    // ---- the bins, and the project's timelines ----
    Item {
        id: side

        anchors { left: parent.left; top: bar.bottom; bottom: parent.bottom }
        width: panel.roomy ? Math.max(96, Math.min(150, panel.width * 0.28)) : 0
        visible: panel.roomy
        clip: true

        Column {
            id: binList
            width: parent.width
            topPadding: 4

            Place {
                name: qsTr("Master")
                icon: "down"
                current: !panel.inFolder
                onChosen: Media.closeBin()
                onAsked: (item, event) => panel.showMenu(item, event, null)
            }
            Repeater {
                model: Media.bins
                delegate: Place {
                    required property var modelData
                    name: modelData.name
                    depth: 1
                    count: modelData.items
                    current: modelData.id === Media.openBin
                    onChosen: Media.openBinById(modelData.id)
                    onAsked: (item, event) => panel.showMenu(item, event, modelData)
                }
            }
        }
        // Right-clicking below the bins asks about the pool as a whole.
        MouseArea {
            id: sideMouse
            anchors { left: parent.left; right: parent.right; top: binList.bottom; bottom: parent.bottom }
            z: -1
            acceptedButtons: Qt.RightButton
            onClicked: event => panel.showMenu(sideMouse, event, null)
        }
        Rectangle {
            anchors { right: parent.right; top: parent.top; bottom: parent.bottom }
            width: 1
            color: Theme.c.border
        }
    }

    // ---- the bins as folders, at the top of the pool ----
    Flickable {
        id: folders

        anchors { left: side.right; right: parent.right; top: bar.bottom; bottom: timelinesHeader.top }
        visible: !panel.inFolder
        clip: true
        contentHeight: folderFlow.height
        boundsBehavior: Flickable.StopAtBounds

        NoDragScroll {}

        Flow {
            id: folderFlow

            width: folders.width
            padding: 8
            spacing: 8

            Repeater {
                model: Media.bins

                delegate: Item {
                    id: tile

                    objectName: "binTile"
                    required property var modelData

                    width: 92
                    height: 78

                    Rectangle {
                        anchors.fill: parent
                        radius: 3
                        color: tileMouse.containsMouse ? Qt.alpha(Theme.c.text, 0.08) : "transparent"
                    }

                    // A folder, drawn: two rectangles say it as well as any picture.
                    Item {
                        id: glyph

                        anchors { horizontalCenter: parent.horizontalCenter; top: parent.top
                                  topMargin: 8 }
                        width: 52
                        height: 38

                        Rectangle {
                            width: 22
                            height: 8
                            radius: 2
                            color: Qt.tint(Theme.c.textMuted, Qt.alpha(Theme.c.window, 0.25))
                        }
                        Rectangle {
                            anchors.bottom: parent.bottom
                            width: parent.width
                            height: 33
                            radius: 2
                            color: Theme.c.textMuted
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
                        // Not an arrow function: `this` inside one is not the MouseArea, so
                        // the menu could not work out where it had been opened and never
                        // appeared.
                        onClicked: function(ev) {
                            if (ev.button === Qt.RightButton) {
                                panel.showMenu(tileMouse, ev, tile.modelData);
                                return;
                            }
                            Media.openBinById(tile.modelData.id);
                        }
                    }

                    ToolTipText {
                        text: tile.modelData.system
                              ? qsTr("%1 — the project's own folder; anything copied into it appears here")
                                    .arg(tile.modelData.name)
                              : qsTr("%1 — right-click to rename or remove")
                                    .arg(tile.modelData.name)
                        visible: tileMouse.containsMouse
                        hoverArea: tileMouse
                    }
                }
            }
        }
    }

    // Right-clicking anywhere in the pool opens its menu, not only within a few pixels of a
    // bin. This sits under everything else, so the bins and the files take their own
    // right-clicks first and this one gets the rest.
    MouseArea {
        id: emptyMouse

        objectName: "poolEmptySpace"

        anchors { left: side.right; right: parent.right; top: bar.bottom; bottom: timelinesHeader.top }
        z: -1
        acceptedButtons: Qt.RightButton
        onClicked: function(ev) { panel.showMenu(emptyMouse, ev, panel.place); }
    }

    // ---- a bin's files ----
    Loader {
        anchors { left: side.right; right: parent.right; top: bar.bottom; bottom: timelinesHeader.top }
        visible: panel.inFolder
        active: panel.inFolder
        sourceComponent: panel.grid ? gridView : listView
    }

    function fileMenu(item, ev, path) {
        const at = item.mapToItem(poolMenu, ev.x, ev.y);
        const add = verb => () => { Edit.openSource(path); Edit.perform(verb); };
        poolMenu.popup(at.x, at.y, [
            {text: qsTr("Open in Source Viewer"), action: () => Edit.openSource(path)},
            {separator: true},
            {text: qsTr("Insert Selected Clip to Timeline"), enabled: Edit.hasTimeline, action: add("insert")},
            {text: qsTr("Append Selected Clip to Timeline"), enabled: Edit.hasTimeline, action: add("append")},
            {separator: true},
            {text: qsTr("New Bin…"), action: () => newBin.open()},
            {text: qsTr("Import Media…"), enabled: Media.hasProject,
             action: () => importer.open(Media.openBin)}
        ]);
    }

    /// The press, the drag and the menu, the same on a tile as on a row.
    component FileMouse: MouseArea {
        id: fileMouse
        required property string path
        required property string name

        // Kept from the panel stack's own gestures once a drag is under way.
        preventStealing: true
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        // The drag is run by the panel: one ghost, moved in panel coordinates. A ghost per row
        // was tried and cannot work -- Qt drags an item by moving it, and a one-pixel item
        // inside a delegate has nowhere to be moved to.
        onPressed: ev => {
            if (ev.button === Qt.LeftButton)
                panel.poolDragState.press(fileMouse.path, fileMouse.name,
                                          fileMouse.mapToItem(panel, ev.x, ev.y),
                                          fileMouse, Qt.point(ev.x, ev.y));
        }
        onPositionChanged: ev => {
            if (fileMouse.pressed)
                panel.poolDragState.move(fileMouse.mapToItem(panel, ev.x, ev.y));
        }
        onReleased: panel.poolDragState.release()
        // Into the Source viewer, not onto the timeline. A clip is looked at and marked up
        // before any of it is used; appending the whole of it because someone double-clicked
        // is an edit they did not ask for.
        onClicked: ev => {
            if (ev.button === Qt.RightButton)
                panel.fileMenu(fileMouse, ev, fileMouse.path);
            else if (!panel.poolDragState.wasDrag)
                Edit.openSource(fileMouse.path);
        }
        onDoubleClicked: ev => { if (ev.button === Qt.LeftButton) Edit.openSource(fileMouse.path); }
    }

    Component {
        id: gridView

        GridView {
            id: files
            clip: true
            model: Media
            // Not flicked: a flick takes the press a drag needs (ADR-0039). The wheel
            // comes back through NoDragScroll.
            interactive: false
            cellWidth: Math.floor(files.width / Math.max(1, Math.floor(files.width / 92)))
            // The picture at its usual shape, and a line for the name.
            cellHeight: Math.round((files.cellWidth - 10) * 9 / 16) + 26
            topMargin: 6
            boundsBehavior: Flickable.StopAtBounds

            NoDragScroll {}

            delegate: Item {
                id: gtile

                objectName: "poolFileRow"

                required property int index
                required property string path
                required property string name
                required property string duration
                readonly property bool current: Edit.source.path === gtile.path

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

                    Image {
                        id: strip
                        readonly property int shown: !gridMouse.containsMouse ? 1
                            : Math.max(0, Math.min(23, Math.floor(gridMouse.mouseX / gtile.width * 24)))
                        readonly property real frame: strip.implicitHeight > 0
                            ? strip.height * strip.implicitWidth / strip.implicitHeight / 24 : 1
                        height: Math.min(poster.height, poster.width * 9 / 16)
                        width: strip.frame * 24
                        x: (poster.width - strip.frame) / 2 - strip.shown * strip.frame
                        y: (poster.height - strip.height) / 2
                        cache: false
                        source: panel.pictures >= 0 ? Edit.clipArt(gtile.path, false) : ""
                    }
                    // Only the one frame shows, whatever shape the clip is.
                    Rectangle {
                        width: Math.max(0, (poster.width - strip.frame) / 2)
                        height: parent.height
                        color: Theme.c.window
                    }
                    Rectangle {
                        anchors.right: parent.right
                        width: Math.max(0, (poster.width - strip.frame) / 2)
                        height: parent.height
                        color: Theme.c.window
                    }
                    EditIcon {
                        anchors.centerIn: parent
                        visible: strip.status !== Image.Ready
                        // A note for sound; anything else is on its way.
                        readonly property bool sound: /\.(wav|mp3|flac|aac|m4a|ogg|opus|aiff?)$/i.test(gtile.path)
                        name: sound ? "note" : "pool"; size: 20
                        color: sound ? Theme.c.good : Theme.c.textMuted
                    }
                    Rectangle {
                        visible: gridMouse.containsMouse && strip.status === Image.Ready
                        x: gridMouse.mouseX - 5
                        width: 1
                        height: parent.height
                        color: Theme.c.accent
                    }
                    Text {
                        anchors { right: parent.right; bottom: parent.bottom; margins: 3 }
                        visible: gridMouse.containsMouse
                        text: gtile.duration
                        font.pixelSize: 9
                        color: "#ffffff"
                        style: Text.Outline
                        styleColor: "#000000"
                    }
                }
                Rectangle {
                    anchors { fill: poster; margins: -1 }
                    color: "transparent"
                    visible: gtile.current || gridMouse.containsMouse
                    border.width: gtile.current ? 2 : 1
                    border.color: gtile.current ? Theme.c.accent : Theme.c.textMuted
                }
                Text {
                    anchors { top: poster.bottom; topMargin: 4; horizontalCenter: parent.horizontalCenter }
                    width: parent.width - 10
                    horizontalAlignment: Text.AlignHCenter
                    text: gtile.name
                    font.pixelSize: 10
                    color: Theme.c.text
                    elide: Text.ElideMiddle
                }
                FileMouse {
                    id: gridMouse
                    path: gtile.path
                    name: gtile.name
                }
            }
        }
    }

    Component {
        id: listView

        ListView {
            id: fileList
            clip: true
            model: Media
            interactive: false
            boundsBehavior: Flickable.StopAtBounds

            NoDragScroll {}

            delegate: Rectangle {
                id: file

                objectName: "poolFileRow"
                required property int index
                required property string path
                required property string name
                required property string duration

                width: ListView.view.width
                height: 20
                color: Edit.source.path === file.path ? Theme.c.panelHeaderActive
                     : fileMouse.containsMouse ? Qt.alpha(Theme.c.text, 0.08)
                     : file.index % 2 ? Qt.alpha(Theme.c.text, 0.03) : "transparent"

                Text {
                    anchors { left: parent.left; leftMargin: 10; right: length.left; rightMargin: 6
                              verticalCenter: parent.verticalCenter }
                    text: file.name
                    font.pixelSize: 11
                    color: Theme.c.text
                    elide: Text.ElideMiddle
                }
                Text {
                    id: length
                    anchors { right: parent.right; rightMargin: 10; verticalCenter: parent.verticalCenter }
                    text: file.duration
                    font.pixelSize: 10
                    color: Theme.c.textMuted
                }
                FileMouse {
                    id: fileMouse
                    path: file.path
                    name: file.name
                }
            }
        }
    }

    Text {
        anchors.centerIn: folders
        width: folders.width - 40
        visible: panel.inFolder && Media.count === 0
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.WordWrap
        text: tools.searching && search.text !== "" ? qsTr("Nothing called that in this bin")
            : qsTr("No clips in this bin. Right-click to import some.")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    // ---- the project's timelines, always in view ----
    Rectangle {
        id: timelinesHeader

        anchors { left: side.right; right: parent.right; bottom: timelines.top }
        height: 22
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
            onClicked: newTimeline.open()
        }
    }

    TimelineDialog {
        id: newTimeline
        parent: panel.Window.contentItem
    }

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

    /// Asking for one line of text. Small enough to live here rather than be a component:
    /// naming a bin is the only thing it does.
    Item {
        id: newBin

        objectName: "newBinPrompt"
        anchors.fill: parent
        z: 30
        visible: false

        property string value: ""

        function open() {
            newBin.value = "";
            newBin.visible = true;
            newBinField.forceActiveFocus();
        }

        function accept() {
            const made = Media.createBin(newBin.value);
            if (made !== "") {
                newBin.visible = false;
                Media.openBinById(made);
            }
        }

        Rectangle {
            anchors.fill: parent
            color: "#000000"
            opacity: 0.4
            MouseArea { anchors.fill: parent; onClicked: newBin.visible = false }
        }

        Rectangle {
            anchors.centerIn: parent
            width: Math.min(parent.width - 24, 300)
            height: 96
            radius: 3
            color: Theme.c.panelBackground
            border.color: Theme.c.accent
            MouseArea { anchors.fill: parent; onClicked: {} }

            Text {
                id: newBinTitle
                anchors { left: parent.left; top: parent.top; margins: 12 }
                text: qsTr("New Bin")
                font { pixelSize: 12; bold: true }
                color: Theme.c.text
            }

            TextLine {
                id: newBinField
                objectName: "newBinField"
                anchors { left: parent.left; right: parent.right; top: newBinTitle.bottom
                          margins: 12 }
                labelWidth: 50
                label: qsTr("Name")
                value: newBin.value
                commitOnEdit: true
                onCommitted: newValue => newBin.value = newValue
            }

            Row {
                anchors { right: parent.right; bottom: parent.bottom; margins: 10 }
                spacing: 6
                DialogButton { text: qsTr("Cancel"); onClicked: newBin.visible = false }
                DialogButton {
                    objectName: "newBinAccept"
                    text: qsTr("Create")
                    primary: true
                    enabled: newBin.value.trim() !== ""
                    onClicked: newBin.accept()
                }
            }
        }
    }

    Item {
        id: renameBin

        anchors.fill: parent
        z: 30
        visible: false

        property string binId: ""
        property string value: ""

        function open(id, name) {
            renameBin.binId = id;
            renameBin.value = name;
            renameBin.visible = true;
            renameField.forceActiveFocus();
        }

        Rectangle {
            anchors.fill: parent
            color: "#000000"
            opacity: 0.4
            MouseArea { anchors.fill: parent; onClicked: renameBin.visible = false }
        }

        Rectangle {
            anchors.centerIn: parent
            width: Math.min(parent.width - 24, 300)
            height: 96
            radius: 3
            color: Theme.c.panelBackground
            border.color: Theme.c.accent
            MouseArea { anchors.fill: parent; onClicked: {} }

            Text {
                id: renameTitle
                anchors { left: parent.left; top: parent.top; margins: 12 }
                text: qsTr("Rename Bin")
                font { pixelSize: 12; bold: true }
                color: Theme.c.text
            }

            TextLine {
                id: renameField
                anchors { left: parent.left; right: parent.right; top: renameTitle.bottom
                          margins: 12 }
                labelWidth: 50
                label: qsTr("Name")
                value: renameBin.value
                commitOnEdit: true
                onCommitted: newValue => renameBin.value = newValue
            }

            Row {
                anchors { right: parent.right; bottom: parent.bottom; margins: 10 }
                spacing: 6
                DialogButton { text: qsTr("Cancel"); onClicked: renameBin.visible = false }
                DialogButton {
                    text: qsTr("Rename")
                    primary: true
                    enabled: renameBin.value.trim() !== ""
                    onClicked: {
                        if (Media.renameBin(renameBin.binId, renameBin.value))
                            renameBin.visible = false;
                    }
                }
            }
        }
    }

    MediaImportDialog { id: importer }

    ListView {
        id: timelines

        anchors { left: side.right; right: parent.right; bottom: parent.bottom }
        height: Math.min(contentHeight, panel.height * 0.3)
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
                onClicked: Edit.openTimeline(row.modelData.id)
            }
        }
    }
}
