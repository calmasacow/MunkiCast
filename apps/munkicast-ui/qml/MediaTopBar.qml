// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Window
import MunkiCast

/// The bar across the top of the Media page: which panels are open, and what is missing.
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
        Panel { panel: "media-tree"; icon: "disk"; label: qsTr("Media Storage") }
        Panel { panel: "media-table"; icon: "pool"; label: qsTr("Media Pool") }
        EditButton {
            objectName: "copyCard"
            anchors.verticalCenter: parent.verticalCenter
            icon: "append"; iconSize: 13; label: qsTr("Copy and Verify")
            tip: qsTr("Copy a camera card, and prove the copy")
            active: Copier.busy; activeColor: Theme.c.accent
            onClicked: copy.open("")
        }
    }
    Text {
        anchors.centerIn: parent
        text: Media.hasProject ? Document.projectName : qsTr("No project")
        font.pixelSize: 12
        font.weight: Font.DemiBold
        color: Theme.c.text
    }
    Row {
        anchors { right: parent.right; rightMargin: 6; top: parent.top; bottom: parent.bottom }
        spacing: 4
        EditButton {
            objectName: "findMissing"
            anchors.verticalCenter: parent.verticalCenter
            visible: Media.offlineCount > 0
            icon: "link"; iconSize: 13
            color: Theme.c.error
            label: Media.offlineCount === 1 ? qsTr("1 clip offline") : qsTr("%1 clips offline").arg(Media.offlineCount)
            tip: qsTr("Look through a folder for the missing files")
            onClicked: {
                const from = FileDialog.directory(qsTr("Look for Missing Media In"), "");
                if (from)
                    Media.relinkFrom(from);
            }
        }
        Panel { panel: "export-queue"; icon: "index"; label: qsTr("Queue") }
        Panel { panel: "media-details"; icon: "inspector"; label: qsTr("Metadata") }
    }
    MediaCopyDialog { id: copy; parent: bar.Window.contentItem }
    Connections {
        target: Media
        enabled: bar.visible
        function onAsked(what) {
            if (what === "copy-card")
                copy.open("");
        }
    }
}
