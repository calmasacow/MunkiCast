// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// Everything is done in a project, so without one this asks for one and cannot be closed. On a
/// collection named on the command line it is only asked for by what needs it.
Item {
    id: dialog

    required property ProjectDialog projectDialog

    objectName: "noProjectDialog"
    anchors.fill: parent
    z: 300
    visible: (dialog.asked || dialog.required) && !dialog.projectDialog.visible
    focus: visible

    readonly property bool required: Document.needsProject
    property bool asked: false
    property string error: ""

    function open() { dialog.asked = true; }
    function close() { dialog.asked = false; }
    function make() {
        dialog.close();
        dialog.projectDialog.open();
    }

    onVisibleChanged: if (visible) dialog.forceActiveFocus()
    Component.onCompleted: if (visible) dialog.forceActiveFocus()
    Connections {
        target: Document
        enabled: dialog.visible
        function onNotice(text) { dialog.error = text; }
    }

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
        height: words.height + buttons.height + 52
        color: Theme.c.panelBackground
        border.color: Theme.c.accent
        radius: 3

        Column {
            id: words
            anchors { left: parent.left; right: parent.right; top: parent.top; margins: 16 }
            spacing: 8
            Text {
                text: dialog.required ? qsTr("Open or make a project") : qsTr("No project is open")
                font { pixelSize: 14; bold: true }
                color: Theme.c.text
            }
            Text {
                width: parent.width
                wrapMode: Text.WordWrap
                text: dialog.required
                    ? qsTr("Timelines, recordings and encoder settings are kept in a project. It can use any global scene collection.")
                    : qsTr("Timelines are kept in a project. Open one, or make a new one, first.")
                font.pixelSize: 11
                color: Theme.c.textMuted
            }
            Text {
                objectName: "noProjectError"
                width: parent.width
                visible: dialog.error !== ""
                wrapMode: Text.Wrap
                text: dialog.error
                font.pixelSize: 11
                color: Theme.c.warning
            }
            Repeater {
                model: dialog.required ? Document.recentProjects.slice(0, 5) : []
                delegate: DialogButton {
                    required property var modelData
                    objectName: "noProjectRecent"
                    width: words.width
                    text: modelData.name
                    onClicked: Document.openProject(modelData.path)
                }
            }
        }
        Row {
            id: buttons
            anchors { right: parent.right; bottom: parent.bottom; margins: 16 }
            spacing: 8
            DialogButton {
                objectName: "noProjectCancel"
                visible: !dialog.required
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
                onClicked: dialog.make()
            }
        }
    }
}
