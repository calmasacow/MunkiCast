// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound
import QtQuick
import MunkiCast

/// Every scene collection there is, the project's own and the global ones, and what can be done
/// with each. Whatever has to be asked first is asked by the collection dialog, on top of this.
Item {
    id: manager

    required property CollectionDialog editor

    objectName: "collectionManager"
    anchors.fill: parent
    z: 299
    visible: false
    focus: visible

    property string picked: ""
    property string errorText: ""
    readonly property var rows: {
        const own = Document.collections.map(c => ({name: c.name, path: c.path, global: false}));
        const global = Document.globalCollections.map(c => ({name: c.name, path: c.path, global: true}));
        return Document.hasProject
            ? [{heading: qsTr("In This Project — %1").arg(Document.openProjectName)}, ...own, {heading: qsTr("Global")}, ...global]
            : [{heading: qsTr("Global")}, ...global];
    }
    readonly property var current: manager.rows.find(r => r.path !== undefined && r.path === manager.picked) || null
    readonly property bool isOpen: manager.current !== null && manager.current.path === Document.projectPath

    function open() {
        picked = Document.projectPath;
        errorText = "";
        visible = true;
        forceActiveFocus();
    }
    function close() { visible = false; }
    function ask(what) { errorText = ""; editor.open(what, manager.current); }
    function use(path) {
        errorText = "";
        Qt.callLater(() => Document.openCollection(path));
    }
    function step(by) {
        const all = manager.rows.filter(r => r.path !== undefined);
        const at = all.findIndex(r => r.path === manager.picked) + by;
        if (at >= 0 && at < all.length)
            manager.picked = all[at].path;
    }

    Keys.onEscapePressed: manager.close()
    Keys.onUpPressed: manager.step(-1)
    Keys.onDownPressed: manager.step(1)
    Keys.onReturnPressed: if (manager.current && !manager.isOpen) manager.use(manager.current.path)
    Connections {
        target: Document
        function onNotice(text) { if (manager.visible && !manager.editor.visible) manager.errorText = text; }
        function onCollectionCopied(path) { if (path !== "") manager.picked = path; }
    }
    Connections {
        target: manager.editor
        function onVisibleChanged() { if (manager.visible && !manager.editor.visible) manager.forceActiveFocus(); }
    }

    Rectangle { anchors.fill: parent; color: Theme.c.window; opacity: 0.65 }
    MouseArea { anchors.fill: parent; hoverEnabled: true; onClicked: manager.close(); onWheel: wheel => wheel.accepted = true }
    Rectangle {
        x: (parent.width - width) / 2
        y: (parent.height - height) / 2
        objectName: "collectionManagerFrame"
        DialogGeometry { minimumWidth: 620; minimumHeight: 400 }
        width: Math.min(parent.width - 48, 780)
        height: Math.min(parent.height - 48, 500)
        color: Theme.c.panelBackground
        border.color: Theme.c.accent
        radius: 3
        MouseArea { anchors.fill: parent; onClicked: manager.forceActiveFocus() }

        Text {
            id: title
            anchors { left: parent.left; top: parent.top; margins: 16 }
            text: qsTr("Collection Manager")
            font { pixelSize: 14; bold: true }
            color: Theme.c.text
        }
        Rectangle {
            id: box
            anchors { left: parent.left; right: actions.left; top: title.bottom; bottom: problem.top; margins: 16; bottomMargin: 6 }
            color: Theme.c.window
            border.color: Theme.c.border
            ListView {
                id: list
                anchors { fill: parent; margins: 1 }
                clip: true
                interactive: false
                boundsBehavior: Flickable.StopAtBounds
                NoDragScroll {}
                model: manager.rows
                delegate: Rectangle {
                    id: row
                    required property var modelData
                    readonly property bool heading: row.modelData.heading !== undefined
                    objectName: row.heading ? "managerHeading" : "managerRow"
                    readonly property string name: row.heading ? row.modelData.heading : row.modelData.name
                    width: list.width
                    height: row.heading ? 26 : 36
                    color: row.heading ? Theme.c.panelHeader
                         : row.modelData.path === manager.picked ? Theme.c.panelHeaderActive : "transparent"
                    Rectangle {
                        visible: !row.heading && row.modelData.path === manager.picked
                        width: 2; height: parent.height; color: Theme.c.accent
                    }
                    Text {
                        id: label
                        anchors { left: parent.left; leftMargin: row.heading ? 8 : 14; right: state.left; rightMargin: 8 }
                        y: row.heading ? 6 : 4
                        text: row.name
                        font { pixelSize: 11; bold: row.heading }
                        color: row.heading ? Theme.c.textMuted : Theme.c.text
                        elide: Text.ElideRight
                    }
                    Text {
                        visible: !row.heading
                        anchors { left: label.left; right: parent.right; rightMargin: 8; top: label.bottom; topMargin: 1 }
                        text: row.modelData.path || ""
                        font.pixelSize: 10
                        color: Theme.c.textMuted
                        elide: Text.ElideMiddle
                    }
                    Text {
                        id: state
                        anchors { right: parent.right; rightMargin: 8 }
                        y: 4
                        text: !row.heading && row.modelData.path === Document.projectPath ? qsTr("Open") : ""
                        font.pixelSize: 11
                        color: Theme.c.accent
                    }
                    MouseArea {
                        anchors.fill: parent
                        enabled: !row.heading
                        onClicked: { manager.forceActiveFocus(); manager.picked = row.modelData.path; }
                        onDoubleClicked: if (row.modelData.path !== Document.projectPath) manager.use(row.modelData.path)
                    }
                }
            }
        }
        component Action: DialogButton { width: actions.width }
        Column {
            id: actions
            anchors { right: parent.right; top: title.bottom; margins: 16 }
            width: 170
            spacing: 6
            Action {
                objectName: "managerOpen"; text: qsTr("Open"); primary: true
                enabled: manager.current !== null && !manager.isOpen
                onClicked: manager.use(manager.current.path)
            }
            Action { objectName: "managerRename"; text: qsTr("Rename…"); enabled: manager.current !== null; onClicked: manager.ask("rename") }
            Item { width: 1; height: 4 }
            Action {
                objectName: "managerCopy"
                text: manager.current && manager.current.global ? qsTr("Copy to This Project…") : qsTr("Copy to Global…")
                enabled: manager.current !== null && Document.hasProject
                onClicked: manager.ask("copy")
            }
            Action {
                objectName: "managerConsolidate"; text: qsTr("Consolidate…")
                enabled: manager.current !== null && Document.hasProject
                onClicked: manager.ask("consolidate")
            }
            Item { width: 1; height: 4 }
            Action {
                text: qsTr("Show Folder")
                enabled: manager.current !== null
                onClicked: Qt.openUrlExternally("file://" + (manager.current.path.startsWith("/") ? "" : "/") + encodeURI(manager.current.path).replace(/#/g, "%23").replace(/\?/g, "%3F"))
            }
            Action {
                objectName: "managerForget"; text: qsTr("Remove from List")
                visible: manager.current !== null && manager.current.global
                enabled: !manager.isOpen
                onClicked: { manager.errorText = ""; Document.forgetCollection(manager.current.path); }
            }
            Action { objectName: "managerRemove"; text: qsTr("Move to Trash…"); enabled: manager.current !== null; onClicked: manager.ask("remove") }
        }
        Text {
            id: problem
            anchors { left: parent.left; right: parent.right; bottom: buttons.top; leftMargin: 16; rightMargin: 16; bottomMargin: 6 }
            text: manager.errorText
            color: Theme.c.warning
            font.pixelSize: 11
            wrapMode: Text.Wrap
        }
        Row {
            id: buttons
            anchors { left: parent.left; bottom: parent.bottom; margins: 16 }
            spacing: 8
            DialogButton { objectName: "managerNew"; text: qsTr("New…"); onClicked: manager.editor.open("new") }
            DialogButton { text: qsTr("Import…"); onClicked: manager.editor.open("import") }
            DialogButton {
                text: qsTr("Add Existing…")
                onClicked: {
                    manager.errorText = "";
                    const dir = FileDialog.directory(qsTr("Choose a .munkicast folder"), Document.collectionFolder);
                    if (dir && Document.addCollection(dir))
                        manager.picked = dir;
                }
            }
        }
        DialogButton {
            objectName: "managerClose"
            anchors { right: parent.right; bottom: parent.bottom; margins: 16 }
            text: qsTr("Close")
            onClicked: manager.close()
        }
    }
}
