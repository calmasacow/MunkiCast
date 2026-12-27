// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Window
import MunkiCast

/// The Edit page's icons, all of them, drawn on a 16 by 16 grid.
///
/// Rendered by EditIconProvider into cached QImages at the exact device-pixel size, so dense
/// lists and toolbars share textures instead of building a QtQuick Shape per icon.
Item {
    id: icon

    required property string name
    property color color: Theme.c.text
    property real size: 16

    implicitWidth: icon.size
    implicitHeight: icon.size

    Image {
        anchors.fill: parent
        readonly property int px: Math.max(1, Math.ceil(icon.size * (icon.Screen.devicePixelRatio || 1)))
        sourceSize.width: px
        sourceSize.height: px
        // Do not request a texture while hidden or unnamed.
        source: icon.visible && icon.name !== ""
            ? "image://editicon/" + icon.name + "/" + String(icon.color).slice(1)
            : ""
        smooth: true
    }
}
