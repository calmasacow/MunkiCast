// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The thin bar between a viewer's picture and its buttons: the whole length, the marked part
/// of it, and where you are.
Item {
    id: bar

    property real total: 0
    property real position: 0
    /// -1 for unmarked.
    property real inPoint: -1
    property real outPoint: -1
    /// [{at, color}]
    property var markers: []
    property string handleName: ""
    readonly property alias pressed: mouse.pressed

    signal scrubbed(real to)

    implicitHeight: 14

    function xOf(at) {
        return bar.total > 0 ? Math.max(0, Math.min(1, at / bar.total)) * bar.width : 0;
    }

    Rectangle {
        anchors.verticalCenter: parent.verticalCenter
        width: parent.width
        height: 1
        color: Theme.c.border
    }
    Rectangle {
        readonly property real from: bar.inPoint >= 0 ? bar.inPoint : 0
        readonly property real to: bar.outPoint >= 0 ? bar.outPoint : bar.total
        visible: bar.total > 0
        anchors.verticalCenter: parent.verticalCenter
        x: bar.xOf(from)
        width: Math.max(1, bar.xOf(to) - bar.xOf(from))
        height: 1
        color: Theme.c.textMuted
    }
    Repeater {
        model: [bar.inPoint, bar.outPoint]
        delegate: Rectangle {
            required property real modelData
            required property int index
            visible: modelData >= 0 && bar.total > 0
            anchors.verticalCenter: parent ? parent.verticalCenter : undefined
            x: bar.xOf(modelData) - (index === 0 ? 0 : 2)
            width: 2
            height: 7
            color: Theme.c.text
        }
    }
    Repeater {
        model: bar.markers
        delegate: Rectangle {
            required property var modelData
            x: bar.xOf(modelData.at) - 1
            y: 1
            width: 3
            height: 4
            radius: 1
            color: modelData.color || Theme.c.warning
        }
    }
    Rectangle {
        objectName: bar.handleName
        visible: bar.total > 0
        anchors.verticalCenter: parent.verticalCenter
        x: bar.xOf(bar.position) - 1.5
        width: 3
        height: 10
        radius: 1
        color: mouse.pressed || mouse.containsMouse ? Theme.c.accent : Theme.c.text
    }
    MouseArea {
        id: mouse

        anchors.fill: parent
        anchors.topMargin: -3
        anchors.bottomMargin: -3
        preventStealing: true
        hoverEnabled: true
        onPressed: event => bar.scrubbed(Math.max(0, Math.min(1, event.x / bar.width)) * bar.total)
        onPositionChanged: event => {
            if (mouse.pressed)
                bar.scrubbed(Math.max(0, Math.min(1, event.x / bar.width)) * bar.total);
        }
    }
}
