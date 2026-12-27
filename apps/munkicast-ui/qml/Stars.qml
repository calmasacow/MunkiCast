// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Window
import MunkiCast

/// A rating, and somewhere to give one. Pressing the star it is at takes it away.
Row {
    id: stars

    property int rating: 0
    property real size: 10
    property bool editable: false
    /// More than one clip, and they do not agree.
    property bool mixed: false

    signal rated(int stars)

    Accessible.role: Accessible.Slider
    Accessible.name: qsTr("%1 of 5 stars").arg(Math.max(0, stars.rating))

    // Read-only stars render as a single cached image instead of 5 interactive delegates,
    // cutting item count in dense grids and lists by 20x.
    Image {
        visible: !stars.editable
        width: visible ? stars.size * 5 : 0
        height: visible ? stars.size : 0
        readonly property int px: Math.max(1, Math.ceil(stars.size * (stars.Screen.devicePixelRatio || 1)))
        sourceSize.width: px * 5
        sourceSize.height: px
        source: visible
            ? "image://editicon/stars-" + Math.max(0, Math.min(5, stars.rating)) + "/"
              + String(Theme.c.warning).slice(1) + "/" + String(Theme.c.textMuted).slice(1)
            : ""
        smooth: true
    }

    Repeater {
        model: stars.editable ? 5 : 0
        delegate: Item {
            id: star
            required property int index
            width: stars.size + 4
            height: stars.size + 6
            objectName: "star" + (star.index + 1)
            EditIcon {
                anchors.centerIn: parent
                name: "star"
                size: stars.size
                color: star.index < stars.rating ? Theme.c.warning : Theme.c.textMuted
                opacity: star.index < stars.rating ? 1 : hover.containsMouse ? 0.8 : 0.3
            }
            MouseArea {
                id: hover
                anchors.fill: parent
                hoverEnabled: true
                onClicked: stars.rated(star.index + 1 === stars.rating ? 0 : star.index + 1)
            }
        }
    }
}
