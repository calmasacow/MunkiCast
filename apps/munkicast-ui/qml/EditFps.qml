// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import MunkiCast

/// The frame rate in a viewer's corner: what it should be, or while it is short of that, what it
/// is. Green is every frame, yellow is one missed in the last second, red is more. Grey is stopped.
Text {
    id: readout

    property alias screen: meter.viewer
    property alias sink: meter.sink
    property alias source: meter.source
    property alias rate: meter.rate

    PlaybackMeter { id: meter; objectName: "playbackMeter" }

    text: qsTr("%1 fps").arg(Number(meter.fps.toFixed(meter.lost > 0 ? 1 : 2)))
    font.pixelSize: 11
    font.features: ({"tnum": 1})
    color: meter.rate === 0 ? Theme.c.textMuted
           : meter.lost === 0 ? Theme.c.good
           : meter.lost === 1 ? Theme.c.warning : Theme.c.error
}
