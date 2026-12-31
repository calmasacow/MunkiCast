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
    required property var collectionManager
    required property var projectDialog
    readonly property bool statusBarVisible: Preferences.values.statusBar

    /// The page in front. File, Edit, View and Panels come first and Tools and Help last on every
    /// one; what is between them, and what those hold, is what that page has a use for.
    readonly property string page: Workspace.activeWorkspaceName
    readonly property bool showPage: Workspace.showPage
    readonly property bool editActive: bar.page === "Edit"
    /// Whose history Undo means here.
    readonly property var subject: bar.editActive ? Edit : bar.page === "Media" ? Media
                                 : bar.page === "Graphics" ? Graphics : Document
    readonly property bool editable: Document.selectedNode !== "" && !Document.nodeProperties.locked
    // Invokables do not notify bindings. Use revision in control flow here and in checked
    // states below; a discarded read otherwise leaves panel menus stale after layout edits.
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

    /// Ask the Media Pool for something, opening it if it was closed.
    function askPool(what) {
        if (!Workspace.layoutHasPanel("media-table"))
            Workspace.openPanel("media-table");
        Qt.callLater(() => Media.asked(what));
    }

    PreferencesDialog { id: preferences }
    BrowserDocksDialog { id: browserDocks; parent: bar.mainWindow.contentItem }
    ProfileDialog { id: profileDialog; parent: bar.mainWindow.contentItem; z: 300 }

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
        enabled: !heading.menu || heading.menu.enabled
        implicitHeight: 28
        font.pixelSize: 12
        contentItem: Text {
            text: heading.text.replace(/&/g, "")
            font: heading.font
            color: heading.enabled ? Theme.c.text : Theme.c.textMuted
            opacity: heading.enabled ? 1 : 0.55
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
        /// False on a page with no use for it, which takes it off the menu altogether.
        property bool shown: !entry.subMenu || entry.subMenu.shown !== false
        /// One that a Mac shows in the menu named after the application instead of here.
        property bool inAppMenu: false
        visible: entry.shown
        implicitHeight: entry.shown ? 28 : 0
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
        id: menu
        property bool shown: true

        // On a Mac these are the system's own menus, and Qt (6.12) gives those every row, `visible`
        // or not, and leaves one that is added later without its name, tick and state. So there a
        // row that is not for this page is taken out and put back when it is. Everywhere else
        // `rows` stays null and nothing below does anything.
        /// Every row there is, whether or not it is in the menu now.
        property var rows: null
        /// Those that belong in it now, with no two lines together and none at either end.
        readonly property var fitting: {
            const out = [];
            let rule = null;
            for (const row of menu.rows || []) {
                if (!row || !row.shown || row.inAppMenu)
                    continue;
                if (row.isRule) {
                    rule = out.length > 0 ? row : null;
                    continue;
                }
                if (rule)
                    out.push(rule);
                rule = null;
                out.push(row);
            }
            return out;
        }
        // Later, because a row can be what changes the page, and all of them change at once.
        onFittingChanged: if (menu.rows) Qt.callLater(menu.settle)
        /// Stands in a menu that would be empty, which the system would not fill again.
        property Item none: null
        property Component noneRow: Entry { enabled: false; text: qsTr("None") }
        Component.onCompleted: {
            if (Qt.platform.pluginName !== "cocoa")
                return;
            menu.none = menu.noneRow.createObject(null);
            const all = [];
            for (let i = 0; i < menu.count; ++i)
                all.push(menu.itemAt(i));
            menu.rows = all;
        }
        /// Add a row, at the end when `index` is -1.
        function put(index, item) {
            if (!menu.rows) {
                menu.insertItem(index, item);
                return;
            }
            const all = menu.rows.slice();
            all.splice(index < 0 ? all.length : index, 0, item);
            menu.rows = all;
        }
        function drop(item) {
            if (menu.rows)
                menu.rows = menu.rows.filter(row => row !== item);
            menu.removeItem(item);
        }
        function indexOfRow(item) {
            for (let i = 0; i < menu.count; ++i)
                if (menu.itemAt(i) === item)
                    return i;
            return -1;
        }
        /// Make what is in the menu what fits in it.
        function settle() {
            if (!menu.rows)
                return;
            const want = menu.fitting.length > 0 ? menu.fitting : [menu.none];
            const now = [];
            for (let i = 0; i < menu.count; ++i)
                if (!menu.itemAt(i).inAppMenu)
                    now.push(menu.itemAt(i));
            if (now.length === want.length && now.every((row, i) => row === want[i]))
                return;
            // All of them again, from the top, each before a spare one that goes in first. Qt puts a
            // row that has none after it, or only a Copy or a Paste, after what the system adds to
            // an Edit menu.
            const spare = menu.noneRow.createObject(null);
            menu.insertItem(0, spare);
            for (const row of now)
                menu.takeItem(menu.indexOfRow(row));
            for (const row of want) {
                // One without rows as it goes in would stay without.
                if (row.subMenu)
                    row.subMenu.settle();
                menu.insertItem(menu.indexOfRow(spare), row);
            }
            // Which also makes Qt tell the system the names, ticks and states of the rest.
            menu.takeItem(menu.indexOfRow(spare));
            spare.destroy();
        }

        implicitWidth: 264
        padding: 4
        delegate: Entry {}
        background: Rectangle {
            color: Theme.c.panelBackground
            border.color: Theme.c.border
            radius: 3
        }
    }
    /// A row of a page's own menu: [text, action, may it be done, key, is it on]. On the Edit page
    /// the action is a name, and whether it can be done now and its key all come from that.
    component PageEntry: Entry {
        id: act
        property var row: []
        readonly property bool named: typeof act.row[1] === "string"
        // Asked again when any of these changes: what can be done depends on what is picked.
        // Uses `Edit.revision` and `Edit.sourceKey` instead of `Edit.timeline` / `Edit.source` so
        // fifty menu entries never convert maps of hundreds of clips to JavaScript on every edit.
        readonly property bool can: act.named
            ? Edit.hasTimeline && (Edit.selection, Edit.revision, Edit.sourceKey,
                                   Edit.canPerform(act.row[1]))
            : !!act.row[1] && (!act.row[2] || !!act.row[2]())
        text: act.row[0] || ""
        enabled: act.can
        keys: act.named ? Shortcuts.keyFor("timeline." + act.row[1])
            : act.row[3] ? Shortcuts.keyFor(act.row[3]) : ""
        checkable: !!act.row[4]
        checked: act.row[4] ? !!act.row[4]() : false
        onTriggered: act.named ? Edit.perform(act.row[1]) : act.row[1]()
    }
    component Pending: Entry { enabled: false }
    component Divider: Controls.MenuSeparator {
        property bool shown: true
        readonly property bool isRule: true
        visible: shown
        height: shown ? implicitHeight : 0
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
                    shown: modelData.path !== Document.openProjectPath
                    enabled: shown
                    onTriggered: Document.openProject(modelData.path)
                }
                onObjectAdded: (index, object) => recentMenu.put(-1, object)
                onObjectRemoved: (index, object) => recentMenu.drop(object)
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
            inAppMenu: true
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
            enabled: bar.subject.canUndo
            keys: Shortcuts.keyFor("edit.undo")
            onTriggered: bar.subject.undo()
        }
        Entry {
            text: qsTr("Redo")
            enabled: bar.subject.canRedo
            keys: Shortcuts.keyFor("edit.redo")
            onTriggered: bar.subject.redo()
        }
        Divider { shown: bar.page !== "Encode" }
        Entry {
            shown: bar.showPage || bar.editActive
            text: qsTr("Copy")
            enabled: bar.editActive ? Edit.selection.length > 0 : Document.selectedNode !== ""
            onTriggered: bar.editActive ? Edit.perform("copy") : Document.copySelectedNode()
        }
        Entry {
            shown: bar.showPage || bar.editActive
            text: qsTr("Paste")
            onTriggered: bar.editActive ? Edit.perform("paste") : Document.paste()
        }
        Pending { shown: bar.showPage; text: qsTr("Paste (Duplicate)") }
        PageEntry {
            shown: bar.page === "Media"
            row: [qsTr("Select All"), () => Media.perform("select-all"), () => Media.hasProject, "media.select-all"]
        }
        PageEntry {
            shown: bar.page === "Media"
            row: [qsTr("Deselect All"), () => Media.perform("deselect"), () => Media.pickedCount > 0, "media.deselect"]
        }
        PageEntry {
            shown: bar.page === "Media"
            row: [qsTr("Remove From Bin"), () => Media.perform("remove"), () => Media.pickedCount > 0, "media.remove"]
        }
        PageEntry {
            shown: bar.page === "Graphics"
            row: [qsTr("Duplicate Layer"), () => Graphics.duplicateSelectedLayer(), () => Graphics.selectedLayer !== "" && !Graphics.rehearsing]
        }
        PageEntry {
            shown: bar.page === "Graphics"
            row: [qsTr("Delete Layer"), () => Graphics.removeSelectedLayer(), () => Graphics.selectedLayer !== "" && !Graphics.rehearsing]
        }
        Divider { shown: bar.showPage }
        Pending { shown: bar.showPage; text: qsTr("Copy Filters") }
        Pending { shown: bar.showPage; text: qsTr("Paste Filters") }
        Divider {}
        Entry { objectName: "menuPreferences"; inAppMenu: true; text: qsTr("Preferences…"); onTriggered: preferences.open() }
        Divider { shown: bar.showPage }
        Menu {
            title: qsTr("Transform")
            shown: bar.showPage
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
            shown: bar.showPage
            enabled: bar.editable
            Entry { text: qsTr("Move Up"); onTriggered: Document.moveNode(Document.selectedNode, -1) }
            Entry { text: qsTr("Move Down"); onTriggered: Document.moveNode(Document.selectedNode, 1) }
            Entry { text: qsTr("Move to Top"); onTriggered: Document.moveSelectedToEnd(true) }
            Entry { text: qsTr("Move to Bottom"); onTriggered: Document.moveSelectedToEnd(false) }
        }
        Pending { shown: bar.showPage; text: qsTr("Preview Scaling") }
        Pending { shown: bar.showPage; text: qsTr("Lock Preview") }
        Divider { shown: bar.showPage }
        Entry { shown: bar.showPage; text: qsTr("Advanced Audio Properties"); onTriggered: bar.showPanel("audio-mixer") }
    }
    Menu {
        // Alt+V is Paste Attributes on the Edit page, and a menu's letter takes the key first.
        title: bar.editActive ? qsTr("View") : qsTr("&View")
        Entry { shown: bar.page !== "Encode"; text: qsTr("Reset UI"); onTriggered: Workspace.resetLayout() }
        Entry {
            text: qsTr("Fullscreen Interface")
            checkable: true
            checked: bar.mainWindow.visibility === Window.FullScreen
            onTriggered: checked ? bar.mainWindow.showFullScreen() : bar.mainWindow.showNormal()
        }
        Divider {}
        Pending { shown: bar.showPage; text: qsTr("Source Icons") }
        Entry {
            objectName: "menuStatusBar"
            text: qsTr("Status Bar")
            checkable: true
            checked: bar.statusBarVisible
            onTriggered: Preferences.set("statusBar", checked)
        }
        Divider {}
        Entry { shown: bar.showPage; text: qsTr("Stats"); onTriggered: bar.showPanel("broadcast-stats") }
        Pending { shown: bar.showPage; text: qsTr("Open Multiview") }
        Pending { text: qsTr("Always On Top") }
    }
    Menu {
        id: panels
        objectName: "menuPanels"
        title: qsTr("&Panels")
        // Encoder Flow has none to arrange.
        enabled: bar.page !== "Encode"
        Instantiator {
            model: Workspace.pagePanels
            delegate: Entry {
                required property string modelData
                objectName: "menuPanel"
                text: Workspace.title(modelData)
                checkable: true
                checked: Workspace.revision >= 0 && Workspace.layoutHasPanel(modelData)
                // Later, because closing one that is only a guest here takes this row away.
                onTriggered: {
                    const id = modelData;
                    if (checked)
                        bar.showPanel(id);
                    else
                        Qt.callLater(() => Workspace.closePanel(id));
                }
            }
            onObjectAdded: (index, object) => panels.put(index, object)
            onObjectRemoved: (index, object) => panels.drop(object)
        }
        Divider { shown: bar.showPage }
        Menu {
            id: extraCanvases
            title: qsTr("Extra Canvases")
            shown: bar.showPage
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
                onObjectAdded: (index, object) => extraCanvases.put(index, object)
                onObjectRemoved: (index, object) => extraCanvases.drop(object)
            }
        }
        Menu {
            id: browserMenu
            title: qsTr("Browser Panels")
            shown: bar.showPage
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
                onObjectAdded: (index, object) => browserMenu.put(index, object)
                onObjectRemoved: (index, object) => browserMenu.drop(object)
            }
        }
        Entry {
            objectName: "menuBrowserDocks"
            shown: bar.showPage
            text: qsTr("Custom Browser Panels…")
            onTriggered: browserDocks.open()
        }
        Pending { shown: bar.showPage; text: qsTr("Chat") }
        Pending { shown: bar.showPage; text: qsTr("Activity") }
        Pending { shown: bar.showPage; text: qsTr("Stream Info") }
        Pending { shown: bar.showPage; text: qsTr("Overlays") }
        Divider { shown: bar.page !== "Encode" }
        Entry { objectName: "menuSaveLayout"; shown: bar.page !== "Encode"; text: qsTr("Save Layout"); onTriggered: Workspace.saveLayoutNow() }
        Entry { objectName: "menuRecallLayout"; shown: bar.page !== "Encode"; text: qsTr("Recall Saved Layout"); onTriggered: Workspace.recallLayout() }
        Entry { shown: bar.page !== "Encode"; text: qsTr("Reset Panels"); onTriggered: Workspace.resetLayout() }
        Pending { shown: bar.page !== "Encode"; text: qsTr("Lock Panels") }
    }
    /// The menus of the pages that are not the show's, between Panels and Tools.
    readonly property var pageMenus: bar.editActive ? bar.editMenus
                                   : bar.page === "Media" ? bar.mediaMenus
                                   : bar.page === "Graphics" ? bar.graphicsMenus : []
    readonly property var editMenus: [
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
    readonly property var mediaMenus: {
        const project = () => Media.hasProject;
        const picked = () => Media.pickedCount > 0;
        const one = () => Media.pickedCount === 1;
        const pool = (text, what, key) => [text, () => bar.askPool(what), project, key];
        const verb = (text, name, can) => [text, () => Media.perform(name), can, "media." + name];
        return [
            {title: qsTr("Media"), rows: [
                pool(qsTr("Import Media…"), "import", "media.import"),
                pool(qsTr("Add Folder as Bins…"), "add-folder"),
                [qsTr("Copy and Verify a Card…"), () => Media.asked("copy-card"), project], [],
                pool(qsTr("New Bin…"), "new-bin", "media.new-bin"),
                pool(qsTr("New Smart Bin…"), "new-smart-bin"),
                pool(qsTr("New Shared Bin…"), "new-shared-bin"), [],
                pool(qsTr("Find Media"), "find", "media.find"),
                pool(qsTr("Find Missing Media…"), "find-missing"), [],
                [qsTr("Use Proxies"), () => Media.proxies = !Media.proxies, project, "", () => Media.proxies]]},
            {title: qsTr("Clip"), rows: [
                verb(qsTr("Good Take"), "good", picked), verb(qsTr("Reject"), "reject", picked), [],
                verb(qsTr("Rate 5 Stars"), "rate-5", picked), verb(qsTr("Rate 4 Stars"), "rate-4", picked),
                verb(qsTr("Rate 3 Stars"), "rate-3", picked), verb(qsTr("Rate 2 Stars"), "rate-2", picked),
                verb(qsTr("Rate 1 Star"), "rate-1", picked), verb(qsTr("Clear Rating"), "rate-0", picked), [],
                verb(qsTr("Add Keywords"), "keywords", picked), verb(qsTr("Rename…"), "rename", one), [],
                [qsTr("Find Scenes"), () => Media.findScenes(Media.selectedItem.key),
                 () => one() && Media.selectedItem.kind === "video" && !Media.selectedItem.offline],
                [qsTr("Sync Sound"), () => Media.syncSound(), () => Media.pickedCount > 1],
                [qsTr("Make Proxies"), () => Media.makeProxies(), picked], [],
                verb(qsTr("Previous Clip"), "previous-clip", project),
                verb(qsTr("Next Clip"), "next-clip", project)]}
        ];
    }
    readonly property var graphicsMenus: {
        const open = () => Graphics.hasGraphic;
        const still = () => Graphics.hasGraphic && !Graphics.rehearsing;
        const picked = () => Graphics.selectedLayer !== "" && !Graphics.rehearsing;
        const add = (text, kind) => [text, () => Graphics.addLayer(kind), still];
        const save = (text, format) => [text, () => Graphics.exportAs(format), open];
        const align = (text, across, side) => [text, () => Graphics.alignSelectedLayers(across, side), picked];
        return [
            {title: qsTr("Graphic"), rows: [
                [qsTr("New Graphic"), () => Graphics.createGraphic(qsTr("Graphic %1").arg(Graphics.graphics.length + 1)),
                 () => Document.hasProject],
                [qsTr("Duplicate Graphic"), () => Graphics.duplicateGraphic(), open],
                [qsTr("Save as Template"), () => Graphics.saveAsTemplate(), open], [],
                [qsTr("Rehearse"), () => Graphics.rehearse(!Graphics.rehearsing), open, "", () => Graphics.rehearsing], [],
                save(qsTr("Export as Web Page"), "html"), save(qsTr("Export for OGraf"), "ograf"),
                save(qsTr("Export for CasparCG"), "casparcg"), save(qsTr("Export for SPX"), "spx")]},
            {title: qsTr("Layer"), rows: [
                add(qsTr("Add Box"), "rect"), add(qsTr("Add Ellipse"), "ellipse"), add(qsTr("Add Text"), "text"),
                [qsTr("Add Picture…"), () => {
                    const path = FileDialog.pick(qsTr("Choose a picture"), "", true);
                    if (path !== "")
                        Graphics.addImage(path);
                }, still], [],
                align(qsTr("Align Left"), true, -1), align(qsTr("Centre Across"), true, 0),
                align(qsTr("Align Right"), true, 1), align(qsTr("Align Top"), false, -1),
                align(qsTr("Centre Down"), false, 0), align(qsTr("Align Bottom"), false, 1), [],
                [qsTr("Snapping"), () => Preferences.setSnapGraphics(!Preferences.snapGraphics), null, "",
                 () => Preferences.snapGraphics]]}
        ];
    }
    Instantiator {
        model: bar.pageMenus
        delegate: Menu {
            id: page
            required property var modelData
            title: page.modelData.title
            Instantiator {
                model: page.modelData.rows
                delegate: PageRow { required property var modelData; row: modelData }
                onObjectAdded: (index, object) => page.put(index, object.made)
            }
        }
        onObjectAdded: (index, object) => bar.insertMenu(4 + index, object)
        onObjectRemoved: (index, object) => bar.lift(object)
    }
    component PageRow: QtObject {
        id: line
        property var row: []
        readonly property Item made: line.row.length > 0 ? line.entry : line.rule
        property PageEntry entry: PageEntry { row: line.row }
        property Divider rule: Divider {}
    }

    /// Off the bar. Taken, not removed: removing would destroy it, and it is not the bar's to
    /// destroy.
    function lift(menu) {
        for (let i = 0; i < bar.count; ++i)
            if (bar.menuAt(i) === menu) {
                bar.takeMenu(i);
                return;
            }
    }

    /// The show's own menus. Encoder Flow is part of the show and plays nothing, so it has no
    /// use for the cache.
    readonly property var showMenus: bar.showPage ? [bar.cachingMenu, bar.profileMenu, bar.collectionsMenu]
                                   : bar.page === "Encode" ? [bar.profileMenu, bar.collectionsMenu] : []
    function arrange() {
        for (const menu of [bar.cachingMenu, bar.profileMenu, bar.collectionsMenu])
            bar.lift(menu);
        bar.showMenus.forEach((menu, i) => bar.insertMenu(4 + i, menu));
    }
    // Later, because the page can be changed from a row of one of these.
    onShowMenusChanged: Qt.callLater(bar.arrange)
    Component.onCompleted: bar.arrange()

    // Top-level rather than inside Edit, because what it governs is the whole show: whether
    // this machine plays from local copies at all. The directory it keeps them in is in
    // Preferences, where the other machine-wide settings are.
    property Controls.Menu cachingMenu: Menu {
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
    property Controls.Menu profileMenu: Menu {
        id: profileList
        title: qsTr("P&rofile")
        Entry { objectName: "menuProfileNew"; text: qsTr("New..."); onTriggered: profileDialog.open("new") }
        Entry { objectName: "menuProfileDuplicate"; text: qsTr("Duplicate..."); enabled: Document.profile !== ""; onTriggered: profileDialog.open("duplicate") }
        Entry { objectName: "menuProfileRename"; text: qsTr("Rename..."); enabled: Document.profile !== ""; onTriggered: profileDialog.open("rename") }
        Entry { objectName: "menuProfileRemove"; text: qsTr("Remove..."); enabled: Document.profiles.length > 1; onTriggered: profileDialog.open("remove") }
        Divider {}
        Pending { text: qsTr("Import...") }
        Pending { text: qsTr("Export...") }
        Divider {}
        Instantiator {
            model: Document.profiles
            delegate: Entry {
                id: profileRow
                required property var modelData
                readonly property bool used: Document.profile === profileRow.modelData.id
                objectName: "menuProfile"
                text: profileRow.modelData.name
                checkable: profileRow.used
                checked: profileRow.used
                enabled: !profileRow.used
                // Later, because switching makes these rows again.
                onTriggered: {
                    const id = profileRow.modelData.id;
                    Qt.callLater(() => Document.switchProfile(id));
                }
            }
            onObjectAdded: (index, object) => profileList.put(-1, object)
            onObjectRemoved: (index, object) => profileList.drop(object)
        }
    }
    property Controls.Menu collectionsMenu: Menu {
        id: collectionList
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
        Instantiator {
            model: {
                const own = Document.collections, global = Document.globalCollections;
                const rows = [];
                if (![...own, ...global].some(c => c.path === Document.projectPath))
                    rows.push({name: Document.projectName, path: Document.projectPath});
                if (Document.hasProject)
                    rows.push({heading: qsTr("In This Project")}, ...own, {heading: qsTr("Global")},
                              ...(global.length > 0 ? global : [{heading: "    " + qsTr("None yet")}]));
                else
                    rows.push(...own);
                return rows;
            }
            delegate: Entry {
                id: row
                required property var modelData
                readonly property bool current: row.modelData.path !== undefined && row.modelData.path === Document.projectPath
                objectName: row.modelData.path ? "menuCollection" : "menuCollectionHeading"
                text: row.modelData.heading !== undefined ? row.modelData.heading
                    : (Document.hasProject ? "    " : "") + row.modelData.name
                checkable: row.current
                checked: row.current
                enabled: row.modelData.path !== undefined && !row.current
                // Later, because opening one makes these rows again.
                onTriggered: {
                    const path = row.modelData.path;
                    Qt.callLater(() => Document.openCollection(path));
                }
            }
            onObjectAdded: (index, object) => {
                const at = collectionList.rows ? collectionList.rows.indexOf(listEnd) : collectionList.indexOfRow(listEnd);
                collectionList.put(at, object);
            }
            onObjectRemoved: (index, object) => collectionList.drop(object)
        }
        Divider { id: listEnd }
        Entry { objectName: "menuCollectionManager"; text: qsTr("Collection Manager..."); onTriggered: bar.collectionManager.open() }
    }
    Menu {
        // Alt+T is a transition on the Edit page.
        title: bar.editActive ? qsTr("Tools") : qsTr("&Tools")
        Pending { shown: bar.showPage; text: qsTr("Auto-Configuration Wizard") }
        Pending { text: qsTr("Plugin Manager") }
        Divider {}
        Pending { shown: bar.showPage; text: qsTr("Output Timer") }
        Pending { text: qsTr("Scripts") }
        Entry {
            objectName: "menuWebsocketSettings"
            text: qsTr("WebSocket Server Settings")
            onTriggered: preferences.open("connections")
        }
        Entry {
            objectName: "menuMcpSettings"
            text: qsTr("MCP Server Settings")
            onTriggered: preferences.open("connections")
        }
        Pending { shown: bar.showPage; text: qsTr("Source Profiler") }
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
        Entry { inAppMenu: true; text: qsTr("About"); onTriggered: bar.mainWindow.report(qsTr("MunkiCast 0.0.1 - GPL-3.0-or-later. Disabled menu items are not implemented yet.")) }
    }
}
