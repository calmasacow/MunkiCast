// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// A thin line and a small round handle: every slider on the Edit page.
Item {
    id: slider

    property real from: 0
    property real to: 1
    property real value: 0
    /// Where a double click puts it.
    property real home: slider.from
    /// The value the line is filled from. A pan is filled from its middle.
    property real origin: slider.from
    readonly property bool pressed: mouse.pressed

    signal moved(real value)
    signal released

    implicitWidth: 90
    implicitHeight: 16

    function share(v) {
        return slider.to === slider.from ? 0
             : Math.max(0, Math.min(1, (v - slider.from) / (slider.to - slider.from)));
    }

    Rectangle {
        anchors.verticalCenter: parent.verticalCenter
        x: 5
        width: parent.width - 10
        height: 2
        radius: 1
        color: Theme.c.border
    }
    Rectangle {
        readonly property real a: slider.share(slider.origin)
        readonly property real b: slider.share(slider.value)
        anchors.verticalCenter: parent.verticalCenter
        x: 5 + Math.min(a, b) * (parent.width - 10)
        width: Math.abs(b - a) * (parent.width - 10)
        height: 2
        color: Theme.c.textMuted
    }
    Rectangle {
        anchors.verticalCenter: parent.verticalCenter
        x: slider.share(slider.value) * (parent.width - 10)
        width: 10
        height: 10
        radius: 5
        color: mouse.pressed || mouse.containsMouse ? Theme.c.accent : Theme.c.text
    }
    MouseArea {
        id: mouse

        anchors.fill: parent
        hoverEnabled: true
        preventStealing: true

        function put(x) {
            const share = Math.max(0, Math.min(1, (x - 5) / (slider.width - 10)));
            slider.moved(slider.from + share * (slider.to - slider.from));
        }
        onPressed: event => mouse.put(event.x)
        onPositionChanged: event => { if (mouse.pressed) mouse.put(event.x); }
        onReleased: slider.released()
        onDoubleClicked: { slider.moved(slider.home); slider.released(); }
    }
}
