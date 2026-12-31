// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls as Controls
import MunkiCast

Item {
    id: dialog
    objectName: "collectionDialog"
    anchors.fill: parent
    z: 300
    visible: false
    focus: visible
    property string mode: "new"
    property string collectionName: ""
    property string path: ""
    property string format: "OBS JSON"
    property int canvasWidth: 1920
    property int canvasHeight: 1080
    property int fpsNum: 60
    property int fpsDen: 1
    property string errorText: ""
    property string reportText: ""
    property bool busy: false
    readonly property bool isImport: mode === "import"
    readonly property bool isExport: mode === "export"
    /// The one it is about, which need not be the open one.
    property var subject: ({name: Document.projectName, path: Document.projectPath})
    /// A copy that goes on by itself, with every file the collection uses when consolidating.
    readonly property bool isCopy: mode === "copy" || mode === "consolidate"
    /// Whose the new one is, and the folder a global one goes into.
    readonly property bool asksWhere: Document.hasProject && (isCopy || isImport || mode === "new" || mode === "duplicate")
    property string where: "project"
    property string folder: ""
    readonly property string destination: dialog.asksWhere && dialog.where === "global" ? dialog.folder : ""
    property bool withMedia: true
    /// What there is to copy, once it has been looked at.
    property var found: null
    readonly property var copying: Document.collectionCopy
    readonly property bool copyRuns: dialog.isCopy && dialog.copying.name !== undefined

    function marked(scope) {
        return dialog.subject.name.replace(/ \((PROJECT|GLOBAL) SC\)$/, "") + (scope === "global" ? " (GLOBAL SC)" : " (PROJECT SC)");
    }
    function setWhere(scope) {
        // A name that was typed stays.
        if (dialog.isCopy && dialog.collectionName === dialog.marked(dialog.where))
            dialog.collectionName = dialog.marked(scope);
        dialog.where = scope;
    }
    readonly property string foundText: {
        const f = dialog.found;
        if (!f)
            return qsTr("Looking at what it uses…");
        const lines = [qsTr("Files in its own folder: %1. Recordings and exports there are not copied.").arg(f.own),
                       f.media === 0 ? qsTr("It uses no files from anywhere else.")
                     : dialog.withMedia ? qsTr("Files from elsewhere that will be copied: %1, %2.").arg(f.media).arg(f.mediaSize)
                     : qsTr("Files from elsewhere: %1, %2. The copy will go on using them where they are.").arg(f.media).arg(f.mediaSize)];
        if (f.missing.length > 0)
            lines.push(qsTr("Files that cannot be found: %1. They are listed at the end.").arg(f.missing.length));
        return lines.join("\n");
    }
    readonly property string heading: ({new: qsTr("New Scene Collection"), duplicate: qsTr("Duplicate Scene Collection"),
        rename: qsTr("Rename Scene Collection"), remove: qsTr("Remove Scene Collection"),
        copy: qsTr("Copy Scene Collection"), consolidate: qsTr("Consolidate and Create New"),
        import: qsTr("Import Scene Collection"), export: qsTr("Export Scene Collection"), report: qsTr("Report")})[mode] || ""

    /// `about` is {name, path, global}, or left out for the open one. A copy goes to the other side.
    function open(action, about) {
        mode = action;
        const openGlobal = Document.globalCollections.some(c => c.path === Document.projectPath);
        subject = about || {name: Document.projectName, path: Document.projectPath, global: openGlobal};
        where = action === "copy" ? (subject.global ? "project" : "global")
              : (action === "consolidate" ? subject.global : openGlobal) ? "global" : "project";
        folder = Document.collectionFolder;
        withMedia = true;
        found = null;
        collectionName = action === "duplicate" ? Document.projectName + qsTr(" Copy")
            : action === "new" || action === "import" ? ""
            : isCopy ? marked(where) : subject.name;
        if (isCopy)
            Document.measureCollection(subject.path);
        path = "";
        canvasWidth = Preferences.values.canvasWidth;
        canvasHeight = Preferences.values.canvasHeight;
        [fpsNum, fpsDen] = Preferences.values.canvasRate.split("/").map(Number);
        errorText = "";
        reportText = "";
        format = action === "export" ? "MunkiCast native" : "OBS JSON";
        visible = true;
        forceActiveFocus();
    }
    function close() { if (!busy) visible = false; }
    function browse() {
        const chosen = isExport ? FileDialog.saveFile(qsTr("Export Scene Collection"), path ||
                            collectionName.replace(/[/\\]/g, "_") + (format === "OBS JSON" ? ".json" : ".munkicast"))
            : format === "OBS JSON" ? FileDialog.pick(qsTr("Import OBS collection JSON"), path, false)
            : FileDialog.directory(qsTr("Select MunkiCast collection directory"), path);
        if (chosen) path = chosen;
        else errorText = FileDialog.lastError();
    }
    function accept() {
        forceActiveFocus(); // Flush field edits before the operation reads them.
        Qt.callLater(function() {
            if (dialog.mode === "report") { dialog.close(); return; }
            if (dialog.copyRuns) return;
            if (dialog.asksWhere && dialog.where === "global" && dialog.folder === "") {
                dialog.errorText = qsTr("Choose a folder for the scene collection.");
                return;
            }
            dialog.busy = true;
            dialog.errorText = "";
            let ok = false;
            if (dialog.isCopy) {
                // Goes on by itself; onCollectionCopied is the end of it.
                dialog.busy = Document.copyCollectionTo(dialog.subject.path, dialog.collectionName,
                    dialog.destination, dialog.withMedia || dialog.mode === "consolidate");
                return;
            }
            if (dialog.mode === "new" || dialog.mode === "duplicate")
                ok = Document.createCollection(dialog.collectionName, dialog.mode === "duplicate", dialog.destination);
            else if (dialog.mode === "rename") ok = Document.renameCollectionAt(dialog.subject.path, dialog.collectionName);
            else if (dialog.mode === "remove") ok = Document.removeCollectionAt(dialog.subject.path);
            else if (dialog.isImport) ok = Document.importCollection(dialog.path, dialog.format === "OBS JSON",
                dialog.collectionName, dialog.canvasWidth, dialog.canvasHeight, dialog.fpsNum, dialog.fpsDen, dialog.destination);
            else if (dialog.isExport) ok = Document.exportCollection(dialog.path, dialog.format === "OBS JSON");
            dialog.busy = false;
            if (ok && (dialog.isImport || dialog.isExport)) {
                dialog.reportText = Document.collectionReport;
                dialog.mode = "report";
            } else if (ok) dialog.close();
        });
    }
    Keys.onEscapePressed: copyRuns ? Document.cancelCollectionCopy() : close()
    Connections {
        target: Document
        function onNotice(text) { if (dialog.visible && dialog.mode !== "report") dialog.errorText = text; }
        function onCollectionMeasured(found) {
            if (dialog.visible && dialog.isCopy && found.path === dialog.subject.path)
                dialog.found = found;
        }
        function onCollectionCopied(path) {
            if (!dialog.isCopy)
                return;
            dialog.busy = false;
            if (path !== "") {
                dialog.reportText = Document.collectionReport;
                dialog.mode = "report";
            }
        }
    }
    Rectangle { anchors.fill: parent; color: Theme.c.window; opacity: 0.65 }
    MouseArea { anchors.fill: parent; onClicked: dialog.close(); onWheel: wheel => wheel.accepted = true }
    Rectangle {
        x: (parent.width - width) / 2
        y: (parent.height - height) / 2
        objectName: "collectionFrame"
        DialogGeometry { minimumWidth: 480; minimumHeight: 400 }
        width: Math.min(parent.width - 48, 680)
        height: Math.min(parent.height - 48, dialog.mode === "report" ? 540 : dialog.isImport ? 500 : 440)
        color: Theme.c.panelBackground
        border.color: Theme.c.accent
        radius: 3
        MouseArea { anchors.fill: parent; onClicked: {} }
        Text {
            id: title
            anchors { left: parent.left; top: parent.top; margins: 16 }
            text: dialog.heading
            font { pixelSize: 14; bold: true }
            color: Theme.c.text
        }
        Column {
            id: fields
            visible: dialog.mode !== "report"
            anchors { left: parent.left; right: parent.right; top: title.bottom; margins: 16 }
            spacing: 10
            Text {
                width: parent.width
                text: dialog.mode === "copy" ? qsTr("Makes a new scene collection. “%1” stays as it is.").arg(dialog.subject.name)
                    : dialog.mode === "consolidate" ? qsTr("Makes a new scene collection from “%1”, with every file it uses copied into the new one's folder. “%1” and the files stay as they are.").arg(dialog.subject.name)
                    : dialog.mode === "remove"
                    ? qsTr('Move "%1" to Trash?\n%2\nRestore it from Trash if needed. If it is the open one, another will open, or a blank one if none remain.').arg(dialog.subject.name).arg(dialog.subject.path)
                    : qsTr("Current collection is saved before switching. Existing export paths are never overwritten.")
                wrapMode: Text.Wrap
                color: Theme.c.textMuted
                font.pixelSize: 11
            }
            TextLine {
                objectName: "collectionNameField"
                visible: !dialog.isExport && dialog.mode !== "remove"
                width: parent.width; labelWidth: 110; label: qsTr("Name")
                value: dialog.collectionName
                enabled: !dialog.copyRuns
                onCommitted: newValue => dialog.collectionName = newValue
            }
            ChoiceField {
                objectName: "collectionWhere"
                visible: dialog.asksWhere; enabled: !dialog.copyRuns
                width: parent.width; labelWidth: 110; label: qsTr("Belongs to")
                choices: ["project", "global"]
                choiceLabels: ({project: qsTr("This project (%1)").arg(Document.openProjectName), global: qsTr("Global — every project can use it")})
                value: dialog.where
                onCommitted: newValue => dialog.setWhere(newValue)
            }
            TextLine {
                objectName: "collectionFolderField"
                visible: dialog.asksWhere && dialog.where === "global"; enabled: !dialog.copyRuns
                width: parent.width; labelWidth: 110; label: qsTr("In the folder")
                value: dialog.folder; browsable: true
                onCommitted: newValue => dialog.folder = newValue
                onBrowseRequested: {
                    const chosen = FileDialog.directory(qsTr("Where to put the scene collection"), dialog.folder);
                    if (chosen) dialog.folder = chosen;
                    else dialog.errorText = FileDialog.lastError();
                }
            }
            CheckLabel {
                objectName: "collectionWithMedia"
                visible: dialog.mode === "copy"; enabled: !dialog.copyRuns
                text: qsTr("Copy the media files it uses as well")
                checked: dialog.withMedia
                onToggled: dialog.withMedia = !dialog.withMedia
            }
            Text {
                objectName: "collectionFound"
                visible: dialog.isCopy
                width: parent.width; wrapMode: Text.Wrap; font.pixelSize: 11; color: Theme.c.textMuted
                text: dialog.foundText
            }
            Column {
                visible: dialog.copyRuns
                width: parent.width; spacing: 6
                Rectangle {
                    width: parent.width; height: 6; radius: 2
                    color: Theme.c.window; border.color: Theme.c.border
                    Rectangle {
                        objectName: "collectionCopyMeter"
                        x: 1; y: 1; height: 4; radius: 1; color: Theme.c.accent
                        width: (parent.width - 2) * Math.min(1, dialog.copying.progress || 0)
                    }
                }
                Text {
                    width: parent.width; elide: Text.ElideMiddle; font.pixelSize: 11; color: Theme.c.textMuted
                    text: dialog.copying.file || qsTr("Starting…")
                }
            }
            ChoiceField {
                visible: dialog.isImport || dialog.isExport
                width: parent.width; labelWidth: 110; label: qsTr("Format")
                choices: ["MunkiCast native", "OBS JSON"]; value: dialog.format
                onCommitted: newValue => { dialog.format = newValue; dialog.path = ""; }
            }
            TextLine {
                objectName: "collectionPathField"
                visible: dialog.isImport || dialog.isExport
                width: parent.width; labelWidth: 110
                label: dialog.isExport ? qsTr("New export path") : qsTr("Import path")
                value: dialog.path; browsable: true
                onCommitted: newValue => dialog.path = newValue
                onBrowseRequested: dialog.browse()
            }
            Text {
                visible: dialog.isImport && dialog.format === "OBS JSON"
                width: parent.width; wrapMode: Text.Wrap; font.pixelSize: 11; color: Theme.c.textMuted
                text: qsTr("OBS JSON does not include profile video settings. Enter its canvas size and exact frame rate.")
            }
            Row {
                visible: dialog.isImport && dialog.format === "OBS JSON"
                width: parent.width; spacing: 16
                NumberField { width: (parent.width - 16) / 2; labelWidth: 110; label: qsTr("Canvas width"); decimals: 0; minimum: 1; maximum: 8192; value: dialog.canvasWidth; onCommitted: v => dialog.canvasWidth = v }
                NumberField { width: (parent.width - 16) / 2; labelWidth: 110; label: qsTr("Canvas height"); decimals: 0; minimum: 1; maximum: 8192; value: dialog.canvasHeight; onCommitted: v => dialog.canvasHeight = v }
            }
            CanvasRateField {
                visible: dialog.isImport && dialog.format === "OBS JSON"
                width: (parent.width - 16) / 2; labelWidth: 110; label: qsTr("Frame rate")
                fps: dialog.fpsNum / dialog.fpsDen
                onPicked: (num, den) => { dialog.fpsNum = num; dialog.fpsDen = den; }
            }
            Text {
                visible: dialog.isExport; width: parent.width; wrapMode: Text.Wrap; font.pixelSize: 11; color: Theme.c.textMuted
                text: dialog.format === "OBS JSON"
                    ? qsTr("OBS export includes a compatibility report. Set OBS profile canvas/FPS separately; outputs and audio routing require review.")
                    : qsTr("Native export creates a .munkicast directory. Companion files copy with it; absolute external media references stay external.")
            }
        }
        Flickable {
            interactive: false
            clip: true
            contentHeight: reportView.height
            contentWidth: width
            boundsBehavior: Flickable.StopAtBounds
            NoDragScroll {}
            visible: dialog.mode === "report"
            anchors { left: parent.left; right: parent.right; top: title.bottom; bottom: buttons.top; margins: 16 }
            Controls.TextArea {
                id: reportView
                width: parent.width
                height: implicitHeight
                text: dialog.reportText; readOnly: true; selectByMouse: true; wrapMode: TextEdit.Wrap
                color: Theme.c.text; font.pixelSize: 12
                textFormat: TextEdit.PlainText
                background: Rectangle { color: Theme.c.window }
            }
        }
        Text {
            anchors { left: parent.left; right: parent.right; bottom: buttons.top; margins: 16 }
            visible: dialog.mode !== "report"; text: dialog.errorText
            color: Theme.c.text; font.pixelSize: 11; wrapMode: Text.WrapAnywhere
        }
        Row {
            id: buttons
            anchors { right: parent.right; bottom: parent.bottom; margins: 16 }
            spacing: 8
            DialogButton { text: qsTr("Cancel"); visible: dialog.mode !== "report"; enabled: !dialog.busy || dialog.copyRuns; onClicked: dialog.copyRuns ? Document.cancelCollectionCopy() : dialog.close() }
            DialogButton {
                objectName: "collectionAccept"
                text: dialog.busy ? qsTr("Working…") : ({new: qsTr("Create"), copy: qsTr("Copy"), consolidate: qsTr("Create"), duplicate: qsTr("Duplicate"), rename: qsTr("Rename"), remove: qsTr("Move to Trash"), import: qsTr("Import"), export: qsTr("Export"), report: qsTr("Done")})[dialog.mode]
                primary: true
                enabled: !dialog.busy && Document.collectionCopy.name === undefined
                onClicked: dialog.accept()
            }
        }
    }
}
