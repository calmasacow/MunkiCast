// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The bar across the top of the Edit page: which panels are open, either side of what is
/// being worked on.
Rectangle {
    id: bar

    color: Theme.c.panelHeader
    implicitHeight: 28

    component Panel: EditButton {
        id: key
        required property string panel
        objectName: "toggle-" + key.panel
        anchors.verticalCenter: parent ? parent.verticalCenter : undefined
        iconSize: 13
        // `revision` is read so that this follows a panel closed some other way.
        active: Workspace.revision >= 0 && Workspace.layoutHasPanel(key.panel)
        onClicked: Workspace.togglePanel(key.panel)
    }

    Row {
        anchors { left: parent.left; leftMargin: 6; top: parent.top; bottom: parent.bottom }
        spacing: 4
        Panel { panel: "edit-bins"; icon: "pool"; label: qsTr("Media Pool") }
        Panel { panel: "edit-effects"; icon: "effects"; label: qsTr("Effects Library") }
        Panel { panel: "edit-index"; icon: "index"; label: qsTr("Edit Index") }
    }
    Row {
        anchors.centerIn: parent
        spacing: 12
        Text {
            objectName: "editPageTitle"
            text: Media.hasProject ? Document.projectName : qsTr("No project")
            font.pixelSize: 12
            font.weight: Font.DemiBold
            color: Theme.c.text
        }
        Text {
            anchors.verticalCenter: parent.verticalCenter
            visible: Edit.dirty
            text: qsTr("Edited")
            font.pixelSize: 11
            color: Theme.c.textMuted
        }
    }
    Row {
        anchors { right: parent.right; rightMargin: 6; top: parent.top; bottom: parent.bottom }
        spacing: 4
        // An export at work: how far, and a click to stop it.
        Item {
            id: working
            objectName: "exportProgress"
            readonly property var job: Media.queue.find(j => j.state === "Running") || null
            visible: !!working.job
            width: 120
            height: parent.height
            Rectangle {
                anchors { left: parent.left; right: stop.left; rightMargin: 6
                          verticalCenter: parent.verticalCenter }
                height: 4
                radius: 2
                color: Theme.c.window
                Rectangle {
                    width: parent.width * (working.job ? working.job.progress : 0)
                    height: 4
                    radius: 2
                    color: Theme.c.accent
                }
            }
            EditButton {
                id: stop
                anchors { right: parent.right; verticalCenter: parent.verticalCenter }
                icon: "close"; iconSize: 10
                tip: working.job ? qsTr("Stop exporting %1").arg(working.job.name) : ""
                onClicked: Media.cancelJob(working.job.id)
            }
        }
        EditButton {
            objectName: "quickExport"
            anchors.verticalCenter: parent.verticalCenter
            icon: "append"; iconSize: 13; label: qsTr("Quick Export")
            tip: qsTr("Export the timeline as a file"); action: "deliver"
            enabled: Edit.hasTimeline
            onClicked: Edit.perform("deliver")
        }
        Panel { panel: "edit-audio"; icon: "mixer"; label: qsTr("Mixer") }
        Panel { panel: "edit-properties"; icon: "inspector"; label: qsTr("Inspector") }
    }
}
