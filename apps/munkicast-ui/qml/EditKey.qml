// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The diamond beside a setting: red when there is a key on it here, with an arrow either side
/// to the ones before and after.
Item {
    id: key

    required property var names
    property var values: ({})
    readonly property var held: key.names.map(n => key.values[n] || ({}))
    readonly property bool animated: key.held.some(v => v.animated)
    readonly property bool keyed: key.held.length > 0 && key.held.some(v => v.keyed)

    implicitWidth: 34
    implicitHeight: 18

    EditIcon {
        visible: key.animated
        anchors { left: parent.left; verticalCenter: parent.verticalCenter }
        name: "left"; size: 10
        color: Theme.c.textMuted
        MouseArea {
            anchors.fill: parent; anchors.margins: -3
            onClicked: Edit.stepKey(key.names[0], false)
        }
    }
    EditIcon {
        anchors.centerIn: parent
        name: key.keyed || !key.animated ? "keyframe" : "keyframe-empty"
        size: 10
        color: key.keyed ? Theme.c.accent : key.animated ? Theme.c.text : Theme.c.textMuted
        MouseArea {
            id: spot
            objectName: "key-" + key.names[0]
            anchors.fill: parent; anchors.margins: -4
            hoverEnabled: true
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onClicked: event => {
                if (event.button === Qt.LeftButton) {
                    Edit.toggleKeys(key.names);
                    return;
                }
                if (!key.keyed)
                    return;
                const now = (key.held.find(v => v.keyed) || ({})).ease;
                menus.show(spot, 0, 14, [
                    [qsTr("Linear"), "linear"], [qsTr("Ease In and Out"), "smooth"],
                    [qsTr("Ease In"), "in"], [qsTr("Ease Out"), "out"], [qsTr("Hold"), "hold"]
                ].map(e => ({text: e[0], checked: now === e[1], action: () => {
                    for (const n of key.names)
                        Edit.setKeyEase(n, e[1]);
                }})));
            }
        }
    }
    EditIcon {
        visible: key.animated
        anchors { right: parent.right; verticalCenter: parent.verticalCenter }
        name: "right"; size: 10
        color: Theme.c.textMuted
        MouseArea {
            anchors.fill: parent; anchors.margins: -3
            onClicked: Edit.stepKey(key.names[0], true)
        }
    }
    ToolTipText {
        text: key.keyed ? qsTr("Take the keyframe off. Right-click for its curve")
                        : qsTr("Put a keyframe here")
        visible: spot.containsMouse
        hoverArea: spot
    }
    EditMenus { id: menus; home: key }
}
