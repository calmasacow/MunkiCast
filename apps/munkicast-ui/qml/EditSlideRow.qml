// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// An inspector line with a slider and its number.
EditRow {
    id: row

    property real value: 0
    property real from: 0
    property real to: 1
    property real origin: row.from
    property real home: 0
    property int decimals: 2
    /// What the number can be typed to, when that is further than the slider goes.
    property real minimum: row.from
    property real maximum: row.to
    property real pace: (row.to - row.from) / 300

    signal moved(real value)
    signal released

    EditSlider {
        anchors { left: parent.left; right: number.left; rightMargin: 6 }
        height: 20
        from: row.from; to: row.to; origin: row.origin; home: row.home
        value: row.value
        onMoved: v => row.moved(v)
        onReleased: row.released()
    }
    EditNumber {
        id: number
        objectName: row.names.length > 0 ? "number-" + row.names[0] : ""
        anchors.right: parent.right
        y: 1
        value: row.value
        decimals: row.decimals
        minimum: row.minimum; maximum: row.maximum
        pace: row.pace
        onMoved: v => row.moved(v)
        onReleased: row.released()
    }
}
