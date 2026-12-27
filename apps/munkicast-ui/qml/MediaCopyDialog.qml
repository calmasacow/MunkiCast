// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// Copying a card: everything on it, to one place or several, read back and compared.
Item {
    id: dialog

    objectName: "copyDialog"
    anchors.fill: parent
    z: 30
    visible: false

    property string source: ""
    property var places: []

    function open(from) {
        dialog.source = from || "";
        dialog.visible = true;
    }
    function addPlace() {
        const to = FileDialog.directory(qsTr("Copy To"), "");
        if (to && !dialog.places.includes(to))
            dialog.places = dialog.places.concat([to]);
    }

    Keys.onEscapePressed: dialog.visible = false

    Rectangle {
        anchors.fill: parent
        color: "#000000"
        opacity: 0.4
        MouseArea { anchors.fill: parent; hoverEnabled: true; onClicked: dialog.visible = false; onWheel: ev => ev.accepted = true }
    }
    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 24, 520)
        height: Math.min(parent.height - 24, column.height + 66)
        radius: 3
        color: Theme.c.panelBackground
        border.color: Theme.c.accent
        MouseArea { anchors.fill: parent }

        Column {
            id: column
            anchors { left: parent.left; right: parent.right; top: parent.top; margins: 14 }
            spacing: 8

            Text {
                text: qsTr("Copy and Verify")
                font { pixelSize: 12; bold: true }
                color: Theme.c.text
            }
            Text {
                width: parent.width
                wrapMode: Text.WordWrap
                text: qsTr("Every file is copied, read back from each place it was written and compared with the original. A list of checksums is left with each copy.")
                font.pixelSize: 11
                color: Theme.c.textMuted
            }
            TextLine {
                width: parent.width
                labelWidth: 50
                label: qsTr("From")
                value: dialog.source
                browsable: true
                onCommitted: text => dialog.source = text
                onBrowseRequested: {
                    const from = FileDialog.directory(qsTr("Copy From"), dialog.source);
                    if (from)
                        dialog.source = from;
                }
            }
            Repeater {
                model: dialog.places
                delegate: Item {
                    id: place
                    required property int index
                    required property string modelData
                    width: column.width
                    height: 20
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        width: 54
                        text: place.index === 0 ? qsTr("To") : qsTr("and")
                        font.pixelSize: 11
                        color: Theme.c.textMuted
                    }
                    Text {
                        anchors { left: parent.left; leftMargin: 59; right: drop.left; verticalCenter: parent.verticalCenter }
                        text: place.modelData
                        font.pixelSize: 11
                        color: Theme.c.text
                        elide: Text.ElideMiddle
                    }
                    EditButton {
                        id: drop
                        anchors { right: parent.right; verticalCenter: parent.verticalCenter }
                        icon: "close"; iconSize: 10
                        tip: qsTr("Do not copy here")
                        onClicked: dialog.places = dialog.places.filter(p => p !== place.modelData)
                    }
                }
            }
            DialogButton {
                text: dialog.places.length === 0 ? qsTr("Choose Where To…") : qsTr("And Another Place…")
                onClicked: dialog.addPlace()
            }
            Repeater {
                model: Copier.jobs
                delegate: Item {
                    id: job
                    required property var modelData
                    objectName: "copyJob"
                    readonly property bool working: ["Queued", "Copying", "Checking"].includes(job.modelData.state)
                    width: column.width
                    height: 34
                    Rectangle { width: parent.width; height: 1; color: Theme.c.border }
                    Text {
                        anchors { left: parent.left; top: parent.top; topMargin: 6; right: stop.left }
                        text: job.modelData.name + " — " + ({
                            Queued: qsTr("waiting"), Copying: qsTr("copying"), Checking: qsTr("checking"),
                            Done: qsTr("done"), Failed: qsTr("failed"), Cancelled: qsTr("stopped")})[job.modelData.state]
                            + (job.modelData.detail ? ": " + job.modelData.detail : "")
                        font.pixelSize: 11
                        elide: Text.ElideMiddle
                        color: job.modelData.state === "Failed" ? Theme.c.error
                             : job.modelData.state === "Done" ? Theme.c.good : Theme.c.text
                    }
                    Rectangle {
                        visible: job.working
                        anchors { left: parent.left; right: stop.left; rightMargin: 8; bottom: parent.bottom; bottomMargin: 6 }
                        height: 3
                        radius: 1.5
                        color: Theme.c.border
                        Rectangle { width: parent.width * job.modelData.progress; height: 3; radius: 1.5; color: Theme.c.accent }
                    }
                    EditButton {
                        id: stop
                        anchors { right: parent.right; verticalCenter: parent.verticalCenter }
                        visible: job.working
                        icon: "close"; iconSize: 10
                        tip: qsTr("Stop")
                        onClicked: Copier.cancel(job.modelData.id)
                    }
                }
            }
        }
        Row {
            anchors { right: parent.right; bottom: parent.bottom; margins: 12 }
            spacing: 6
            DialogButton {
                text: qsTr("Clear Finished")
                visible: Copier.jobs.length > 0
                onClicked: Copier.clearFinished()
            }
            DialogButton { text: qsTr("Close"); onClicked: dialog.visible = false }
            DialogButton {
                objectName: "copyStart"
                text: qsTr("Copy")
                primary: true
                enabled: dialog.source !== "" && dialog.places.length > 0
                onClicked: Copier.copyFolder(dialog.source, dialog.places)
            }
        }
    }
}
