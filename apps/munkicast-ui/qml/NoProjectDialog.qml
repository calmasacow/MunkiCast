// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// Said when something needs a project and none is open, with the two ways to have one.
Item {
    id: dialog

    required property ProjectDialog projectDialog

    objectName: "noProjectDialog"
    anchors.fill: parent
    z: 300
    visible: false
    focus: visible

    function open() {
        dialog.visible = true;
        dialog.forceActiveFocus();
    }
    function close() { dialog.visible = false; }

    Keys.onEscapePressed: dialog.close()

    Rectangle {
        anchors.fill: parent
        color: "#000000"
        opacity: 0.45
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            hoverEnabled: true
            onWheel: wheel => { wheel.accepted = true; }
        }
    }
    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 48, 400)
        height: words.height + buttons.height + 48
        color: Theme.c.panelBackground
        border.color: Theme.c.accent
        radius: 3

        Column {
            id: words
            anchors { left: parent.left; right: parent.right; top: parent.top; margins: 16 }
            spacing: 8
            Text {
                text: qsTr("No project is open")
                font { pixelSize: 14; bold: true }
                color: Theme.c.text
            }
            Text {
                width: parent.width
                wrapMode: Text.WordWrap
                text: qsTr("Timelines are kept in a project. Open one, or make a new one, first.")
                font.pixelSize: 11
                color: Theme.c.textMuted
            }
        }
        Row {
            id: buttons
            anchors { right: parent.right; bottom: parent.bottom; margins: 16 }
            spacing: 8
            DialogButton {
                objectName: "noProjectCancel"
                text: qsTr("Cancel")
                onClicked: dialog.close()
            }
            DialogButton {
                objectName: "noProjectOpen"
                text: qsTr("Open Project")
                onClicked: {
                    const dir = FileDialog.directory(qsTr("Open Project"), "");
                    if (dir && Document.openProject(dir))
                        dialog.close();
                }
            }
            DialogButton {
                objectName: "noProjectNew"
                text: qsTr("New Project")
                primary: true
                onClicked: {
                    dialog.close();
                    dialog.projectDialog.open();
                }
            }
        }
    }
}
