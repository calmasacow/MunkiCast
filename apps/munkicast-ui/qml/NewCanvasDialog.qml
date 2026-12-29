// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// New Canvas: its name, picture size and frame rate, and whether it comes with an encoder and a
/// destination. Only a new project's first canvas is wired up without being asked.
Item {
    id: dialog

    objectName: "newCanvasDialog"
    anchors.fill: parent
    z: 300
    visible: false
    focus: visible

    property string canvasName: ""
    property string preset: ""
    property bool vertical: false
    property int frameWidth: 1920
    property int frameHeight: 1080
    property string rate: "60"
    property real customRate: 60
    property bool connected: false

    /// Landscape sizes. Vertical swaps each one.
    readonly property var sizes: ({
        "1280 x 720 HD": [1280, 720],
        "1920 x 1080 Full HD": [1920, 1080],
        "2560 x 1440 QHD": [2560, 1440],
        "3840 x 2160 Ultra HD": [3840, 2160],
        "1080 x 1080 Square": [1080, 1080]
    })
    readonly property var rates: ["23.976", "24", "25", "29.97", "30", "50", "59.94", "60", "120"]

    function matchPreset() {
        const across = Math.max(dialog.frameWidth, dialog.frameHeight);
        const down = Math.min(dialog.frameWidth, dialog.frameHeight);
        dialog.preset = Object.keys(dialog.sizes).find(
            name => dialog.sizes[name][0] === across && dialog.sizes[name][1] === down) || "Custom";
        if (across !== down)
            dialog.vertical = dialog.frameHeight > dialog.frameWidth;
    }

    function open() {
        const usual = Preferences.values;
        dialog.canvasName = qsTr("Canvas %1").arg(Document.canvasIds().length + 1);
        dialog.vertical = false;
        dialog.frameWidth = usual.canvasWidth;
        dialog.frameHeight = usual.canvasHeight;
        dialog.matchPreset();
        const [num, den] = usual.canvasRate.split("/").map(Number);
        dialog.customRate = num / den;
        dialog.rate = dialog.rates.find(r => Math.abs(Number(r) - num / den) < 0.005) || "Custom";
        dialog.connected = false;
        dialog.visible = true;
        dialog.forceActiveFocus();
    }

    function close() { dialog.visible = false; }

    function accept() {
        dialog.forceActiveFocus();  // Flush field edits before they are read.
        Qt.callLater(function() {
            if (!dialog.visible || dialog.canvasName.trim() === "")
                return;
            dialog.visible = false;
            Document.addCanvas(dialog.canvasName.trim(), dialog.frameWidth, dialog.frameHeight,
                               dialog.rate === "Custom" ? dialog.customRate : Number(dialog.rate),
                               dialog.connected);
        });
    }

    Keys.onEscapePressed: dialog.close()
    Keys.onReturnPressed: dialog.accept()
    Keys.onEnterPressed: dialog.accept()

    Rectangle {
        anchors.fill: parent
        color: "#000000"
        opacity: 0.45
        MouseArea { anchors.fill: parent; onWheel: wheel => wheel.accepted = true }
    }

    Rectangle {
        objectName: "newCanvasFrame"
        x: (parent.width - width) / 2
        y: (parent.height - height) / 2
        DialogGeometry { minimumWidth: 400; minimumHeight: 300 }
        width: Math.min(parent.width - 48, 460)
        height: Math.min(parent.height - 48, form.implicitHeight + 110)
        color: Theme.c.panelBackground
        border.color: Theme.c.accent
        radius: 3
        MouseArea { anchors.fill: parent; onClicked: {} }

        Text {
            id: title
            anchors { left: parent.left; top: parent.top; margins: 16 }
            text: qsTr("New Canvas")
            font { pixelSize: 14; bold: true }
            color: Theme.c.text
        }

        Column {
            id: form
            anchors { left: parent.left; right: parent.right; top: title.bottom; margins: 16 }
            spacing: 8

            TextLine {
                objectName: "newCanvasName"
                width: parent.width; labelWidth: 120
                label: qsTr("Name")
                value: dialog.canvasName
                commitOnEdit: true
                onCommitted: newValue => dialog.canvasName = newValue
            }

            ChoiceField {
                objectName: "newCanvasSize"
                width: parent.width; labelWidth: 120
                label: qsTr("Resolution")
                choices: Object.keys(dialog.sizes).concat(["Custom"])
                value: dialog.preset
                onCommitted: newValue => {
                    dialog.preset = newValue;
                    const s = dialog.sizes[newValue];
                    if (s)
                        [dialog.frameWidth, dialog.frameHeight] = dialog.vertical ? [s[1], s[0]] : s;
                }
            }

            Row {
                spacing: 8
                x: 124

                NumberField {
                    objectName: "newCanvasWidth"
                    width: 110; labelWidth: 14
                    label: "W"
                    decimals: 0; minimum: 16; maximum: 8192
                    value: dialog.frameWidth
                    onCommitted: newValue => { dialog.frameWidth = newValue; dialog.matchPreset(); }
                }

                NumberField {
                    objectName: "newCanvasHeight"
                    width: 110; labelWidth: 14
                    label: "H"
                    decimals: 0; minimum: 16; maximum: 8192
                    value: dialog.frameHeight
                    onCommitted: newValue => { dialog.frameHeight = newValue; dialog.matchPreset(); }
                }
            }

            CheckLabel {
                objectName: "newCanvasVertical"
                x: 124
                text: qsTr("Vertical")
                checked: dialog.vertical
                onToggled: {
                    dialog.vertical = !dialog.vertical;
                    [dialog.frameWidth, dialog.frameHeight] = [dialog.frameHeight, dialog.frameWidth];
                }
            }

            Row {
                spacing: 8

                ChoiceField {
                    objectName: "newCanvasRate"
                    width: 240; labelWidth: 120
                    label: qsTr("Frame rate")
                    choices: dialog.rates.concat(["Custom"])
                    value: dialog.rate
                    onCommitted: newValue => {
                        if (newValue !== "Custom")
                            dialog.customRate = Number(newValue);
                        dialog.rate = newValue;
                    }
                }

                NumberField {
                    objectName: "newCanvasCustomRate"
                    visible: dialog.rate === "Custom"
                    width: 110; labelWidth: 24
                    label: qsTr("fps")
                    decimals: 3; minimum: 1; maximum: 240
                    value: dialog.customRate
                    onCommitted: newValue => dialog.customRate = newValue
                }
            }

            CheckLabel {
                objectName: "newCanvasConnected"
                x: 124
                text: qsTr("Create and connect an encoder and destination")
                checked: dialog.connected
                onToggled: dialog.connected = !dialog.connected
            }
        }

        Row {
            anchors { right: parent.right; bottom: parent.bottom; margins: 16 }
            spacing: 8

            DialogButton {
                text: qsTr("Cancel")
                onClicked: dialog.close()
            }

            DialogButton {
                objectName: "newCanvasAccept"
                text: qsTr("Create")
                primary: true
                enabled: dialog.canvasName.trim() !== ""
                onClicked: dialog.accept()
            }
        }
    }
}
