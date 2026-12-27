// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The rules a smart bin is filled by, with how many clips they find as they are written.
Item {
    id: dialog

    objectName: "smartBinDialog"
    anchors.fill: parent
    z: 30
    visible: false

    property Item home
    property string binId: ""
    property string name: ""
    property bool any: false
    property bool shared: false
    property var rules: []
    readonly property int finds: dialog.visible ? Media.wouldFind(dialog.any, dialog.rules) : 0

    /// What can be asked, and how: words, a number, or yes and no.
    readonly property var fields: [
        {key: "anything", text: qsTr("Anything"), kind: "words"},
        {key: "name", text: qsTr("Name"), kind: "words"},
        {key: "keyword", text: qsTr("Keyword"), kind: "words"},
        {key: "description", text: qsTr("Description"), kind: "words"},
        {key: "comments", text: qsTr("Comments"), kind: "words"},
        {key: "scene", text: qsTr("Scene"), kind: "words"},
        {key: "shot", text: qsTr("Shot"), kind: "words"},
        {key: "take", text: qsTr("Take"), kind: "words"},
        {key: "camera", text: qsTr("Camera"), kind: "words"},
        {key: "folder", text: qsTr("Folder"), kind: "words"},
        {key: "codec", text: qsTr("Codec"), kind: "words"},
        {key: "kind", text: qsTr("Kind"), kind: "kind"},
        {key: "rating", text: qsTr("Rating"), kind: "number"},
        {key: "seconds", text: qsTr("Length in Seconds"), kind: "number"},
        {key: "height", text: qsTr("Height in Pixels"), kind: "number"},
        {key: "width", text: qsTr("Width in Pixels"), kind: "number"},
        {key: "fps", text: qsTr("Frame Rate"), kind: "number"},
        {key: "age", text: qsTr("Days Old"), kind: "number"},
        {key: "used", text: qsTr("Times Used"), kind: "number"},
        {key: "good", text: qsTr("Good Take"), kind: "flag"},
        {key: "rejected", text: qsTr("Rejected"), kind: "flag"},
        {key: "tagged", text: qsTr("Tagged"), kind: "flag"},
        {key: "marked", text: qsTr("In or Out Marked"), kind: "flag"},
        {key: "subclip", text: qsTr("Subclip"), kind: "flag"},
        {key: "synced", text: qsTr("Synced Sound"), kind: "flag"},
        {key: "offline", text: qsTr("Offline"), kind: "flag"}
    ]
    readonly property var ops: ({
        words: [["contains", qsTr("contains")], ["lacks", qsTr("does not contain")],
                ["is", qsTr("is")], ["is-not", qsTr("is not")]],
        number: [["at-least", qsTr("is at least")], ["at-most", qsTr("is at most")],
                 ["is", qsTr("is")], ["is-not", qsTr("is not")]],
        kind: [["is", qsTr("is")], ["is-not", qsTr("is not")]],
        flag: [["is", qsTr("is")]]
    })
    function fieldOf(key) { return dialog.fields.find(f => f.key === key) || dialog.fields[0]; }

    function open(id) {
        const held = id === "" ? ({}) : Media.smartBin(id);
        dialog.binId = id;
        dialog.name = held.name || "";
        dialog.any = !!held.any;
        dialog.shared = !!held.shared;
        dialog.rules = held.rules && held.rules.length > 0 ? held.rules
            : [{field: "keyword", op: "contains", value: ""}];
        dialog.visible = true;
        nameField.edit();
    }
    /// What is being shown now, kept.
    function openWith(rules, search) {
        dialog.open("");
        const words = search.trim().split(/\s+/).filter(w => w !== "")
            .map(w => ({field: "anything", op: "contains", value: w}));
        dialog.rules = rules.concat(words);
    }
    function change(at, what) {
        dialog.rules = dialog.rules.map((r, i) => i === at ? Object.assign({}, r, what) : r);
    }
    function accept() {
        const made = Media.saveSmartBin(dialog.binId, dialog.name, dialog.any, dialog.rules, dialog.shared);
        if (made === "")
            return;
        dialog.visible = false;
        Media.clearFilters();
        Media.openBinById(made);
    }

    Keys.onEscapePressed: dialog.visible = false
    // Out of sight a field still has the keyboard, and Delete would go on being typed into it.
    onVisibleChanged: if (!dialog.visible && dialog.home) dialog.home.forceActiveFocus()

    Rectangle {
        anchors.fill: parent
        color: "#000000"
        opacity: 0.4
        MouseArea { anchors.fill: parent; hoverEnabled: true; onClicked: dialog.visible = false; onWheel: ev => ev.accepted = true }
    }
    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 24, 560)
        height: Math.min(parent.height - 24, 176 + ruleRows.height)
        radius: 3
        color: Theme.c.panelBackground
        border.color: Theme.c.accent
        MouseArea { anchors.fill: parent }

        Column {
            anchors { left: parent.left; right: parent.right; top: parent.top; margins: 14 }
            spacing: 10

            Text {
                text: dialog.binId === "" ? qsTr("New Smart Bin") : qsTr("Edit Smart Bin")
                font { pixelSize: 12; bold: true }
                color: Theme.c.text
            }
            TextLine {
                id: nameField
                objectName: "smartBinName"
                width: parent.width
                labelWidth: 50
                label: qsTr("Name")
                value: dialog.name
                commitOnEdit: true
                onCommitted: text => dialog.name = text
            }
            Row {
                spacing: 6
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("Clips that match")
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                }
                EditDrop {
                    objectName: "smartBinAny"
                    boxed: true
                    width: 64
                    text: dialog.any ? qsTr("any") : qsTr("all")
                    onPressed: dialog.any = !dialog.any
                }
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("of these:")
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                }
            }
            Column {
                id: ruleRows
                width: parent.width
                spacing: 6
                Repeater {
                    // The number of them: a rule being typed in must not be made again.
                    model: dialog.rules.length
                    delegate: Item {
                        id: line
                        required property int index
                        readonly property var rule: dialog.rules[line.index] || ({field: "name", op: "is", value: ""})
                        readonly property var field: dialog.fieldOf(line.rule.field)
                        readonly property var ways: dialog.ops[line.field.kind]
                        width: ruleRows.width
                        height: 22

                        EditDrop {
                            id: fieldDrop
                            objectName: "ruleField"
                            boxed: true
                            width: 150
                            text: line.field.text
                            onPressed: menu.show(fieldDrop, dialog.fields.map(f => ({
                                text: f.text, checked: f.key === line.rule.field,
                                action: () => dialog.change(line.index, {
                                    field: f.key,
                                    op: dialog.ops[f.kind].some(o => o[0] === line.rule.op)
                                        ? line.rule.op : dialog.ops[f.kind][0][0],
                                    value: f.kind === line.field.kind ? line.rule.value
                                         : f.kind === "flag" ? "true" : f.kind === "kind" ? "video" : ""
                                })})))
                        }
                        EditDrop {
                            id: opDrop
                            objectName: "ruleOp"
                            anchors { left: fieldDrop.right; leftMargin: 6 }
                            boxed: true
                            width: 122
                            text: (line.ways.find(o => o[0] === line.rule.op) || line.ways[0])[1]
                            onPressed: menu.show(opDrop, line.ways.map(o => ({
                                text: o[1], checked: o[0] === line.rule.op,
                                action: () => dialog.change(line.index, {op: o[0]})})))
                        }
                        TextLine {
                            objectName: "ruleValue"
                            visible: line.field.kind === "words" || line.field.kind === "number"
                            anchors { left: opDrop.right; leftMargin: 2; right: less.left; rightMargin: 6 }
                            labelWidth: 0
                            label: ""
                            value: line.rule.value
                            commitOnEdit: true
                            onCommitted: text => dialog.change(line.index, {value: text})
                        }
                        EditDrop {
                            id: choice
                            objectName: "ruleChoice"
                            visible: line.field.kind === "flag" || line.field.kind === "kind"
                            anchors { left: opDrop.right; leftMargin: 6 }
                            boxed: true
                            width: 90
                            text: ({"true": qsTr("yes"), "false": qsTr("no"), video: qsTr("video"),
                                    audio: qsTr("sound"), still: qsTr("a still")})[line.rule.value] || "—"
                            onPressed: menu.show(choice, (line.field.kind === "flag"
                                ? [["true", qsTr("yes")], ["false", qsTr("no")]]
                                : [["video", qsTr("video")], ["audio", qsTr("sound")], ["still", qsTr("a still")]])
                                .map(c => ({text: c[1], checked: c[0] === line.rule.value,
                                            action: () => dialog.change(line.index, {value: c[0]})})))
                        }
                        EditButton {
                            id: less
                            anchors { right: add.left; verticalCenter: parent.verticalCenter }
                            icon: "minus"; iconSize: 12
                            tip: qsTr("Remove this rule")
                            enabled: dialog.rules.length > 1
                            onClicked: dialog.rules = dialog.rules.filter((r, i) => i !== line.index)
                        }
                        EditButton {
                            id: add
                            objectName: "ruleAdd"
                            anchors { right: parent.right; verticalCenter: parent.verticalCenter }
                            icon: "plus"; iconSize: 12
                            tip: qsTr("Add a rule")
                            enabled: dialog.rules.length < 12
                            onClicked: {
                                const next = dialog.rules.slice();
                                next.splice(line.index + 1, 0, {field: "keyword", op: "contains", value: ""});
                                dialog.rules = next;
                            }
                        }
                    }
                }
            }
            CheckLabel {
                text: qsTr("In every project")
                checked: dialog.shared
                onToggled: dialog.shared = !dialog.shared
            }
        }
        Text {
            objectName: "smartBinFinds"
            anchors { left: parent.left; bottom: parent.bottom; margins: 18 }
            text: dialog.finds === 1 ? qsTr("Finds 1 clip") : qsTr("Finds %1 clips").arg(dialog.finds)
            font.pixelSize: 11
            color: Theme.c.textMuted
        }
        Row {
            anchors { right: parent.right; bottom: parent.bottom; margins: 12 }
            spacing: 6
            DialogButton { text: qsTr("Cancel"); onClicked: dialog.visible = false }
            DialogButton {
                objectName: "smartBinAccept"
                text: dialog.binId === "" ? qsTr("Create") : qsTr("Save")
                primary: true
                enabled: dialog.name.trim() !== ""
                onClicked: dialog.accept()
            }
        }
    }
    StripMenu {
        id: menu
        objectName: "smartBinMenu"
        z: 2
        function show(from, rows) {
            const at = from.mapToItem(menu, 0, from.height);
            menu.popup(at.x, at.y, rows);
        }
    }
}
