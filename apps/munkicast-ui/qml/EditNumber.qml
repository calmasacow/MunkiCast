// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// A number in a dark box: dragged sideways to change it, double-clicked to type it.
Rectangle {
    id: box

    property real value: 0
    property int decimals: 3
    property real minimum: -1e9
    property real maximum: 1e9
    /// What one pixel of a drag is worth.
    property real pace: 0.01
    property string suffix: ""
    /// The value as it is written, when that is not just the number.
    property string shown: box.value.toFixed(box.decimals) + box.suffix
    readonly property bool typing: entry.visible

    signal moved(real value)
    signal released

    implicitWidth: 58
    implicitHeight: 18
    radius: 2
    color: Theme.c.window
    border.width: entry.visible || mouse.pressed ? 1 : 0
    border.color: Theme.c.accent
    clip: true

    Text {
        anchors.fill: parent
        anchors.rightMargin: 5
        visible: !entry.visible
        horizontalAlignment: Text.AlignRight
        verticalAlignment: Text.AlignVCenter
        text: box.shown
        font.pixelSize: 11
        color: Theme.c.text
        opacity: box.enabled ? 1 : 0.4
    }

    MouseArea {
        id: mouse

        property real from: 0
        property real began: 0
        property bool dragged: false

        anchors.fill: parent
        enabled: !entry.visible
        preventStealing: true
        cursorShape: Qt.SizeHorCursor
        onPressed: event => {
            mouse.from = event.x;
            mouse.began = box.value;
            mouse.dragged = false;
        }
        onPositionChanged: event => {
            if (!mouse.pressed || (!mouse.dragged && Math.abs(event.x - mouse.from) < 3))
                return;
            mouse.dragged = true;
            const fine = event.modifiers & Qt.ShiftModifier ? 0.1 : 1;
            const to = mouse.began + (event.x - mouse.from) * box.pace * fine;
            box.moved(Math.max(box.minimum, Math.min(box.maximum, to)));
        }
        onReleased: if (mouse.dragged) box.released()
        onDoubleClicked: {
            entry.text = box.value.toFixed(box.decimals);
            entry.visible = true;
            entry.forceActiveFocus();
            entry.selectAll();
        }
    }

    TextInput {
        id: entry

        anchors.fill: parent
        anchors.rightMargin: 5
        visible: false
        horizontalAlignment: Text.AlignRight
        verticalAlignment: Text.AlignVCenter
        font.pixelSize: 11
        color: Theme.c.text
        selectionColor: Theme.c.accent
        selectByMouse: true

        function put() {
            // Typed as a sum or with a comma, it still means what it says.
            const typed = parseFloat(entry.text.replace(",", "."));
            // The keyboard is given back: a field that is gone would still be taking Ctrl+Z.
            entry.visible = false;
            box.forceActiveFocus();
            if (!isNaN(typed) && typed !== box.value) {
                box.moved(Math.max(box.minimum, Math.min(box.maximum, typed)));
                box.released();
            }
        }
        onAccepted: entry.put()
        onActiveFocusChanged: if (!entry.activeFocus && entry.visible) entry.put()
        Keys.onEscapePressed: { entry.visible = false; box.forceActiveFocus(); }
    }
}
