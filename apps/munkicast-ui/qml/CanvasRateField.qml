// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

import MunkiCast

/// A canvas's frame rate, as the exact fraction it is: 60000/1001 and 60/1 are different clocks,
/// and the first is not "59.94" rounded.
ChoiceField {
    id: field

    required property string canvasId
    required property real fps

    choices: ["60000/1001", "60/1", "30000/1001", "30/1", "50/1", "25/1", "24000/1001", "24/1"]
    value: field.choices.find(c => {
        const [num, den] = c.split("/").map(Number);
        return Math.abs(field.fps - num / den) < 0.01;
    }) || "60/1"
    onCommitted: value => {
        const [num, den] = value.split("/").map(Number);
        Document.setCanvasFps(field.canvasId, num, den);
    }
}
