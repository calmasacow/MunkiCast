// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// Asked when the window is closed while a recording or a stream is running.
Item {
    id: confirm

    objectName: "quitConfirm"
    anchors.fill: parent
    visible: false
    focus: visible

    signal confirmed

    function open() {
        confirm.visible = true;
        confirm.forceActiveFocus();
    }

    Keys.onEscapePressed: confirm.visible = false

    Rectangle { anchors.fill: parent; color: Theme.c.window; opacity: 0.55 }
    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        onClicked: confirm.visible = false
        onWheel: wheel => wheel.accepted = true
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 80, 400)
        height: body.height + 28
        color: Theme.c.panelBackground
        border.width: 1
        border.color: Theme.c.warning
        radius: 3
        MouseArea { anchors.fill: parent }

        Column {
            id: body
            anchors { left: parent.left; right: parent.right; top: parent.top; margins: 14 }
            spacing: 10
            Text {
                width: parent.width
                text: Preview.recording && Preview.streaming ? qsTr("You are streaming and recording")
                    : Preview.streaming ? qsTr("You are streaming") : qsTr("You are recording")
                font { pixelSize: 12; bold: true }
                color: Theme.c.text
            }
            Text {
                width: parent.width
                text: qsTr("Closing MunkiCast ends it.")
                font.pixelSize: 11
                color: Theme.c.textMuted
                wrapMode: Text.WordWrap
            }
            Row {
                spacing: 8
                DialogButton {
                    objectName: "quitCancel"
                    text: qsTr("Keep Running"); primary: true
                    onClicked: confirm.visible = false
                }
                DialogButton {
                    objectName: "quitAccept"
                    text: qsTr("End and Close")
                    onClicked: {
                        confirm.visible = false;
                        confirm.confirmed();
                    }
                }
            }
        }
    }
}
