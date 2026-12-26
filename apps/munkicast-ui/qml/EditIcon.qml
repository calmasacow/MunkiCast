// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Shapes
import MunkiCast

/// The Edit page's icons, all of them, drawn on a 16 by 16 grid.
///
/// Drawn rather than set in type: most of what an editor's toolbar shows has no character, and
/// the ones that do come out of the colour emoji font, which cannot be tinted to say on or off.
/// `line` is stroked and `fill` is filled; an icon may have either or both.
Item {
    id: icon

    required property string name
    property color color: Theme.c.text
    property real size: 16

    readonly property var shapes: ({
        "pointer": {fill: "M4 2 L12.5 9 L8.6 9.4 L10.8 13.6 L8.9 14.5 L6.8 10.3 L4 13 Z"},
        "trim": {line: "M5.5 3 L3 3 L3 13 L5.5 13 M10.5 3 L13 3 L13 13 L10.5 13 M8 4.5 L8 11.5", fill: "M7 8 L4.6 6 L4.6 10 Z M9 8 L11.4 6 L11.4 10 Z"},
        "dynamic-trim": {line: "M6 3 L4 3 L4 13 L6 13 M10 3 L12 3 L12 13 L10 13", fill: "M7.2 5.6 L10 8 L7.2 10.4 Z M1 8 L2.8 6.4 L2.8 9.6 Z M15 8 L13.2 6.4 L13.2 9.6 Z"},
        "blade": {line: "M2 5.5 L14 5.5 L14 10.5 L2 10.5 Z M5 8 L6 8 M10 8 L11 8", fill: "M7.3 7.2 L8.7 7.2 L8.7 8.8 L7.3 8.8 Z"},
        "range": {line: "M4 3 L4 13 M12 3 L12 13 M5.5 8 L10.5 8 M5.5 8 L7 6.6 M5.5 8 L7 9.4 M10.5 8 L9 6.6 M10.5 8 L9 9.4"},
        "insert": {line: "M1.5 9 L5 9 L5 13 L1.5 13 M14.5 9 L11 9 L11 13 L14.5 13 M8 13 L8 7", fill: "M5.5 2 L10.5 2 L10.5 6 L5.5 6 Z M8 14 L6.2 11.4 L9.8 11.4 Z"},
        "overwrite": {line: "M1.5 9 L14.5 9 L14.5 13 L1.5 13", fill: "M4.5 2 L11.5 2 L11.5 5.5 L4.5 5.5 Z M8 9.6 L5.8 7 L10.2 7 Z M5 10.4 L11 10.4 L11 12 L5 12 Z"},
        "replace": {line: "M5 13 L2 13 L2 8 L9 8 L9 13 L8 13 M12 9.5 A4 4 0 0 0 8.5 4 M7 4 L7 4", fill: "M5 2.6 L9 1 L9 6 Z"},
        "fit-fill": {line: "M2 3 L2 13 M14 3 L14 13 M4 8 L12 8 M4 8 L6 6 M4 8 L6 10 M12 8 L10 6 M12 8 L10 10"},
        "place-on-top": {line: "M1.5 10 L14.5 10 L14.5 13.5 L1.5 13.5 Z M8 9 L8 7", fill: "M4.5 2 L11.5 2 L11.5 6 L4.5 6 Z"},
        "append": {line: "M1.5 6 L7 6 L7 10 L1.5 10 Z", fill: "M9 6 L14.5 6 L14.5 10 L9 10 Z"},
        "ripple-overwrite": {line: "M1.5 9 L14.5 9 L14.5 13 L1.5 13 M11 4 L14 4", fill: "M3 2 L9 2 L9 5.5 L3 5.5 Z M15.6 4 L13 2.2 L13 5.8 Z M6 9.6 L4.2 7 L7.8 7 Z"},
        "magnet": {line: "M4 2.5 L4 8 A4 4 0 0 0 12 8 L12 2.5 M2.6 5.4 L5.4 5.4 M10.6 5.4 L13.4 5.4", weight: 2.2},
        "link": {line: "M6.6 9.4 L9.4 6.6 M7.4 4.8 L9 3.2 A2.7 2.7 0 0 1 12.8 7 L11.2 8.6 M8.6 11.2 L7 12.8 A2.7 2.7 0 0 1 3.2 9 L4.8 7.4"},
        "lock": {line: "M5.2 7 L5.2 5 A2.8 2.8 0 0 1 10.8 5 L10.8 7", fill: "M3.6 7 L12.4 7 L12.4 13.4 L3.6 13.4 Z"},
        "unlock": {line: "M5.2 7 L5.2 4.4 A2.8 2.8 0 0 1 10.6 3.6 M3.8 7 L12.2 7 L12.2 13.2 L3.8 13.2 Z"},
        "flag": {line: "M4 2 L4 14", fill: "M4.6 2.5 L13 5.3 L4.6 8.6 Z"},
        "marker": {fill: "M4 2.5 L12 2.5 L12 9 L8 13.5 L4 9 Z"},
        "zoom-fit": {line: "M1.5 4.5 L1.5 11.5 M14.5 4.5 L14.5 11.5 M4 8 L12 8 M4 8 L5.8 6.4 M4 8 L5.8 9.6 M12 8 L10.2 6.4 M12 8 L10.2 9.6"},
        "zoom-detail": {line: "M10.2 10.2 L14 14 M6.8 2.4 A4.4 4.4 0 1 0 6.81 2.4 M6.8 4.9 L6.8 8.7 M4.9 6.8 L8.7 6.8"},
        "minus": {line: "M4 8 L12 8"},
        "plus": {line: "M4 8 L12 8 M8 4 L8 12"},
        "speaker": {line: "M10.4 5.6 A3.4 3.4 0 0 1 10.4 10.4 M12 3.8 A6 6 0 0 1 12 12.2", fill: "M2 6 L4.6 6 L8.4 3 L8.4 13 L4.6 10 L2 10 Z"},
        "speaker-off": {line: "M10.6 6 L14 10 M14 6 L10.6 10", fill: "M2 6 L4.6 6 L8.4 3 L8.4 13 L4.6 10 L2 10 Z"},
        "picture": {line: "M2 4 L14 4 L14 12 L2 12 Z"},
        "picture-off": {line: "M2 4 L14 4 L14 12 L2 12 Z M2 13.5 L14 2.5"},
        "auto-select": {line: "M2 4 L14 4 L14 12 L2 12 Z M6.6 6 L4.6 8 L6.6 10 M9.4 6 L11.4 8 L9.4 10"},
        "view": {line: "M2 3.5 L14 3.5 L14 12.5 L2 12.5 Z M2 8 L14 8 M5.5 3.5 L5.5 8 M9.5 8 L9.5 12.5"},
        "play": {fill: "M4.5 2.5 L13 8 L4.5 13.5 Z"},
        "reverse": {fill: "M11.5 2.5 L3 8 L11.5 13.5 Z"},
        "stop": {fill: "M3.5 3.5 L12.5 3.5 L12.5 12.5 L3.5 12.5 Z"},
        "first": {fill: "M2 3.5 L3.8 3.5 L3.8 12.5 L2 12.5 Z M9 3.5 L4.4 8 L9 12.5 Z M14 3.5 L9.4 8 L14 12.5 Z"},
        "last": {fill: "M14 3.5 L12.2 3.5 L12.2 12.5 L14 12.5 Z M7 3.5 L11.6 8 L7 12.5 Z M2 3.5 L6.6 8 L2 12.5 Z"},
        "loop": {line: "M5 4 L11 4 A4 4 0 0 1 11 12 L5 12 A4 4 0 0 1 3 4.6", fill: "M5.6 1.6 L5.6 6.4 L2 4 Z"},
        "match-frame": {line: "M2 3.5 L14 3.5 L14 12.5 L2 12.5 Z", fill: "M6 5.5 L10 5.5 L10 10.5 L6 10.5 Z"},
        "mark-in": {line: "M12 3 L12 13", fill: "M11 3.4 L11 12.6 L4 8 Z"},
        "mark-out": {line: "M4 3 L4 13", fill: "M5 3.4 L5 12.6 L12 8 Z"},
        "next-edit": {line: "M12.5 3 L12.5 13", fill: "M4 3.5 L11 8 L4 12.5 Z"},
        "previous-edit": {line: "M3.5 3 L3.5 13", fill: "M12 3.5 L5 8 L12 12.5 Z"},
        "keyframe": {fill: "M8 3 L13 8 L8 13 L3 8 Z"},
        "keyframe-empty": {line: "M8 3.5 L12.5 8 L8 12.5 L3.5 8 Z"},
        "reset": {line: "M4 5 A5 5 0 1 1 3.2 9.4", fill: "M6.4 1.6 L6.8 6.6 L2.2 4.6 Z"},
        "right": {line: "M6 4 L10 8 L6 12"},
        "left": {line: "M10 4 L6 8 L10 12"},
        "down": {line: "M4 6 L8 10 L12 6"},
        "up": {line: "M4 10 L8 6 L12 10"},
        "grid": {fill: "M2.5 2.5 L7 2.5 L7 7 L2.5 7 Z M9 2.5 L13.5 2.5 L13.5 7 L9 7 Z M2.5 9 L7 9 L7 13.5 L2.5 13.5 Z M9 9 L13.5 9 L13.5 13.5 L9 13.5 Z"},
        "list": {line: "M2.5 4 L13.5 4 M2.5 8 L13.5 8 M2.5 12 L13.5 12"},
        "search": {line: "M10.2 10.2 L14 14 M6.8 2.4 A4.4 4.4 0 1 0 6.81 2.4"},
        "mixer": {line: "M4 2.5 L4 13.5 M8 2.5 L8 13.5 M12 2.5 L12 13.5", fill: "M2.4 9 L5.6 9 L5.6 11 L2.4 11 Z M6.4 4 L9.6 4 L9.6 6 L6.4 6 Z M10.4 7 L13.6 7 L13.6 9 L10.4 9 Z"},
        "inspector": {line: "M3 3 L13 13 M13 3 L3 13", weight: 1.8},
        "effects": {line: "M3 13 L10 6 M11.6 2 L11.6 4.6 M10.3 3.3 L12.9 3.3 M13.6 7 L13.6 9 M12.6 8 L14.6 8 M7 2.4 L7 4.4 M6 3.4 L8 3.4", weight: 1.6},
        "pool": {line: "M2 3 L14 3 L14 13 L2 13 Z", fill: "M4 11 L6.8 6.6 L8.8 9.4 L10 8 L12 11 Z"},
        "index": {line: "M6 4 L14 4 M6 8 L14 8 M6 12 L14 12 M2 4 L3.4 4 M2 8 L3.4 8 M2 12 L3.4 12", weight: 1.6},
        "trash": {line: "M3 4.5 L13 4.5 M6 4.5 L6 2.6 L10 2.6 L10 4.5 M4.4 4.5 L5 13.4 L11 13.4 L11.6 4.5 M7 7 L7 11 M9 7 L9 11"},
        "more": {fill: "M2.4 7 L4.4 7 L4.4 9 L2.4 9 Z M7 7 L9 7 L9 9 L7 9 Z M11.6 7 L13.6 7 L13.6 9 L11.6 9 Z"},
        "full-screen": {line: "M2 6 L2 3 L5 3 M11 3 L14 3 L14 6 M14 10 L14 13 L11 13 M5 13 L2 13 L2 10"},
        "transform": {line: "M3.5 3.5 L12.5 3.5 L12.5 12.5 L3.5 12.5 Z", fill: "M2 2 L5 2 L5 5 L2 5 Z M11 2 L14 2 L14 5 L11 5 Z M2 11 L5 11 L5 14 L2 14 Z M11 11 L14 11 L14 14 L11 14 Z"},
        "star": {fill: "M8 1.8 L9.9 6 L14.4 6.4 L11 9.4 L12 13.9 L8 11.5 L4 13.9 L5 9.4 L1.6 6.4 L6.1 6 Z"},
        "flip-h": {line: "M8 2 L8 14", fill: "M6.5 4 L6.5 12 L1.5 12 Z M9.5 4 L9.5 12 L14.5 12 Z"},
        "flip-v": {line: "M2 8 L14 8", fill: "M4 6.5 L12 6.5 L12 1.5 Z M4 9.5 L12 9.5 L12 14.5 Z"},
        "close": {line: "M4.5 4.5 L11.5 11.5 M11.5 4.5 L4.5 11.5"},
        "transition": {line: "M2 3.5 L14 3.5 L14 12.5 L2 12.5 Z", fill: "M2.5 12 L13.5 4 L13.5 12 Z"},
        "title": {line: "M4 3.5 L12 3.5 M8 3.5 L8 13", weight: 2},
        "note": {line: "M6 11.5 L6 3.5 L12.5 2.5 L12.5 10.5", fill: "M6 11.6 A2 1.7 0 1 0 6 11.61 Z M12.5 10.6 A2 1.7 0 1 0 12.5 10.61 Z"},
        "timeline": {line: "M2 4 L14 4 M2 12 L14 12", fill: "M2 6 L7 6 L7 10 L2 10 Z M8 6 L14 6 L14 10 L8 10 Z"},
        "speed": {line: "M2.6 11.5 A6 6 0 1 1 13.4 11.5 M8 9.6 L11 6.2"}
    })
    readonly property var shape: icon.shapes[icon.name] || ({})

    implicitWidth: icon.size
    implicitHeight: icon.size

    Shape {
        width: 16
        height: 16
        scale: icon.size / 16
        transformOrigin: Item.TopLeft
        preferredRendererType: Shape.CurveRenderer

        ShapePath {
            strokeColor: icon.shape.line ? icon.color : "transparent"
            strokeWidth: icon.shape.weight || 1.3
            fillColor: "transparent"
            capStyle: ShapePath.RoundCap
            joinStyle: ShapePath.MiterJoin
            PathSvg { path: icon.shape.line || "M0 0" }
        }
        ShapePath {
            strokeColor: "transparent"
            strokeWidth: -1
            fillColor: icon.shape.fill ? icon.color : "transparent"
            PathSvg { path: icon.shape.fill || "M0 0" }
        }
    }
}
