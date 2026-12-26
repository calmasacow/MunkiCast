// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick

/// Two bars against a line: the align buttons every drawing program has.
///
/// Drawn, because the characters for these are missing from most fonts.
Item {
    id: icon

    /// Lines things up side to side; off, top to bottom.
    property bool across: true
    /// -1 for the left or top edge, 0 for the middle, 1 for the right or bottom edge.
    property int side: 0
    property color color: "white"

    implicitWidth: 14
    implicitHeight: 14

    Rectangle {
        readonly property real at: (icon.side + 1) / 2 * 13
        x: icon.across ? at : 0
        y: icon.across ? 0 : at
        width: icon.across ? 1 : 14
        height: icon.across ? 14 : 1
        color: icon.color
    }

    Repeater {
        model: [10, 6]

        delegate: Rectangle {
            required property int modelData
            required property int index

            readonly property real along: icon.side < 0 ? 2 : icon.side > 0 ? 12 - modelData
                                                                       : 7 - modelData / 2
            readonly property real down: index === 0 ? 2 : 8
            x: icon.across ? along : down
            y: icon.across ? down : along
            width: icon.across ? modelData : 4
            height: icon.across ? 4 : modelData
            color: icon.color
        }
    }
}
