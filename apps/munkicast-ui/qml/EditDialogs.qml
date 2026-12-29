// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// What the Edit page asks for in a window of its own: a marker, a speed, a name, which
/// attributes to paste, a compound clip, a timecode to export between.
///
/// One dialog that takes the shape of whichever it is. They are each two or three fields, and
/// six files of the same frame would be six frames to keep alike.
Item {
    id: dialog

    objectName: "editDialog"
    parent: dialog.home ? dialog.home.Window.contentItem : null
    anchors.fill: parent
    z: 9100
    visible: false
    focus: visible

    property Item home
    required property EditMenus menus

    property string what: ""
    property string target: ""
    property string name: ""
    property string note: ""
    property int color: 0
    property int length: 0
    property real percent: 100
    property bool ripple: false
    property bool reversed: false
    property var picked: ({})
    property string format: "h264"
    property int tall: 0
    property string encoder: ""
    property bool range: false

    readonly property var titles: ({
        "marker": qsTr("Marker"), "speed": qsTr("Change Clip Speed"),
        "rename": qsTr("Rename Clip"), "rename-timeline": qsTr("Rename Timeline"),
        "attributes": qsTr("Paste Attributes"), "compound": qsTr("New Compound Clip"),
        "deliver": qsTr("Quick Export")
    })
    readonly property var attributes: [
        ["transform", qsTr("Transform")], ["crop", qsTr("Cropping")],
        ["composite", qsTr("Composite")], ["effects", qsTr("Effects")],
        ["volume", qsTr("Volume")], ["pan", qsTr("Pan")],
        ["fades", qsTr("Fades")]
    ]

    Connections {
        target: Edit
        function onDialogRequested(what, id) {
            if (dialog.titles[what])
                dialog.open(what, id);
        }
    }

    function open(what, id) {
        const clip = Edit.selectedClipDetails;
        dialog.what = what;
        dialog.target = id;
        if (what === "marker") {
            const m = Edit.marker(id);
            dialog.name = m.name || "";
            dialog.note = m.note || "";
            dialog.color = m.color || 0;
            dialog.length = m.duration || 0;
        } else if (what === "speed") {
            if (!clip.id)
                return;
            dialog.percent = Math.round(Math.abs(clip.speed || 1) * 10000) / 100;
            dialog.reversed = (clip.speed || 1) < 0;
            dialog.ripple = false;
        } else if (what === "rename") {
            if (!clip.id)
                return;
            dialog.name = clip.name || "";
        } else if (what === "rename-timeline") {
            dialog.name = Edit.timelineSummary.name || "";
        } else if (what === "compound") {
            dialog.name = qsTr("Compound Clip %1").arg(Edit.timelines.length);
        } else if (what === "attributes") {
            dialog.picked = {};
        } else if (what === "deliver") {
            dialog.name = Edit.timelineSummary.name || "";
            dialog.format = Preferences.values.exportFormat;
            dialog.tall = Preferences.values.exportHeight;
            dialog.encoder = Preferences.values.exportEncoder;
            dialog.range = Edit.timelineSummary.inPoint >= 0 || Edit.timelineSummary.outPoint >= 0;
        }
        dialog.visible = true;
        dialog.forceActiveFocus();
    }

    function close() {
        dialog.visible = false;
        if (dialog.home)
            dialog.home.forceActiveFocus();
    }

    function accept() {
        dialog.forceActiveFocus();  // Flush field edits before they are read.
        Qt.callLater(() => {
            switch (dialog.what) {
            case "marker":
                Edit.setMarker(dialog.target, dialog.name, dialog.note, dialog.color, dialog.length);
                break;
            case "speed":
                Edit.changeSpeed(dialog.percent, dialog.ripple, dialog.reversed);
                break;
            case "rename":
                Edit.renameClip(dialog.name);
                break;
            case "rename-timeline":
                Edit.renameTimeline(dialog.name);
                break;
            case "compound":
                Edit.compoundSelection(dialog.name);
                break;
            case "deliver":
                Edit.deliver({name: dialog.name, format: dialog.format, height: dialog.tall,
                              encoder: deliverEncoder.value,
                              range: dialog.range});
                break;
            case "attributes":
                Edit.pasteAttributes(Object.keys(dialog.picked).filter(k => dialog.picked[k]));
                break;
            }
            dialog.close();
        });
    }

    Keys.onEscapePressed: dialog.close()
    Keys.onReturnPressed: dialog.accept()
    Keys.onEnterPressed: dialog.accept()

    Rectangle {
        anchors.fill: parent
        color: "#000000"
        opacity: 0.45
        MouseArea { anchors.fill: parent; onClicked: {} }
    }

    Rectangle {
        objectName: "editDialogFrame"
        x: (parent.width - width) / 2
        y: (parent.height - height) / 2
        DialogGeometry { minimumWidth: 320; minimumHeight: 120; resizable: false }
        width: Math.min(parent.width - 48, 400)
        height: form.implicitHeight + 112
        color: Theme.c.panelBackground
        border.color: Theme.c.border
        radius: 4
        MouseArea { anchors.fill: parent; onClicked: {} }

        Text {
            id: title
            anchors { left: parent.left; top: parent.top; margins: 16 }
            text: dialog.titles[dialog.what] || ""
            font { pixelSize: 14; bold: true }
            color: Theme.c.text
        }

        Column {
            id: form
            anchors { left: parent.left; right: parent.right; top: title.bottom; margins: 16 }
            spacing: 9

            TextLine {
                objectName: "editDialogName"
                width: parent.width; labelWidth: 90
                visible: ["marker", "rename", "rename-timeline", "compound", "deliver"].includes(dialog.what)
                label: dialog.what === "deliver" ? qsTr("File name") : qsTr("Name")
                value: dialog.name
                commitOnEdit: true
                onCommitted: value => dialog.name = value
            }
            TextLine {
                width: parent.width; labelWidth: 90
                visible: dialog.what === "marker"
                label: qsTr("Notes")
                value: dialog.note
                commitOnEdit: true
                onCommitted: value => dialog.note = value
            }
            NumberField {
                width: 200; labelWidth: 90
                visible: dialog.what === "marker"
                label: qsTr("Duration")
                suffix: qsTr(" frames")
                decimals: 0; minimum: 0; maximum: 1000000
                value: dialog.length
                onCommitted: value => dialog.length = value
            }
            Item {
                width: parent.width
                height: 40
                visible: dialog.what === "marker"
                Text {
                    text: qsTr("Colour")
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                }
                Grid {
                    x: 94
                    columns: 8
                    spacing: 5
                    Repeater {
                        model: dialog.menus.markColors
                        delegate: Rectangle {
                            id: dot
                            required property var modelData
                            width: 16; height: 16; radius: 8
                            color: dialog.menus.css(dot.modelData[1])
                            border.width: dialog.color === dot.modelData[1] ? 2 : 0
                            border.color: Theme.c.text
                            MouseArea {
                                anchors.fill: parent
                                onClicked: dialog.color = dot.modelData[1]
                            }
                        }
                    }
                }
            }

            NumberField {
                objectName: "editDialogSpeed"
                width: 200; labelWidth: 90
                visible: dialog.what === "speed"
                label: qsTr("Speed")
                suffix: " %"
                decimals: 2; minimum: 1; maximum: 10000
                value: dialog.percent
                onCommitted: value => dialog.percent = value
            }
            Text {
                x: 94
                visible: dialog.what === "speed"
                text: {
                    const clip = Edit.selectedClipDetails;
                    const was = Math.abs(clip.speed || 1) * 100;
                    return qsTr("Length at that speed: %1").arg(Edit.durationCode(
                        Math.max(1, Math.round((clip.duration || 0) * was / dialog.percent))));
                }
                font.pixelSize: 11
                color: Theme.c.textMuted
            }
            CheckLabel {
                x: 94
                visible: dialog.what === "speed"
                text: qsTr("Reverse")
                checked: dialog.reversed
                onToggled: dialog.reversed = !dialog.reversed
            }
            CheckLabel {
                objectName: "editDialogRipple"
                x: 94
                visible: dialog.what === "speed"
                text: qsTr("Ripple timeline")
                checked: dialog.ripple
                onToggled: dialog.ripple = !dialog.ripple
            }

            Row {
                objectName: "deliverFormats"
                visible: dialog.what === "deliver"
                spacing: 8
                Repeater {
                    model: dialog.what === "deliver" ? Edit.deliveryFormats() : []
                    delegate: Rectangle {
                        id: format
                        required property var modelData
                        objectName: "deliver-" + format.modelData.id
                        width: 86; height: 58; radius: 3
                        color: Theme.c.window
                        border.width: dialog.format === format.modelData.id ? 2 : 1
                        border.color: dialog.format === format.modelData.id ? Theme.c.accent
                                                                            : Theme.c.border
                        EditIcon {
                            anchors { horizontalCenter: parent.horizontalCenter; top: parent.top
                                      topMargin: 9 }
                            name: format.modelData.id === "audio" ? "note" : "pool"
                            size: 18
                            color: Theme.c.text
                        }
                        Text {
                            anchors { horizontalCenter: parent.horizontalCenter
                                      bottom: parent.bottom; bottomMargin: 7 }
                            text: format.modelData.title
                            font.pixelSize: 10
                            color: Theme.c.text
                        }
                        MouseArea {
                            anchors.fill: parent
                            onClicked: dialog.format = format.modelData.id
                        }
                    }
                }
            }
            Row {
                visible: dialog.what === "deliver" && dialog.format !== "audio"
                spacing: 6
                Text {
                    width: 88; height: 20
                    verticalAlignment: Text.AlignVCenter
                    text: qsTr("Resolution"); font.pixelSize: 11; color: Theme.c.textMuted
                }
                Repeater {
                    model: [0, 2160, 1080, 720]
                    delegate: Rectangle {
                        id: size
                        required property int modelData
                        width: 58; height: 20; radius: 3
                        color: dialog.tall === size.modelData ? Theme.c.accent : Theme.c.window
                        Text {
                            anchors.centerIn: parent
                            text: size.modelData === 0 ? qsTr("Timeline") : size.modelData + "p"
                            font.pixelSize: 11
                            color: dialog.tall === size.modelData ? Theme.c.window : Theme.c.text
                        }
                        MouseArea { anchors.fill: parent; onClicked: dialog.tall = size.modelData }
                    }
                }
            }
            ChoiceField {
                id: deliverEncoder
                objectName: "deliverEncoder"
                width: parent.width; labelWidth: 90
                readonly property var rows: {
                    Document.encoders;  // Asked again when the graphics cards have answered.
                    return dialog.what === "deliver" ? Document.exportEncoders(dialog.format) : [];
                }
                visible: rows.length > 0
                label: qsTr("Encoder")
                choices: rows.map(row => row.id)
                choiceLabels: {
                    const titles = {};
                    for (const row of deliverEncoder.rows) titles[row.id] = row.title;
                    return titles;
                }
                // One this format or this computer does not have is as good as not choosing.
                value: choices.includes(dialog.encoder) ? dialog.encoder : ""
                onCommitted: value => dialog.encoder = value
            }
            CheckLabel {
                x: 94
                visible: dialog.what === "deliver"
                text: qsTr("Only from the In to the Out point")
                checked: dialog.range
                onToggled: dialog.range = !dialog.range
            }
            Text {
                width: parent.width
                wrapMode: Text.WordWrap
                visible: dialog.what === "deliver"
                text: qsTr("Goes into the project's Exports folder. It is made as the timeline is "
                           + "now; you can carry on editing while it works.")
                font.pixelSize: 11
                color: Theme.c.textMuted
            }

            Text {
                width: parent.width
                wrapMode: Text.WordWrap
                visible: dialog.what === "attributes"
                text: Edit.clipboard
                font.pixelSize: 11
                color: Theme.c.textMuted
            }
            Grid {
                visible: dialog.what === "attributes"
                columns: 2
                columnSpacing: 40
                rowSpacing: 9
                Repeater {
                    model: dialog.attributes
                    delegate: CheckLabel {
                        id: attribute
                        required property var modelData
                        objectName: "attribute-" + attribute.modelData[0]
                        text: attribute.modelData[1]
                        checked: !!dialog.picked[attribute.modelData[0]]
                        onToggled: {
                            const next = Object.assign({}, dialog.picked);
                            next[attribute.modelData[0]] = !next[attribute.modelData[0]];
                            dialog.picked = next;
                        }
                    }
                }
            }
        }

        Row {
            anchors { right: parent.right; bottom: parent.bottom; margins: 14 }
            spacing: 8
            DialogButton {
                visible: dialog.what === "marker"
                text: qsTr("Remove Marker")
                onClicked: { Edit.removeMarker(dialog.target); dialog.close(); }
            }
            DialogButton { text: qsTr("Cancel"); onClicked: dialog.close() }
            DialogButton {
                objectName: "editDialogAccept"
                text: dialog.what === "attributes" ? qsTr("Apply")
                    : dialog.what === "compound" ? qsTr("Create")
                    : dialog.what === "deliver" ? qsTr("Export") : qsTr("Done")
                primary: true
                onClicked: dialog.accept()
            }
        }
    }
}
