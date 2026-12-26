// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Window
import MunkiCast

/// The Effects Library: transitions, titles, generators and effects, to be dragged onto the
/// timeline or double-clicked onto what is picked.
///
/// The effects are the renderer's own catalogue, which the show's Filters dialog draws from
/// too: an effect that works on a source works on a clip.
Item {
    id: panel

    property string section: "video-transitions"
    property string search: ""
    property bool searching: false
    /// Read again when the project's graphics could have changed.
    property var all: Edit.library()
    readonly property var stars: Preferences.editPage.favorites || []

    readonly property var tree: [
        {name: qsTr("Toolbox"), depth: 0, id: ""},
        {name: qsTr("Video Transitions"), depth: 1, id: "video-transitions"},
        {name: qsTr("Audio Transitions"), depth: 1, id: "audio-transitions"},
        {name: qsTr("Titles"), depth: 1, id: "titles"},
        {name: qsTr("Generators"), depth: 1, id: "generators"},
        {name: qsTr("Effects"), depth: 0, id: "effects"},
        {name: qsTr("Video Effects"), depth: 1, id: "video-effects"},
        {name: qsTr("Audio Effects"), depth: 1, id: "audio-effects"},
        {name: qsTr("Favorites"), depth: 0, id: "favorites"}
    ]
    readonly property var rows: {
        const wanted = panel.search.trim().toLowerCase();
        let found = panel.all.filter(e => wanted !== "" ? e.title.toLowerCase().includes(wanted)
            : panel.section === "favorites" ? panel.stars.includes(e.kind + ":" + e.type)
            : panel.section === "effects" ? e.kind === "effect"
            : e.section === panel.section);
        const out = [];
        let group = null;
        for (const e of found) {
            const heading = panel.section !== "effects" ? e.group
                : e.section === "audio-effects" ? qsTr("Audio") : qsTr("Video");
            if (heading !== group) {
                out.push({heading: heading, audio: e.section.startsWith("audio")});
                group = heading;
            }
            out.push(Object.assign({audio: e.section.startsWith("audio")}, e));
        }
        return out;
    }

    function star(entry) {
        const id = entry.kind + ":" + entry.type;
        const now = panel.stars.slice();
        const at = now.indexOf(id);
        if (at >= 0) now.splice(at, 1); else now.push(id);
        Preferences.setEditPage("favorites", now);
    }

    Connections {
        target: Media
        function onFolderChanged() { panel.all = Edit.library(); }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.panelBackground
    }
    MouseArea {
        anchors.fill: parent
        onPressed: event => { Workspace.focusPanel("edit-effects"); event.accepted = false; }
    }

    EditMenus { id: menus; home: panel }

    Rectangle {
        id: bar
        anchors { left: parent.left; right: parent.right; top: parent.top }
        height: 26
        color: Theme.c.panelHeader

        Text {
            anchors { left: parent.left; leftMargin: 10; verticalCenter: parent.verticalCenter }
            visible: !panel.searching
            text: (panel.tree.find(t => t.id === panel.section) || ({})).name || ""
            font.pixelSize: 11
            font.weight: Font.DemiBold
            color: Theme.c.text
        }
        TextInput {
            id: query
            objectName: "effectsSearch"
            anchors { left: parent.left; leftMargin: 10; right: glass.left; rightMargin: 6
                      verticalCenter: parent.verticalCenter }
            visible: panel.searching
            color: Theme.c.text
            font.pixelSize: 11
            clip: true
            onTextChanged: panel.search = text
            Keys.onEscapePressed: { text = ""; panel.searching = false; }
            Text {
                visible: query.text === ""
                text: qsTr("Search")
                font.pixelSize: 11
                color: Theme.c.textMuted
            }
        }
        EditButton {
            id: glass
            anchors { right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }
            icon: "search"; iconSize: 14; tip: qsTr("Search")
            active: panel.searching
            onClicked: {
                panel.searching = !panel.searching;
                query.text = "";
                if (panel.searching)
                    query.forceActiveFocus();
            }
        }
    }

    ListView {
        id: places
        anchors { left: parent.left; top: bar.bottom; bottom: parent.bottom; topMargin: 4 }
        width: Math.max(96, Math.min(130, panel.width * 0.38))
        clip: true
        interactive: contentHeight > height
        boundsBehavior: Flickable.StopAtBounds
        model: panel.tree
        delegate: Rectangle {
            id: place
            required property var modelData
            readonly property bool current: panel.search === "" && place.modelData.id !== ""
                                            && panel.section === place.modelData.id
            objectName: "library-" + place.modelData.id
            width: places.width
            height: 20
            color: place.current ? Theme.c.panelHeaderActive : "transparent"
            EditIcon {
                x: 6 + place.modelData.depth * 6
                anchors.verticalCenter: parent.verticalCenter
                visible: place.modelData.depth === 0
                name: place.modelData.id === "favorites" ? "star" : "down"
                size: 9
                color: Theme.c.textMuted
            }
            Text {
                anchors { left: parent.left; leftMargin: 18 + place.modelData.depth * 8
                          right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }
                text: place.modelData.name
                font.pixelSize: 11
                color: place.current ? Theme.c.text : Theme.c.textMuted
                elide: Text.ElideRight
            }
            MouseArea {
                anchors.fill: parent
                enabled: place.modelData.id !== ""
                onClicked: { query.text = ""; panel.section = place.modelData.id; }
            }
        }
    }
    Rectangle {
        anchors { left: places.right; top: bar.bottom; bottom: parent.bottom }
        width: 1
        color: Theme.c.border
    }

    ListView {
        id: list

        objectName: "effectsList"
        anchors { left: places.right; leftMargin: 1; right: parent.right; top: bar.bottom
                  bottom: parent.bottom }
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        model: panel.rows

        NoDragScroll {}

        delegate: Item {
            id: row

            required property var modelData
            required property int index
            readonly property bool heading: row.modelData.heading !== undefined
            readonly property bool starred:
                panel.stars.includes(row.modelData.kind + ":" + row.modelData.type)
            /// The one a key puts on: every library has a transition that is the usual one.
            readonly property bool standard: row.modelData.kind === "transition"
                                             && row.modelData.type === "cross-dissolve"

            objectName: row.heading ? "effectsHeading" : "effectRow"
            width: list.width
            height: row.heading ? 26 : 24

            Text {
                visible: row.heading
                anchors { left: parent.left; leftMargin: 10; bottom: parent.bottom; bottomMargin: 5 }
                text: row.modelData.heading || ""
                font.pixelSize: 11
                color: Theme.c.textMuted
            }
            Rectangle {
                visible: row.heading
                anchors { left: parent.left; right: parent.right; bottom: parent.bottom
                          leftMargin: 8; rightMargin: 8 }
                height: 1
                color: Theme.c.border
            }
            Rectangle {
                visible: !row.heading
                anchors { fill: parent; leftMargin: 6; rightMargin: 6; topMargin: 1; bottomMargin: 1 }
                radius: 2
                color: over.containsMouse ? Qt.alpha(Theme.c.text, 0.08) : "transparent"

                Rectangle {
                    visible: row.standard
                    width: 2
                    height: parent.height - 6
                    anchors.verticalCenter: parent.verticalCenter
                    color: Theme.c.accent
                }
                EditIcon {
                    id: mark
                    anchors { left: parent.left; leftMargin: 7; verticalCenter: parent.verticalCenter }
                    name: row.modelData.kind === "transition" || row.modelData.kind === "audio-transition"
                          ? "transition" : row.modelData.kind === "title" ? "title"
                          : row.modelData.kind === "graphic" ? "picture"
                          : row.modelData.kind === "generator" ? "pool" : "effects"
                    size: 13
                    color: Theme.c.textMuted
                }
                Text {
                    anchors { left: mark.right; leftMargin: 8; right: favorite.left; rightMargin: 4
                              verticalCenter: parent.verticalCenter }
                    text: row.modelData.title || ""
                    font.pixelSize: 11
                    color: Theme.c.text
                    elide: Text.ElideRight
                }
                MouseArea {
                    id: over

                    property point from
                    property bool carried: false

                    anchors.fill: parent
                    enabled: !row.heading
                    hoverEnabled: true
                    preventStealing: true
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    onPressed: event => {
                        Workspace.focusPanel("edit-effects");
                        over.from = Qt.point(event.x, event.y);
                        over.carried = false;
                    }
                    onPositionChanged: event => {
                        if (!(over.pressedButtons & Qt.LeftButton))
                            return;
                        if (!over.carried
                                && Math.hypot(event.x - over.from.x, event.y - over.from.y) < 6)
                            return;
                        const p = over.mapToItem(ghost.parent, event.x, event.y);
                        ghost.x = p.x - 12;
                        ghost.y = p.y - 11;
                        if (!over.carried) {
                            over.carried = true;
                            ghost.effect = {kind: row.modelData.kind, type: row.modelData.type};
                            ghost.title = row.modelData.title;
                            ghost.carried = true;
                        }
                    }
                    onReleased: {
                        if (over.carried) {
                            ghost.Drag.drop();
                            ghost.carried = false;
                        }
                    }
                    onCanceled: ghost.carried = false
                    onClicked: event => {
                        if (event.button === Qt.RightButton)
                            menus.show(over, event.x, event.y, [
                                {text: qsTr("Add to Timeline"), enabled: Edit.hasTimeline,
                                 action: () => Edit.addFromLibrary(row.modelData.kind, row.modelData.type)},
                                {text: row.starred ? qsTr("Remove from Favorites")
                                                   : qsTr("Add to Favorites"),
                                 action: () => panel.star(row.modelData)}]);
                    }
                    onDoubleClicked: event => {
                        if (event.button === Qt.LeftButton)
                            Edit.addFromLibrary(row.modelData.kind, row.modelData.type);
                    }
                }
                EditIcon {
                    id: favorite
                    anchors { right: parent.right; rightMargin: 7; verticalCenter: parent.verticalCenter }
                    visible: row.starred || over.containsMouse || starMouse.containsMouse
                    name: "star"
                    size: 11
                    color: row.starred ? Theme.c.accent : Theme.c.textMuted
                    MouseArea {
                        id: starMouse
                        anchors { fill: parent; margins: -4 }
                        hoverEnabled: true
                        onClicked: panel.star(row.modelData)
                    }
                }
            }
        }

        Text {
            anchors.centerIn: parent
            visible: list.count === 0
            text: panel.search !== "" ? qsTr("Nothing called that")
                                      : qsTr("Star an effect to keep it here")
            font.pixelSize: 11
            color: Theme.c.textMuted
        }
    }

    // What is being carried, on the window so that it is not cut off at the panel's edge.
    Rectangle {
        id: ghost

        objectName: "effectGhost"
        property var effect: ({})
        property string title: ""
        property bool carried: false

        parent: panel.Window.contentItem
        z: 9100
        visible: ghost.carried
        width: name.implicitWidth + 24
        height: 22
        radius: 2
        color: Theme.c.panelHeaderActive
        opacity: 0.92
        border.width: 1
        border.color: Theme.c.accent
        Text {
            id: name
            anchors.centerIn: parent
            text: ghost.title
            font.pixelSize: 11
            color: Theme.c.text
        }
        Drag.active: ghost.carried
        Drag.keys: ["application/x-munkicast-effect"]
        Drag.hotSpot.x: 12
        Drag.hotSpot.y: 11
        Drag.dragType: Drag.Internal
    }
}
