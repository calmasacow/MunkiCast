// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// One of the Edit page's buttons: an icon with nothing round it, grey until it is pointed at
/// and red or white while it is on.
///
/// Flat, because there are forty of them in view and forty borders is a page of boxes.
Item {
    id: button

    required property string icon
    property string tip: ""
    /// The action this stands for. Its key is added to the tip, so the tip teaches it.
    property string action: ""
    property string label: ""
    property bool active: false
    property color activeColor: Theme.c.text
    property color color: Theme.c.textMuted
    property real iconSize: 16
    /// The small arrow that says there is a menu behind this.
    property bool drop: false

    signal clicked
    signal menu

    Accessible.role: Accessible.Button
    Accessible.name: button.tip || button.label
    Accessible.onPressAction: if (button.enabled) button.clicked()

    implicitWidth: row.implicitWidth + 8
    implicitHeight: 24
    opacity: button.enabled ? 1.0 : 0.35

    Rectangle {
        anchors.fill: parent
        radius: 3
        color: Theme.c.text
        opacity: mouse.pressed ? 0.14 : mouse.containsMouse ? 0.07 : 0
    }

    Row {
        id: row

        anchors.centerIn: parent
        spacing: 5

        EditIcon {
            anchors.verticalCenter: parent.verticalCenter
            name: button.icon
            size: button.iconSize
            color: button.active ? button.activeColor
                 : mouse.containsMouse ? Theme.c.text : button.color
        }
        Text {
            anchors.verticalCenter: parent.verticalCenter
            visible: button.label !== ""
            text: button.label
            font.pixelSize: 11
            color: button.active || mouse.containsMouse ? Theme.c.text : Theme.c.textMuted
        }
        EditIcon {
            anchors.verticalCenter: parent.verticalCenter
            visible: button.drop
            name: "down"
            size: 9
            color: Theme.c.textMuted
        }
    }

    MouseArea {
        id: mouse

        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        onClicked: event => {
            if (event.button === Qt.RightButton)
                button.menu();
            else
                button.clicked();
        }
    }

    ToolTipText {
        // `revision` is read so that a rebound key is not still being taught by its old name.
        text: {
            const key = button.action === "" ? "" : Shortcuts.keyFor(
                button.action.includes(".") ? button.action : "timeline." + button.action);
            return button.tip + (key ? "  (" + key + ")" : "");
        }
        visible: mouse.containsMouse && button.tip !== ""
        hoverArea: mouse
    }
}
