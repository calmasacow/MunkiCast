// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// A group of the inspector's settings under a heading that folds it away, switches it off,
/// puts a key on all of it, and puts all of it back.
Column {
    id: section

    required property string title
    /// The settings in it, for the heading's own key and reset buttons.
    property var names: []
    /// Every value the inspector is showing, by name.
    property var values: ({})
    property bool canSwitch: false
    property bool on: true
    property bool canReset: section.names.length > 0
    property bool open: true
    default property alias rows: content.data

    signal switched(bool on)
    signal resetAsked

    readonly property var held: section.names.map(n => section.values[n] || ({}))

    width: parent ? parent.width : 0

    Rectangle {
        width: parent.width
        height: 1
        color: Theme.c.border
    }
    Item {
        width: parent.width
        height: 26

        // On and off: a small switch, red when what is under it counts.
        Rectangle {
            id: toggle
            objectName: "sectionSwitch"
            visible: section.canSwitch
            anchors { left: parent.left; leftMargin: 10; verticalCenter: parent.verticalCenter }
            width: 16
            height: 9
            radius: 4.5
            color: Theme.c.window
            Rectangle {
                x: section.on ? 8 : 1
                anchors.verticalCenter: parent.verticalCenter
                width: 7
                height: 7
                radius: 3.5
                color: section.on ? Theme.c.accent : Theme.c.textMuted
            }
            MouseArea {
                anchors.fill: parent
                anchors.margins: -6
                onClicked: section.switched(!section.on)
            }
        }
        Text {
            anchors { left: toggle.right; leftMargin: 8; verticalCenter: parent.verticalCenter }
            text: section.title
            font.pixelSize: 11
            font.weight: Font.DemiBold
            color: Theme.c.text
        }
        MouseArea {
            anchors { fill: parent; leftMargin: 32; rightMargin: 52 }
            onDoubleClicked: section.open = !section.open
            onClicked: section.open = !section.open
        }
        EditKey {
            anchors { right: back.left; rightMargin: 3; verticalCenter: parent.verticalCenter }
            visible: section.names.length > 0
            names: section.names
            values: section.values
        }
        EditButton {
            id: back
            anchors { right: parent.right; rightMargin: 6; verticalCenter: parent.verticalCenter }
            icon: "reset"; iconSize: 12
            visible: section.canReset
            tip: qsTr("Reset %1").arg(section.title)
            opacity: section.names.length === 0 || section.held.some(v => v.changed) ? 1 : 0.35
            onClicked: section.names.length > 0 ? Edit.resetParams(section.names)
                                                : section.resetAsked()
        }
    }
    Column {
        id: content
        width: parent.width
        visible: section.open
        opacity: section.on ? 1 : 0.45
        bottomPadding: 8
        spacing: 3
    }
}
