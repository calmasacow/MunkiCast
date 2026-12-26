// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// What the show fills in, the script that acts on it, and trying both out.
Item {
    id: panel

    readonly property var fields: Graphics.fields

    /// The declared fields with one changed, added or taken away. A field a layer is bound to but
    /// nobody declared becomes declared by being edited.
    function edit(index, changes) {
        const out = panel.fields.filter((f, i) => f.declared || i === index)
            .map(f => Object.assign({}, f));
        const at = out.findIndex(f => f.key === panel.fields[index].key);
        if (changes === null)
            out.splice(at, 1);
        else
            Object.assign(out[at], changes);
        Graphics.setFields(out);
    }

    function add() {
        let n = panel.fields.length + 1;
        while (panel.fields.some(f => f.key === "field" + n))
            ++n;
        Graphics.setFields(panel.fields.filter(f => f.declared)
            .concat([{ key: "field" + n, label: "", type: "text", value: "", options: [] }]));
    }

    Text {
        anchors.centerIn: parent
        visible: !Graphics.hasGraphic
        text: qsTr("No graphic open")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    GraphicsTabs {
        id: tabs
        objectName: "graphicsDataTabs"
        visible: Graphics.hasGraphic
        titles: [qsTr("Rehearse"), qsTr("Fields"), qsTr("Script")]
    }

    // ---- rehearse ----
    Flickable {
        visible: Graphics.hasGraphic && tabs.current === 0
        anchors.fill: parent
        anchors.topMargin: tabs.height + 8
        anchors.margins: 10
        contentHeight: rehearsal.height
        clip: true
        interactive: false
        NoDragScroll {}

        Column {
            id: rehearsal
            width: parent.width
            spacing: 6

            Text {
                width: parent.width
                wrapMode: Text.WordWrap
                text: panel.fields.length === 0
                    ? qsTr("No fields yet. Give a text layer a field name in Properties, or add one under Fields.")
                    : qsTr("Try values here. They are not saved with the graphic and do not reach the show.")
                font.pixelSize: 10
                color: Theme.c.textMuted
            }
            Repeater {
                model: panel.fields.length
                delegate: GraphicsFieldRow {
                    required property int index
                    width: rehearsal.width
                    field: panel.fields[index] ?? ({ key: "", label: "", type: "text", options: [], test: "" })
                    value: field.test
                    onCommitted: newValue => Graphics.setTestValue(field.key, newValue)
                }
            }
            Row {
                spacing: 6
                DialogButton {
                    text: qsTr("Play")
                    primary: true
                    minimumWidth: 60
                    onClicked: Graphics.rehearsalCommand("play")
                }
                DialogButton {
                    text: qsTr("Update")
                    minimumWidth: 60
                    enabled: Graphics.rehearsing
                    onClicked: Graphics.rehearsalCommand("update")
                }
                DialogButton {
                    text: qsTr("Stop")
                    minimumWidth: 60
                    enabled: Graphics.rehearsing
                    onClicked: Graphics.rehearsalCommand("stop")
                }
                DialogButton {
                    text: qsTr("Back to editing")
                    visible: Graphics.rehearsing
                    onClicked: Graphics.rehearse(false)
                }
            }
            Repeater {
                model: Graphics.problems
                delegate: Text {
                    required property string modelData
                    width: rehearsal.width
                    wrapMode: Text.WordWrap
                    text: modelData
                    font.pixelSize: 10
                    font.family: "monospace"
                    color: Theme.c.error
                }
            }
        }
    }

    // ---- fields ----
    Flickable {
        visible: Graphics.hasGraphic && tabs.current === 1
        anchors.fill: parent
        anchors.topMargin: tabs.height + 8
        anchors.margins: 10
        contentHeight: editor.height
        clip: true
        interactive: false
        NoDragScroll {}

        Column {
            id: editor
            width: parent.width
            spacing: 10

            Repeater {
                model: panel.fields.length
                delegate: Column {
                    id: entry
                    required property int index
                    readonly property var field: panel.fields[entry.index] ??
                        ({ key: "", label: "", type: "text", options: [], value: "" })
                    width: editor.width
                    spacing: 4

                    Item {
                        width: parent.width
                        height: 22
                        TextLine {
                            anchors.left: parent.left
                            anchors.right: remove.left
                            anchors.rightMargin: 6
                            label: qsTr("Key")
                            value: entry.field.key
                            onCommitted: newValue => panel.edit(entry.index, { key: newValue })
                        }
                        ToolButton {
                            id: remove
                            anchors.right: parent.right
                            label: "✕"
                            tip: qsTr("Remove this field")
                            enabled: entry.field.declared ?? false
                            onClicked: panel.edit(entry.index, null)
                        }
                    }
                    TextLine {
                        width: parent.width
                        label: qsTr("Label")
                        value: entry.field.label
                        placeholder: entry.field.key
                        onCommitted: newValue => panel.edit(entry.index, { label: newValue })
                    }
                    ChoiceField {
                        width: parent.width
                        label: qsTr("Type")
                        choices: ["text", "number", "color", "image", "bool", "choice"]
                        choiceLabels: ({ text: qsTr("Text"), number: qsTr("Number"), color: qsTr("Colour"),
                                         image: qsTr("Picture"), bool: qsTr("On or off"), choice: qsTr("Choice") })
                        value: entry.field.type
                        onCommitted: newValue => panel.edit(entry.index, { type: newValue })
                    }
                    TextLine {
                        width: parent.width
                        visible: entry.field.type === "choice"
                        label: qsTr("Choices")
                        value: entry.field.options.join(", ")
                        placeholder: qsTr("separated by commas")
                        onCommitted: newValue => panel.edit(entry.index, { options: newValue.split(",") })
                    }
                    TextLine {
                        width: parent.width
                        label: qsTr("Starts as")
                        value: entry.field.value
                        onCommitted: newValue => panel.edit(entry.index, { value: newValue })
                    }
                    Rectangle {
                        width: parent.width
                        height: 1
                        color: Theme.c.border
                    }
                }
            }
            DialogButton {
                text: qsTr("Add a field")
                onClicked: panel.add()
            }
        }
    }

    // ---- script ----
    Item {
        visible: Graphics.hasGraphic && tabs.current === 2
        anchors.fill: parent
        anchors.topMargin: tabs.height + 8
        anchors.margins: 10

        Rectangle {
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: scriptFooter.top
            anchors.bottomMargin: 6
            color: Theme.c.window
            border.width: 1
            border.color: code.activeFocus ? Theme.c.accent : Theme.c.border

            Flickable {
                id: codeView
                anchors.fill: parent
                anchors.margins: 6
                contentWidth: Math.max(width, code.implicitWidth)
                contentHeight: Math.max(height, code.implicitHeight)
                clip: true
                boundsBehavior: Flickable.StopAtBounds

                function follow(r) {
                    if (r.x < contentX) contentX = r.x;
                    else if (r.x + r.width > contentX + width) contentX = r.x + r.width - width;
                    if (r.y < contentY) contentY = r.y;
                    else if (r.y + r.height > contentY + height) contentY = r.y + r.height - height;
                }

                TextEdit {
                    id: code
                    objectName: "graphicsScript"

                    readonly property string stored: Graphics.script
                    readonly property bool dirty: code.text !== code.stored
                    /// The graphic these words belong to.
                    property string of: ""

                    function load() {
                        code.of = Graphics.graphic.id ?? "";
                        code.text = code.stored;
                    }
                    function commit() {
                        if (code.dirty && code.of === (Graphics.graphic.id ?? ""))
                            Graphics.setScript(code.text);
                    }

                    width: codeView.contentWidth
                    height: codeView.contentHeight
                    font.family: "monospace"
                    font.pixelSize: 11
                    color: Theme.c.text
                    selectionColor: Theme.c.accent
                    selectByMouse: true
                    textFormat: TextEdit.PlainText
                    tabStopDistance: 14
                    onCursorRectangleChanged: codeView.follow(cursorRectangle)
                    // An undo, or another graphic. Words not yet applied to another one go with it.
                    onStoredChanged: code.load()
                    Component.onCompleted: code.load()
                    onActiveFocusChanged: if (!activeFocus) code.commit()
                    Keys.onTabPressed: code.insert(code.cursorPosition, "  ")
                }
            }
            Text {
                anchors.fill: parent
                anchors.margins: 8
                visible: code.text === "" && !code.activeFocus
                wrapMode: Text.WordWrap
                text: "loopic.useOnUpdate(\"name\", (key, value, next) => {\n  this.findElementByKey(\"Name\").setContent(value.toUpperCase());\n});"
                font.family: "monospace"
                font.pixelSize: 11
                color: Theme.c.textMuted
                opacity: 0.6
            }
        }
        Column {
            id: scriptFooter
            anchors.bottom: parent.bottom
            width: parent.width
            spacing: 6
            Repeater {
                model: Graphics.problems
                delegate: Text {
                    required property string modelData
                    width: scriptFooter.width
                    wrapMode: Text.WordWrap
                    text: modelData
                    font.pixelSize: 10
                    font.family: "monospace"
                    color: Theme.c.error
                }
            }
            Row {
                spacing: 6
                DialogButton {
                    text: qsTr("Apply")
                    enabled: code.dirty
                    onClicked: code.commit()
                }
                DialogButton {
                    text: qsTr("Rehearse")
                    onClicked: {
                        code.commit();
                        Graphics.rehearsalCommand("play");
                    }
                }
            }
            Text {
                width: parent.width
                wrapMode: Text.WordWrap
                text: qsTr("A layer is found by its name, and one inside a nested graphic as \"outer.inner\".")
                font.pixelSize: 10
                color: Theme.c.textMuted
            }
        }
    }
}
