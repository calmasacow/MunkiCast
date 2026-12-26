// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// A few words with an arrow beside them that open a menu.
Item {
    id: drop

    property string text: ""
    property color color: Theme.c.text
    /// Drawn as a field rather than as bare words.
    property bool boxed: false

    signal pressed

    implicitWidth: words.implicitWidth + 22 + (drop.boxed ? 8 : 0)
    implicitHeight: 20
    opacity: drop.enabled ? 1 : 0.4

    Rectangle {
        anchors.fill: parent
        radius: 2
        color: drop.boxed ? Theme.c.window : Theme.c.text
        opacity: drop.boxed ? 1 : mouse.containsMouse ? 0.07 : 0
    }
    Text {
        id: words
        anchors { left: parent.left; leftMargin: drop.boxed ? 7 : 4; right: arrow.left
                  rightMargin: 3; verticalCenter: parent.verticalCenter }
        text: drop.text
        font.pixelSize: 11
        color: drop.color
        elide: Text.ElideRight
    }
    EditIcon {
        id: arrow
        anchors { right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }
        name: "down"
        size: 10
        color: Theme.c.textMuted
    }
    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        onClicked: drop.pressed()
    }
}
