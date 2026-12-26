// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// One of a track header's switches: an icon, or a letter in a box for the ones known by it.
Item {
    id: flag
    required property string icon
    required property string tip
    required property bool on
    property string letter: ""
    property color lit: Theme.c.text
    signal clicked

    width: 19
    height: 17
    objectName: "trackFlag"

    EditIcon {
        anchors.centerIn: parent
        visible: flag.letter === ""
        name: flag.icon
        size: 14
        color: flag.on ? flag.lit : Theme.c.textMuted
    }
    Rectangle {
        anchors.centerIn: parent
        visible: flag.letter !== ""
        width: 15
        height: 14
        radius: 2
        color: flag.on ? flag.lit : "transparent"
        border.width: 1
        border.color: flag.on ? flag.lit : Theme.c.textMuted
        Text {
            anchors.centerIn: parent
            text: flag.letter
            font.pixelSize: 9
            font.weight: Font.DemiBold
            color: flag.on ? Theme.c.window : Theme.c.textMuted
        }
    }
    MouseArea {
        id: flagMouse
        anchors.fill: parent
        hoverEnabled: true
        onClicked: flag.clicked()
    }
    ToolTipText {
        text: flag.tip
        visible: flagMouse.containsMouse
        hoverArea: flagMouse
    }
}
