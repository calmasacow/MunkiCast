// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The few pages inside one panel.
Row {
    id: tabs

    required property var titles
    property int current: 0

    height: 24
    spacing: 2

    Repeater {
        model: tabs.titles
        delegate: Rectangle {
            id: tab
            required property string modelData
            required property int index

            width: name.implicitWidth + 20
            height: tabs.height
            color: tabs.current === tab.index ? Theme.c.panelHeaderActive : "transparent"
            Accessible.role: Accessible.PageTab
            Accessible.name: tab.modelData

            Rectangle {
                objectName: "tabDivider"
                anchors { left: parent.right; top: parent.top; bottom: parent.bottom; topMargin: 4; bottomMargin: 4 }
                width: 1
                visible: tabs.current !== tab.index && tabs.current !== tab.index + 1
                color: Theme.c.border
            }
            Text {
                id: name
                anchors.centerIn: parent
                text: tab.modelData
                font.pixelSize: 11
                color: tabs.current === tab.index ? Theme.c.text : Theme.c.textMuted
            }
            Rectangle {
                anchors.bottom: parent.bottom
                width: parent.width
                height: 2
                visible: tabs.current === tab.index
                color: Theme.c.accent
            }
            MouseArea {
                anchors.fill: parent
                onClicked: tabs.current = tab.index
            }
        }
    }
}
