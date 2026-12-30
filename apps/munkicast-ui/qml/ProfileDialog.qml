// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// Making, renaming and removing a profile, from the Profile menu.
Item {
    id: dialog

    objectName: "profileDialog"
    anchors.fill: parent
    visible: false
    focus: visible

    property string mode: "new"
    property string name: ""
    property bool copy: false
    property string error: ""

    function open(mode) {
        dialog.mode = mode;
        dialog.name = mode === "duplicate" ? qsTr("%1 Copy").arg(Document.profileName)
                    : mode === "rename" ? Document.profileName : "";
        // The first one is most often made to keep what is there already.
        dialog.copy = mode === "duplicate" || Document.profiles.length === 0;
        dialog.error = "";
        dialog.visible = true;
        if (mode === "remove")
            dialog.forceActiveFocus();
        else
            field.edit();
    }
    function go() {
        dialog.error = "";
        if (dialog.mode === "remove" ? Document.removeProfile()
            : dialog.mode === "rename" ? Document.renameProfile(dialog.name)
            : Document.createProfile(dialog.name, dialog.copy))
            dialog.visible = false;
    }

    Connections {
        target: Document
        enabled: dialog.visible
        function onNotice(text) { dialog.error = text; }
    }

    Keys.onEscapePressed: dialog.visible = false
    Keys.onReturnPressed: dialog.go()
    Keys.onEnterPressed: dialog.go()

    Rectangle { anchors.fill: parent; color: Theme.c.window; opacity: 0.55 }
    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        onClicked: dialog.visible = false
        onWheel: wheel => wheel.accepted = true
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 80, 420)
        height: body.height + 28
        color: Theme.c.panelBackground
        border.width: 1
        border.color: dialog.mode === "remove" ? Theme.c.warning : Theme.c.accent
        radius: 3
        MouseArea { anchors.fill: parent }

        Column {
            id: body
            anchors { left: parent.left; right: parent.right; top: parent.top; margins: 14 }
            spacing: 10
            Text {
                width: parent.width
                text: ({new: qsTr("New Profile"), duplicate: qsTr("Duplicate Profile"),
                        rename: qsTr("Rename Profile"),
                        remove: qsTr("Remove the profile “%1”?").arg(Document.profileName)})[dialog.mode]
                font { pixelSize: 12; bold: true }
                color: Theme.c.text
                wrapMode: Text.WordWrap
            }
            Text {
                width: parent.width
                visible: dialog.mode !== "rename"
                text: dialog.mode === "remove"
                    ? (Document.profiles.length > 1
                       ? qsTr("Its encoders and destinations are deleted, and another profile is used. This cannot be undone. Stream keys stay in the system keyring.")
                       : qsTr("Its encoders and destinations are deleted, and scene collections go back to their own. This cannot be undone. Stream keys stay in the system keyring."))
                    : qsTr("A profile keeps the encoders, destinations and stream keys, whichever scene collection is open, and opens the one it was last used with.")
                font.pixelSize: 11
                color: Theme.c.textMuted
                wrapMode: Text.WordWrap
            }
            TextLine {
                id: field
                objectName: "profileName"
                visible: dialog.mode !== "remove"
                width: parent.width
                labelWidth: 50
                label: qsTr("Name")
                value: dialog.name
                commitOnEdit: true
                onCommitted: text => dialog.name = text
                Keys.onReturnPressed: dialog.go()
                Keys.onEnterPressed: dialog.go()
                Keys.onEscapePressed: dialog.visible = false
            }
            CheckLabel {
                objectName: "profileCopy"
                visible: dialog.mode === "new"
                text: qsTr("Start with the encoders and destinations there are now")
                checked: dialog.copy
                onToggled: dialog.copy = !dialog.copy
            }
            Text {
                width: parent.width
                visible: dialog.error !== ""
                text: dialog.error
                font.pixelSize: 11
                color: Theme.c.warning
                wrapMode: Text.WordWrap
            }
            Row {
                anchors.right: parent.right
                spacing: 8
                DialogButton { text: qsTr("Cancel"); onClicked: dialog.visible = false }
                DialogButton {
                    objectName: "profileAccept"
                    text: ({new: qsTr("Create"), duplicate: qsTr("Duplicate"),
                            rename: qsTr("Rename"), remove: qsTr("Remove")})[dialog.mode]
                    primary: true
                    enabled: dialog.mode === "remove" || dialog.name.trim() !== ""
                    onClicked: dialog.go()
                }
            }
        }
    }
}
