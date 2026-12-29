// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// Asked before a timeline is deleted, from the Media Pool, from its tab or by the Delete key.
Item {
    id: confirm

    objectName: "timelineDelete"
    anchors.fill: parent
    visible: false
    focus: visible

    property string path: ""
    property var facts: ({})

    Connections {
        target: Edit
        function onDialogRequested(what, id) {
            if (what !== "delete-timeline")
                return;
            confirm.path = id;
            confirm.facts = Edit.timelineFacts(id);
            confirm.visible = true;
            confirm.forceActiveFocus();
        }
    }

    function go() {
        confirm.visible = false;
        Edit.deleteTimeline(confirm.path);
    }

    Keys.onEscapePressed: confirm.visible = false
    Keys.onReturnPressed: confirm.go()
    Keys.onEnterPressed: confirm.go()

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
                text: qsTr("Delete the timeline “%1”?").arg(confirm.facts.name || "")
                font { pixelSize: 12; bold: true }
                color: Theme.c.text
                wrapMode: Text.WordWrap
            }
            Text {
                width: parent.width
                visible: (confirm.facts.usedIn || []).length > 0
                text: qsTr("It is a compound clip in %1, and will be missing there.")
                      .arg((confirm.facts.usedIn || []).join(", "))
                font.pixelSize: 11
                color: Theme.c.warning
                wrapMode: Text.WordWrap
            }
            Text {
                width: parent.width
                text: (confirm.facts.file !== confirm.facts.name
                       ? qsTr("The Media Pool lists it as “%1”. ").arg(confirm.facts.file || "") : "")
                      + qsTr("It goes to the Trash. The clips it was made from are not touched.")
                font.pixelSize: 11
                color: Theme.c.textMuted
                wrapMode: Text.WordWrap
            }
            Row {
                anchors.right: parent.right
                spacing: 8
                DialogButton {
                    objectName: "timelineDeleteCancel"
                    text: qsTr("Cancel")
                    onClicked: confirm.visible = false
                }
                DialogButton {
                    objectName: "timelineDeleteAccept"
                    text: qsTr("Delete"); primary: true
                    onClicked: confirm.go()
                }
            }
        }
    }
}
