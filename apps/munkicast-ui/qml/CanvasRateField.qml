// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

import MunkiCast

/// A frame rate by the name everybody uses for it. What is stored is the exact fraction: 59.94 is
/// 60000/1001, and 60/1 is a different clock.
ChoiceField {
    id: field

    /// The canvas it changes. Without one, `picked` says what was chosen.
    property string canvasId: ""
    required property real fps

    signal picked(int num, int den)

    readonly property var names: ({
        "24000/1001": "23.976", "24/1": "24", "25/1": "25", "30000/1001": "29.97", "30/1": "30",
        "50/1": "50", "60000/1001": "59.94", "60/1": "60"
    })
    // In order here: a JavaScript object keeps its keys in the order they were written.
    readonly property var usual: Object.keys(field.names)
    /// A custom rate is listed as itself, or the field would claim the canvas runs at another.
    readonly property string own: Math.round(field.fps * 1000) + "/1000"

    choices: field.usual.includes(field.value) ? field.usual : [field.value].concat(field.usual)
    choiceLabels: Object.assign({[field.own]: String(Number(field.fps.toFixed(3)))}, field.names)
    value: field.usual.find(c => {
        const [num, den] = c.split("/").map(Number);
        return Math.abs(field.fps - num / den) < 0.005;
    }) || field.own
    onCommitted: value => {
        const [num, den] = value.split("/").map(Number);
        if (field.canvasId !== "")
            Document.setCanvasFps(field.canvasId, num, den);
        else
            field.picked(num, den);
    }
}
