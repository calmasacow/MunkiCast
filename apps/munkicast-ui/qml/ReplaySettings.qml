// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound
import QtQuick
import MunkiCast

Column {
    id: settings
    required property string outputId
    /// The panel's own, so these fields line up with the ones around them.
    required property int labelWidth
    property var destination: ({})
    spacing: 6
    function refresh() { destination = Document.outputEncoderSettings(outputId); }
    onOutputIdChanged: refresh()
    Component.onCompleted: refresh()
    Connections { target: Document; function onChanged() { settings.refresh(); } }

    CheckLabel {
        objectName: "enableReplayBuffer"
        x: settings.labelWidth + 4
        width: parent.width - x
        text: qsTr("Enable Replay Buffer")
        checked: !!settings.destination.enabled
        enabled: !Preview.outputPending && !Preview.replaySaving
        onToggled: Document.setOutputEnabled(settings.outputId, !checked)
    }
    NumberField {
        objectName: "replaySeconds"
        width: parent.width
        label: qsTr("Maximum Replay Time")
        labelWidth: settings.labelWidth
        value: settings.destination.replaySeconds || 20
        decimals: 0
        minimum: 1
        maximum: 86400
        suffix: "s"
        steppers: true
        enabled: !Preview.replayActive && !Preview.outputPending
        onCommitted: value => Document.setReplaySettings(settings.outputId, value,
            settings.destination.replayMemoryMB || 512)
    }
    NumberField {
        objectName: "replayMemoryMB"
        width: parent.width
        label: qsTr("Maximum Memory")
        labelWidth: settings.labelWidth
        value: settings.destination.replayMemoryMB || 512
        decimals: 0
        minimum: 1
        maximum: 1048576
        suffix: "MB"
        steppers: true
        enabled: !Preview.replayActive && !Preview.outputPending
        onCommitted: value => Document.setReplaySettings(settings.outputId,
            settings.destination.replaySeconds || 20, value)
    }
    Text {
        x: settings.labelWidth + 4
        width: parent.width - x
        text: Preview.replayActive
            ? qsTr("Buffered %1s · %2MB").arg(Math.floor(Preview.replayDurationMs / 1000))
                .arg((Preview.replayBytes / 1048576).toFixed(1))
            : qsTr("RAM buffer. The memory limit may shorten the clip.")
        font.pixelSize: 10
        color: Theme.c.textMuted
        wrapMode: Text.WordWrap
    }
}
