// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The row under a viewer: go to the start, backwards, stop, forwards, go to the end, loop.
///
/// The same row on both, so a hand that knows one knows the other. `leading` and `trailing` are the
/// viewer's own buttons, either side.
Item {
    id: row

    property real rate: 0
    property bool looping: false
    property bool canLoop: true
    default property alias leading: leftRow.data
    property alias trailing: rightRow.data

    /// "first", "reverse", "stop", "play", "last" or "loop".
    signal pressed(string verb)

    implicitHeight: 28

    Row {
        id: leftRow
        anchors { left: parent.left; leftMargin: 6; verticalCenter: parent.verticalCenter }
        spacing: 2
    }
    Row {
        id: deck

        readonly property real room: row.width - leftRow.width - rightRow.width - 20
        x: Math.max(leftRow.x + leftRow.width + 4,
                    Math.min((row.width - width) / 2,
                             row.width - rightRow.width - 8 - width))
        anchors.verticalCenter: parent.verticalCenter
        spacing: deck.room > 200 ? 5 : 0

        EditButton {
            icon: "first"; tip: qsTr("Go to the first frame  (Home)"); iconSize: 14
            onClicked: row.pressed("first")
        }
        EditButton {
            icon: "reverse"; tip: qsTr("Play backwards  (J)"); iconSize: 14
            active: row.rate < 0; activeColor: Theme.c.accent
            onClicked: row.pressed("reverse")
        }
        EditButton {
            icon: "stop"; tip: qsTr("Stop  (K)"); iconSize: 13
            onClicked: row.pressed("stop")
        }
        EditButton {
            icon: "play"; tip: qsTr("Play  (Space)"); iconSize: 14
            active: row.rate > 0; activeColor: Theme.c.accent
            onClicked: row.pressed("play")
        }
        EditButton {
            icon: "last"; tip: qsTr("Go to the last frame  (End)"); iconSize: 14
            onClicked: row.pressed("last")
        }
        EditButton {
            visible: row.canLoop
            icon: "loop"; tip: qsTr("Loop"); iconSize: 14
            active: row.looping; activeColor: Theme.c.accent
            onClicked: row.pressed("loop")
        }
        Text {
            anchors.verticalCenter: parent.verticalCenter
            visible: row.rate !== 0 && Math.abs(row.rate) !== 1
            text: Math.abs(row.rate) + "×"
            font.pixelSize: 10
            color: Theme.c.accent
        }
    }
    Row {
        id: rightRow
        anchors { right: parent.right; rightMargin: 6; verticalCenter: parent.verticalCenter }
        spacing: 2
    }
}
