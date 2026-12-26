// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// One line of the inspector: what it is, its controls, its key, and the way back.
Item {
    id: row

    required property string label
    /// The settings on this line. More than one for a pair, X and Y.
    property var names: []
    property var values: ({})
    /// Whether it can be put back; the settings that are named know that for themselves.
    property bool canReset: row.names.length > 0
    property bool changed: row.names.some(n => (row.values[n] || ({})).changed === true)
    property bool keys: row.names.length > 0
    default property alias controls: holder.data
    readonly property alias room: holder

    signal resetAsked

    width: parent ? parent.width : 0
    implicitHeight: Math.max(20, holder.childrenRect.height)

    Text {
        id: caption
        anchors { left: parent.left; leftMargin: 8 }
        width: Math.min(92, row.width * 0.3)
        height: 20
        horizontalAlignment: Text.AlignRight
        verticalAlignment: Text.AlignVCenter
        text: row.label
        font.pixelSize: 11
        color: Theme.c.textMuted
        elide: Text.ElideRight
    }
    Item {
        id: holder
        anchors { left: caption.right; leftMargin: 8; right: key.left; rightMargin: 4 }
        height: childrenRect.height
    }
    EditKey {
        id: key
        anchors { right: back.left; rightMargin: 3; top: parent.top; topMargin: 1 }
        visible: row.keys
        names: row.names
        values: row.values
    }
    EditButton {
        id: back
        anchors { right: parent.right; rightMargin: 6; top: parent.top; topMargin: -2 }
        icon: "reset"; iconSize: 12
        visible: row.canReset
        opacity: row.changed ? 1 : 0.35
        tip: qsTr("Reset")
        onClicked: row.names.length > 0 ? Edit.resetParams(row.names) : row.resetAsked()
    }
}
