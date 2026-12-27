// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// Asking for one line of text, over the panel that asked.
Item {
    id: prompt

    /// Where the keyboard goes when this is done with it.
    property Item home
    property string title: ""
    property string verb: qsTr("OK")
    property string value: ""
    property string fieldName: ""
    property string acceptName: ""
    /// Given the text. Says whether that will do; the prompt stays up if it will not.
    property var then: null

    anchors.fill: parent
    z: 30
    visible: false

    // Out of sight a field still has the keyboard, and Delete would go on being typed into it.
    onVisibleChanged: if (!prompt.visible && prompt.home) prompt.home.forceActiveFocus()

    function open(value, then) {
        prompt.value = value;
        prompt.then = then;
        prompt.visible = true;
        field.edit();
    }

    function accept() {
        if (prompt.value.trim() !== "" && prompt.then && prompt.then(prompt.value) !== false)
            prompt.visible = false;
    }

    Rectangle {
        anchors.fill: parent
        color: "#000000"
        opacity: 0.4
        MouseArea { anchors.fill: parent; hoverEnabled: true; onClicked: prompt.visible = false; onWheel: ev => ev.accepted = true }
    }
    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 24, 300)
        height: 96
        radius: 3
        color: Theme.c.panelBackground
        border.color: Theme.c.accent
        MouseArea { anchors.fill: parent }

        Text {
            id: title
            anchors { left: parent.left; top: parent.top; margins: 12 }
            text: prompt.title
            font { pixelSize: 12; bold: true }
            color: Theme.c.text
        }
        TextLine {
            id: field
            objectName: prompt.fieldName
            anchors { left: parent.left; right: parent.right; top: title.bottom; margins: 12 }
            labelWidth: 50
            label: qsTr("Name")
            value: prompt.value
            commitOnEdit: true
            onCommitted: text => prompt.value = text
            Keys.onReturnPressed: prompt.accept()
            Keys.onEnterPressed: prompt.accept()
            Keys.onEscapePressed: prompt.visible = false
        }
        Row {
            anchors { right: parent.right; bottom: parent.bottom; margins: 10 }
            spacing: 6
            DialogButton { text: qsTr("Cancel"); onClicked: prompt.visible = false }
            DialogButton {
                objectName: prompt.acceptName
                text: prompt.verb
                primary: true
                enabled: prompt.value.trim() !== ""
                onClicked: prompt.accept()
            }
        }
    }
}
