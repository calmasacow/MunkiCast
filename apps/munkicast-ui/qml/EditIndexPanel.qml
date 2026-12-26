// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The Edit Index: every clip on the timeline as a list, and every marker. Click one to go
/// to it.
Item {
    id: panel

    property bool markers: false
    property var rows: []

    function read() {
        if (!panel.visible)
            return;
        panel.rows = !Edit.hasTimeline ? [] : panel.markers ? Edit.markers() : Edit.editIndex();
    }
    Component.onCompleted: panel.read()
    onVisibleChanged: panel.read()
    onMarkersChanged: panel.read()
    Connections {
        target: Edit
        function onChanged() { panel.read(); }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.panelBackground
    }

    EditMenus { id: menus; home: panel }

    readonly property var columns: panel.markers
        ? [[qsTr("Position"), "code", 78], [qsTr("Name"), "name", 110], [qsTr("Notes"), "note", 0]]
        : [["#", "", 26], [qsTr("Track"), "track", 36], [qsTr("Name"), "name", 0],
           [qsTr("Start"), "startCode", 72], [qsTr("End"), "endCode", 72],
           [qsTr("Duration"), "lengthCode", 72]]
    function widthOf(column) {
        if (column[2] > 0)
            return column[2];
        let used = 0;
        for (const c of panel.columns)
            used += c[2];
        return Math.max(90, panel.width - used - 8);
    }

    Row {
        id: head
        x: 4
        height: 24
        Repeater {
            model: panel.columns
            delegate: Text {
                required property var modelData
                width: panel.widthOf(modelData)
                height: 24
                leftPadding: 4
                verticalAlignment: Text.AlignVCenter
                text: modelData[0]
                font.pixelSize: 10
                color: Theme.c.textMuted
                elide: Text.ElideRight
            }
        }
    }
    EditButton {
        anchors { right: parent.right; rightMargin: 2; verticalCenter: head.verticalCenter }
        icon: "more"; iconSize: 14
        tip: qsTr("What to list")
        onClicked: menus.show(this, 0, height, [
            {text: qsTr("Clips"), checked: !panel.markers, action: () => panel.markers = false},
            {text: qsTr("Markers"), checked: panel.markers, action: () => panel.markers = true}])
    }
    ListView {
        id: list
        objectName: "editIndexList"
        anchors { left: parent.left; right: parent.right; top: head.bottom; bottom: parent.bottom }
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        model: panel.rows

        NoDragScroll {}

        delegate: Rectangle {
            id: row
            required property var modelData
            required property int index
            objectName: "editIndexRow"
            width: list.width
            height: 20
            color: Edit.selection.includes(row.modelData.id) ? Theme.c.panelHeaderActive
                 : row.index % 2 ? Qt.alpha(Theme.c.text, 0.03) : "transparent"
            Row {
                x: 4
                Repeater {
                    model: panel.columns
                    delegate: Text {
                        required property var modelData
                        required property int index
                        width: panel.widthOf(modelData)
                        height: 20
                        leftPadding: 4
                        verticalAlignment: Text.AlignVCenter
                        text: modelData[1] === "" ? row.index + 1
                            : modelData[1] === "code" ? Edit.timecode(row.modelData.at || 0)
                            : row.modelData[modelData[1]] || ""
                        font.pixelSize: 10
                        font.features: ({"tnum": 1})
                        color: Theme.c.text
                        elide: Text.ElideRight
                    }
                }
            }
            MouseArea {
                anchors.fill: parent
                onClicked: {
                    Edit.setPlayhead(panel.markers ? row.modelData.at : row.modelData.start);
                    if (!panel.markers)
                        Edit.selectClip(row.modelData.trackId, row.modelData.id);
                }
                onDoubleClicked: if (panel.markers) Edit.dialogRequested("marker", row.modelData.id)
            }
        }
    }
    Text {
        anchors.centerIn: parent
        visible: panel.rows.length === 0
        text: !Edit.hasTimeline ? qsTr("No timeline open")
            : panel.markers ? qsTr("No markers") : qsTr("Nothing on the timeline")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }
}
