// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Shapes

/// A horseshoe magnet, for snapping. Drawn for the reason EyeIcon.qml gives: the character is
/// a colour emoji, and one of those cannot be tinted to show whether it is on.
Item {
    id: icon

    property color color: "white"

    implicitWidth: 14
    implicitHeight: 14

    Shape {
        anchors.fill: parent
        preferredRendererType: Shape.CurveRenderer

        ShapePath {
            strokeColor: icon.color
            strokeWidth: 3
            fillColor: "transparent"
            capStyle: ShapePath.FlatCap
            startX: 3
            startY: 5
            PathLine { x: 3; y: 8 }
            PathArc { x: 11; y: 8; radiusX: 4; radiusY: 4; direction: PathArc.Counterclockwise }
            PathLine { x: 11; y: 5 }
        }
        // The poles, set apart from the bow.
        ShapePath {
            strokeColor: icon.color
            strokeWidth: 3
            fillColor: "transparent"
            capStyle: ShapePath.FlatCap
            startX: 3
            startY: 1
            PathLine { x: 3; y: 4 }
            PathMove { x: 11; y: 1 }
            PathLine { x: 11; y: 4 }
        }
    }
}
