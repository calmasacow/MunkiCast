// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound

import QtQuick
import QtQml
import QtQuick.Controls as Controls
import MunkiCast

Controls.MenuBar {
    id: bar
    objectName: "mainMenu"
    required property var mainWindow
    required property var collectionDialog
    required property var projectDialog
    property bool statusBarVisible: true
    /// The Edit page is in front: Undo, Copy and Paste mean its timeline, and it has menus of
    /// its own.
    property bool editActive: false
    readonly property bool editable: Document.selectedNode !== "" && !Document.nodeProperties.locked
    // Invokables do not notify bindings. Use revision in control flow here and in checked
    // states below; a discarded read otherwise leaves dock menus stale after layout edits.
    readonly property var extraPanels: {
        if (Workspace.revision < 0) return [];
        const ids = Workspace.closedPanels.slice();
        for (let i = 0; i < Workspace.panelCount; ++i) {
            for (const id of Workspace.panelAt(i).tabs) {
                if (ids.indexOf(id) < 0) ids.push(id);
            }
        }
        return ids.filter(id => /^(program|scenes|sources):/.test(id));
    }
    function showPanel(id) {
        Workspace.openPanel(id);
        Workspace.activate(id);
    }

    PreferencesDialog { id: preferences }
    BrowserDocksDialog { id: browserDocks; parent: bar.mainWindow.contentItem }
    WebsocketSettingsDialog { id: websocketSettings }
    McpSettingsDialog { id: mcpSettings }

    // Parented to the window's content item, as FiltersDialog is: an overlay inside the menu
    // bar would be clipped to 28 pixels of height.
    CacheConfirm {
        id: cacheConfirm
        parent: bar.mainWindow.contentItem
        anchors.fill: parent
        // Above the progress overlay: confirming a rebuild is what *starts* the build, so the
        // two are briefly on screen together.
        z: 10001
    }

    implicitHeight: 28
    rightPadding: 64
    background: Rectangle { color: Theme.c.panelHeader }
    delegate: Controls.MenuBarItem {
        id: heading
        objectName: "mainMenuHeading"
        implicitHeight: 28
        font.pixelSize: 12
        contentItem: Text {
            text: heading.text.replace(/&/g, "")
            font: heading.font
            color: Theme.c.text
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
        background: Rectangle {
            color: heading.highlighted ? Theme.c.panelHeaderActive : "transparent"
        }
    }

    component Entry: Controls.MenuItem {
        id: entry
        /// The key that does the same, written at the right.
        property string keys: ""
        implicitHeight: 28
        font.pixelSize: 12
        contentItem: Text {
            leftPadding: 24
            rightPadding: 20
            text: entry.text
            font: entry.font
            color: entry.enabled ? Theme.c.text : Theme.c.textMuted
            opacity: entry.enabled ? 1 : 0.55
            verticalAlignment: Text.AlignVCenter
            Text {
                anchors { right: parent.right; rightMargin: 12; verticalCenter: parent.verticalCenter }
                text: entry.keys
                font.pixelSize: 11
                color: Theme.c.textMuted
            }
        }
        indicator: Text {
            x: 8
            anchors.verticalCenter: parent.verticalCenter
            text: entry.checked ? "\u2713" : ""
            color: Theme.c.accent
        }
        background: Rectangle {
            color: entry.highlighted ? Theme.c.panelHeaderActive : "transparent"
        }
    }
    component Menu: Controls.Menu {
        implicitWidth: 264
        padding: 4
        delegate: Entry {}
        background: Rectangle {
            color: Theme.c.panelBackground
            border.color: Theme.c.border
            radius: 3
        }
    }
    /// One of the Edit page's actions. `act` is its name, and its title, its key and whether
    /// it can be done now all come from there.
    component PageEntry: Entry {
        id: act
        required property string verb
        // Asked again when any of these changes: what can be done depends on what is picked.
        // Uses `Edit.revision` and `Edit.sourceKey` instead of `Edit.timeline` / `Edit.source` so
        // fifty menu entries never convert maps or hundreds of clips to JavaScript on every edit.
        readonly property bool can: Edit.hasTimeline && (Edit.selection, Edit.revision, Edit.sourceKey,
                                                         Edit.canPerform(act.verb))
        enabled: act.can
        keys: Shortcuts.keyFor("timeline." + act.verb)
        onTriggered: Edit.perform(act.verb)
    }
    component Pending: Entry { enabled: false }
    component Divider: Controls.MenuSeparator {
        contentItem: Rectangle { implicitHeight: 1; color: Theme.c.border }
    }

    Menu {
        id: fileMenu
        title: qsTr("&File")
        // A project is a folder, so making one is choosing where it goes. It is not a scene
        // collection: a project holds the collections along with the recordings, timelines,
        // graphics and settings that go with them.
        Entry {
            objectName: "menuNewProject"
            text: qsTr("New Project...")
            onTriggered: bar.projectDialog.open()
        }
        Entry {
            objectName: "menuOpenProject"
            text: qsTr("Open Project...")
            onTriggered: {
                const dir = FileDialog.directory(qsTr("Open Project"),
                                                 Document.openProjectPath);
                if (dir)
                    Document.openProject(dir);
            }
        }
        Menu {
            id: recentMenu
            objectName: "menuRecentProjects"
            title: qsTr("Recent Projects")
            enabled: Document.recentProjects.length > 0
            Instantiator {
                model: Document.recentProjects
                delegate: Entry {
                    required property var modelData
                    text: modelData.name
                    // The open one is already named in the status bar; a row that reopens
                    // what is open does nothing an operator wanted.
                    visible: modelData.path !== Document.openProjectPath
                    height: visible ? implicitHeight : 0
                    enabled: visible
                    onTriggered: Document.openProject(modelData.path)
                }
                onObjectAdded: (index, object) => recentMenu.insertItem(recentMenu.count, object)
                onObjectRemoved: (index, object) => recentMenu.removeItem(object)
            }
        }
        Divider {}
        Entry {
            text: qsTr("Save Project")
            enabled: Document.projectPath !== ""
            onTriggered: Document.save()
        }
        Entry {
            objectName: "menuExportProject"
            text: qsTr("Export Project...")
            enabled: Document.projectPath !== ""
            onTriggered: bar.collectionDialog.open("export")
        }
        Divider {}
        Entry {
            objectName: "menuShowRecordings"
            text: qsTr("Show Recordings")
            onTriggered: Workspace.showWorkspace("Media")
        }
        Entry {
            objectName: "menuShowProjectFolder"
            text: qsTr("Show Project Folder")
            enabled: Document.hasProject
            onTriggered: Document.showOpenProjectFolder()
        }
        Divider {}
        Entry {
            text: qsTr("Exit")
            onTriggered: {
                Document.save();
                if (Document.dirty)
                    bar.mainWindow.report(qsTr("Project has unsaved changes. Save successfully before exiting."));
                else bar.mainWindow.close();
            }
        }
    }
    Menu {
        title: qsTr("&Edit")
        Entry {
            objectName: "menuUndo"
            text: qsTr("Undo")
            enabled: bar.editActive ? Edit.canUndo : Document.canUndo
            onTriggered: bar.editActive ? Edit.undo() : Document.undo()
        }
        Entry {
            text: qsTr("Redo")
            enabled: bar.editActive ? Edit.canRedo : Document.canRedo
            onTriggered: bar.editActive ? Edit.redo() : Document.redo()
        }
        Divider {}
        Entry {
            text: qsTr("Copy")
            enabled: bar.editActive ? Edit.selection.length > 0 : Document.selectedNode !== ""
            onTriggered: bar.editActive ? Edit.perform("copy") : Document.copySelectedNode()
        }
        Entry {
            text: qsTr("Paste")
            onTriggered: bar.editActive ? Edit.perform("paste") : Document.paste()
        }
        Pending { text: qsTr("Paste (Duplicate)") }
        Divider {}
        Pending { text: qsTr("Copy Filters") }
        Pending { text: qsTr("Paste Filters") }
        Divider {}
        Entry { objectName: "menuPreferences"; text: qsTr("Preferences…"); onTriggered: preferences.open() }
        Divider {}
        Menu {
            title: qsTr("Transform")
            enabled: bar.editable
            Entry { text: qsTr("Reset Transform"); onTriggered: Document.resetTransform() }
            Entry { text: qsTr("Rotate 90 degrees clockwise"); onTriggered: Document.rotateBy(90) }
            Entry { text: qsTr("Rotate 90 degrees counterclockwise"); onTriggered: Document.rotateBy(-90) }
            Entry { text: qsTr("Flip Horizontal"); onTriggered: Document.flipHorizontal() }
            Entry { text: qsTr("Flip Vertical"); onTriggered: Document.flipVertical() }
            Divider {}
            Entry { text: qsTr("Fit to Canvas"); onTriggered: Document.fitToCanvas(false) }
            Entry { text: qsTr("Stretch to Canvas"); onTriggered: Document.fitToCanvas(true) }
            Entry { text: qsTr("Center on Canvas"); onTriggered: Document.centerOnCanvas(true, true) }
        }
        Menu {
            title: qsTr("Order")
            enabled: bar.editable
            Entry { text: qsTr("Move Up"); onTriggered: Document.moveNode(Document.selectedNode, -1) }
            Entry { text: qsTr("Move Down"); onTriggered: Document.moveNode(Document.selectedNode, 1) }
            Entry { text: qsTr("Move to Top"); onTriggered: Document.moveSelectedToEnd(true) }
            Entry { text: qsTr("Move to Bottom"); onTriggered: Document.moveSelectedToEnd(false) }
        }
        Pending { text: qsTr("Preview Scaling") }
        Pending { text: qsTr("Lock Preview") }
        Divider {}
        Entry { text: qsTr("Advanced Audio Properties"); onTriggered: bar.showPanel("audio-mixer") }
    }
    Menu {
        // Alt+V is Paste Attributes on the Edit page, and a menu's letter takes the key first.
        title: bar.editActive ? qsTr("View") : qsTr("&View")
        Entry { text: qsTr("Reset UI"); onTriggered: Workspace.resetLayout() }
        Entry {
            text: qsTr("Fullscreen Interface")
            checkable: true
            checked: bar.mainWindow.visibility === Window.FullScreen
            onTriggered: checked ? bar.mainWindow.showFullScreen() : bar.mainWindow.showNormal()
        }
        Divider {}
        Pending { text: qsTr("Dock Toolbars") }
        Pending { text: qsTr("Source Icons") }
        Entry {
            objectName: "menuStatusBar"
            text: qsTr("Status Bar")
            checkable: true
            checked: bar.statusBarVisible
            onTriggered: bar.statusBarVisible = checked
        }
        Divider {}
        Entry { text: qsTr("Stats"); onTriggered: bar.showPanel("broadcast-stats") }
        Pending { text: qsTr("Open Multiview") }
        Pending { text: qsTr("Always On Top") }
    }
    Menu {
        id: docks
        title: qsTr("&Docks")
        Pending { text: qsTr("Lock Docks") }
        Entry { objectName: "menuSaveLayout"; text: qsTr("Save Layout"); onTriggered: Workspace.saveLayoutNow() }
        Entry { objectName: "menuRecallLayout"; text: qsTr("Recall Saved Layout"); onTriggered: Workspace.recallLayout() }
        Entry { text: qsTr("Reset Docks"); onTriggered: Workspace.resetLayout() }
        Divider {}
        Entry {
            objectName: "menuBrowserDocks"
            text: qsTr("Custom Browser Docks…")
            onTriggered: browserDocks.open()
        }
        Menu {
            id: browserMenu
            title: qsTr("Browser Docks")
            enabled: Workspace.browserDocks.length > 0
            Instantiator {
                model: Workspace.browserDocks
                delegate: Entry {
                    required property var modelData
                    text: modelData.name
                    checkable: true
                    checked: Workspace.revision >= 0 && Workspace.layoutHasPanel(modelData.id)
                    onTriggered: checked ? bar.showPanel(modelData.id) : Workspace.closePanel(modelData.id)
                }
                onObjectAdded: (index, object) => browserMenu.insertItem(index, object)
                onObjectRemoved: (index, object) => browserMenu.removeItem(object)
            }
        }
        Instantiator {
            model: ["audio-mixer", "broadcast-stats", "program", "outputs", "properties",
                    "canvas", "favourites", "scenes", "sources", "controls", "info", "log", "shortcuts"]
            delegate: Entry {
                required property string modelData
                text: Workspace.title(modelData)
                checkable: true
                checked: Workspace.revision >= 0 && Workspace.layoutHasPanel(modelData)
                onTriggered: checked ? bar.showPanel(modelData) : Workspace.closePanel(modelData)
            }
            onObjectAdded: (index, object) => docks.insertItem(index + 7, object)
            onObjectRemoved: (index, object) => docks.removeItem(object)
        }
        Divider {}
        Menu {
            id: extraCanvases
            title: qsTr("Extra Canvases")
            enabled: bar.extraPanels.length > 0
            Instantiator {
                model: bar.extraPanels
                delegate: Entry {
                    required property string modelData
                    text: Workspace.title(modelData)
                    checkable: true
                    checked: Workspace.revision >= 0 && Workspace.layoutHasPanel(modelData)
                    onTriggered: checked ? bar.showPanel(modelData) : Workspace.closePanel(modelData)
                }
                onObjectAdded: (index, object) => extraCanvases.insertItem(index, object)
                onObjectRemoved: (index, object) => extraCanvases.removeItem(object)
            }
        }
        Entry {
            text: qsTr("Countdown Timers")
            checkable: true
            checked: Workspace.revision >= 0 && Workspace.layoutHasPanel("countdowns")
            onTriggered: checked ? bar.showPanel("countdowns") : Workspace.closePanel("countdowns")
        }
        Entry {
            text: qsTr("Graphics Live")
            checkable: true
            checked: Workspace.revision >= 0 && Workspace.layoutHasPanel("graphics-live")
            onTriggered: checked ? bar.showPanel("graphics-live") : Workspace.closePanel("graphics-live")
        }
        Pending { text: qsTr("Chat") }
        Pending { text: qsTr("Activity") }
        Pending { text: qsTr("Stream Info") }
        Pending { text: qsTr("Overlays") }
    }
    // The Edit page's own menus, there while it is in front and gone when it is not.
    Instantiator {
        active: bar.editActive
        model: [
            {title: qsTr("Trim"), rows: [
                [qsTr("Selection Mode"), "select-mode"], [qsTr("Trim Edit Mode"), "trim-mode"],
                [qsTr("Blade Edit Mode"), "blade-mode"], [qsTr("Dynamic Trim Mode"), "dynamic-trim"], [],
                [qsTr("Razor"), "razor"], [qsTr("Join Clips"), "join"], [],
                [qsTr("Select Nearest Edit Point"), "select-edit"], [qsTr("Edit Point Type"), "edit-type"],
                [qsTr("Toggle Video, Audio or Both"), "edit-side"], [],
                [qsTr("Trim Start to Playhead"), "trim-start"], [qsTr("Trim End to Playhead"), "trim-end"],
                [qsTr("Extend Edit"), "extend-edit"], [],
                [qsTr("Nudge One Frame Left"), "nudge-left"], [qsTr("Nudge One Frame Right"), "nudge-right"]]},
            {title: qsTr("Timeline"), rows: [
                [qsTr("Insert"), "insert"], [qsTr("Overwrite"), "overwrite"], [qsTr("Replace"), "replace"],
                [qsTr("Place on Top"), "place-on-top"], [qsTr("Append at End"), "append"],
                [qsTr("Ripple Overwrite"), "ripple-overwrite"], [qsTr("Fit to Fill"), "fit-to-fill"], [],
                [qsTr("Add Transition"), "transition"], [],
                [qsTr("Snapping"), "snapping"], [qsTr("Linked Selection"), "linked-selection"], [],
                [qsTr("Add Video Track"), "add-video-track"], [qsTr("Add Audio Track"), "add-audio-track"],
                [qsTr("Delete Empty Tracks"), "delete-empty-tracks"], [qsTr("Delete Gaps"), "close-gaps"], [],
                [qsTr("Zoom to Fit"), "zoom-fit"], [qsTr("Export Timeline…"), "deliver"]]},
            {title: qsTr("Clip"), rows: [
                [qsTr("Enable Clip"), "enable"], [qsTr("Link or Unlink Clips"), "link"],
                [qsTr("Change Clip Speed…"), "change-speed"], [qsTr("Add Speed Point"), "speed-point"],
                [qsTr("Reset Speed"), "clear-speed-points"], [qsTr("Freeze Frame"), "freeze"],
                [qsTr("Paste Attributes…"), "paste-attributes"], [qsTr("Rename Clip…"), "rename"], [],
                [qsTr("Move Clip Up a Track"), "clip-up"], [qsTr("Move Clip Down a Track"), "clip-down"],
                [qsTr("Swap Towards Left"), "swap-left"], [qsTr("Swap Towards Right"), "swap-right"], [],
                [qsTr("New Compound Clip…"), "compound"], [qsTr("Decompose in Place"), "decompose"],
                [qsTr("Open in Timeline"), "open-in-timeline"], [],
                [qsTr("Add Flag"), "flag"], [qsTr("Clear Flags"), "clear-flags"]]},
            {title: qsTr("Mark"), rows: [
                [qsTr("Mark In"), "mark-in"], [qsTr("Mark Out"), "mark-out"],
                [qsTr("Clear In and Out"), "clear-range"], [qsTr("Mark Clip"), "mark-clip"],
                [qsTr("Mark Selection"), "mark-selection"], [],
                [qsTr("Add Marker"), "marker"], [qsTr("Modify Marker…"), "modify-marker"],
                [qsTr("Delete Marker"), "delete-marker"], [],
                [qsTr("Previous Marker"), "previous-marker"], [qsTr("Next Marker"), "next-marker"],
                [qsTr("Match Frame"), "match-frame"]]}
        ]
        delegate: Menu {
            id: page
            required property var modelData
            required property int index
            title: page.modelData.title
            Instantiator {
                model: page.modelData.rows
                delegate: PageRow { required property var modelData; row: modelData }
                onObjectAdded: (index, object) => page.insertItem(index, object.made)
            }
        }
        onObjectAdded: (index, object) => bar.insertMenu(2 + index, object)
        onObjectRemoved: (index, object) => {
            // Taken, not removed: removing would destroy it, and it is not the bar's to destroy.
            for (let i = 0; i < bar.count; ++i)
                if (bar.menuAt(i) === object)
                    bar.takeMenu(i);
        }
    }
    component PageRow: QtObject {
        id: line
        property var row: []
        readonly property Item made: line.row.length > 0 ? line.entry : line.rule
        property PageEntry entry: PageEntry { text: line.row[0] || ""; verb: line.row[1] || "" }
        property Divider rule: Divider {}
    }
    // Top-level rather than inside Edit, because what it governs is the whole show: whether
    // this machine plays from local copies at all. The directory it keeps them in is in
    // Preferences, where the other machine-wide settings are.
    Menu {
        title: qsTr("Cachin&g")
        Entry {
            objectName: "menuCachingEnabled"
            text: qsTr("Enable Caching")
            checkable: true
            checked: AssetCache.enabled
            enabled: !AssetCache.building
            onTriggered: Preferences.setCachingEnabled(checked)
        }
        Divider {}
        Entry {
            objectName: "menuBuildCache"
            // Two entries rather than one that changes meaning. The single entry asked for
            // confirmation only when nothing was pending, so clicking it with work outstanding
            // started a build with no dialog at all -- which read as the dialog being broken.
            text: qsTr("Build Cache")
            // Enabled while caching is off on purpose: preparing the copies before switching
            // over is the order that does not interrupt a show.
            enabled: !AssetCache.building && AssetCache.pendingCount() > 0
            onTriggered: AssetCache.build(false)
        }
        Entry {
            objectName: "menuRebuildCache"
            text: qsTr("Rebuild Cache")
            enabled: !AssetCache.building
            onTriggered: cacheConfirm.ask("rebuild")
        }
        Entry {
            objectName: "menuDeleteCache"
            text: qsTr("Delete Cache")
            enabled: !AssetCache.building
            onTriggered: cacheConfirm.ask("clear")
        }
    }
    Menu {
        title: qsTr("&Profile")
        Pending { text: qsTr("New...") }
        Pending { text: qsTr("Duplicate...") }
        Pending { text: qsTr("Rename...") }
        Pending { text: qsTr("Remove") }
        Divider {}
        Pending { text: qsTr("Import...") }
        Pending { text: qsTr("Export...") }
        Divider {}
        Pending { text: qsTr("Profiles are not available yet") }
    }
    Menu {
        id: collectionsMenu
        title: qsTr("&Scene Collection")
        Entry { objectName: "menuCollectionNew"; text: qsTr("New..."); onTriggered: bar.collectionDialog.open("new") }
        Entry { objectName: "menuCollectionDuplicate"; text: qsTr("Duplicate..."); onTriggered: bar.collectionDialog.open("duplicate") }
        Entry { objectName: "menuCollectionRename"; text: qsTr("Rename..."); onTriggered: bar.collectionDialog.open("rename") }
        Entry { objectName: "menuCollectionRemove"; text: qsTr("Remove..."); onTriggered: bar.collectionDialog.open("remove") }
        Divider {}
        Entry { objectName: "menuCollectionImport"; text: qsTr("Import..."); onTriggered: bar.collectionDialog.open("import") }
        Entry { objectName: "menuCollectionExport"; text: qsTr("Export..."); onTriggered: bar.collectionDialog.open("export") }
        Divider {}
        Entry { text: qsTr("Project Problems"); onTriggered: bar.showPanel("info") }
        Divider {}
        Entry { text: Document.projectName; checkable: true; checked: true; enabled: false }
        Instantiator {
            model: Document.collections
            delegate: Entry {
                required property var modelData
                text: modelData.name
                visible: modelData.path !== Document.projectPath
                height: visible ? implicitHeight : 0
                enabled: visible
                onTriggered: Document.openCollection(modelData.path)
            }
            onObjectAdded: (index, object) => collectionsMenu.insertItem(collectionsMenu.count, object)
            onObjectRemoved: (index, object) => collectionsMenu.removeItem(object)
        }
    }
    Menu {
        // Alt+T is a transition on the Edit page.
        title: bar.editActive ? qsTr("Tools") : qsTr("&Tools")
        Pending { text: qsTr("Auto-Configuration Wizard") }
        Pending { text: qsTr("Plugin Manager") }
        Divider {}
        Pending { text: qsTr("Output Timer") }
        Pending { text: qsTr("Scripts") }
        Entry {
            objectName: "menuWebsocketSettings"
            text: qsTr("WebSocket Server Settings")
            onTriggered: websocketSettings.open()
        }
        Entry {
            objectName: "menuMcpSettings"
            text: qsTr("MCP Server Settings")
            onTriggered: mcpSettings.open()
        }
        Pending { text: qsTr("Source Profiler") }
    }
    Menu {
        title: qsTr("&Help")
        Entry { text: qsTr("Help Portal"); onTriggered: Qt.openUrlExternally("https://github.com/calmasacow/MunkiCast#readme") }
        Entry { text: qsTr("Visit Website"); onTriggered: Qt.openUrlExternally("https://github.com/calmasacow/MunkiCast") }
        Pending { text: qsTr("Join Discord Server") }
        Divider {}
        Entry { text: qsTr("Log"); onTriggered: bar.showPanel("log") }
        Pending { text: qsTr("Restart in Safe Mode") }
        Divider {}
        Pending { text: qsTr("What's New") }
        Pending { text: qsTr("Release Notes") }
        Entry { text: qsTr("About"); onTriggered: bar.mainWindow.report(qsTr("MunkiCast 0.0.1 - GPL-3.0-or-later. Disabled menu items are not implemented yet.")) }
    }
}
