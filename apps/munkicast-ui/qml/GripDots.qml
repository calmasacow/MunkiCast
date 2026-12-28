// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import MunkiCast

/// Four dots along a divider, which say that it can be dragged.
Grid {
    id: dots

    /// Lying down, for a divider with one thing above it and another below.
    required property bool lying

    objectName: "gripDots"
    // Only the one: both change when it is turned, and between the two there was room for one dot.
    columns: dots.lying ? 4 : 1
    spacing: 3
    Repeater {
        model: 4
        delegate: Rectangle { width: 2; height: 2; radius: 1; color: Theme.c.textMuted }
    }
}
