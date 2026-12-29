// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Window
import MunkiCast

/// Edit > Preferences: settings for this computer, not the collection.
///
/// Categories on the left, the settings of the one picked on the right. A change is kept as it is
/// made; only what interrupts something -- the renderer, a server -- waits for a button.
Window {
    id: dialog
    objectName: "preferencesDialog"
    title: qsTr("Preferences")
    width: 780; height: 640
    minimumWidth: 620; minimumHeight: 420
    color: Theme.c.panelBackground
    modality: Qt.ApplicationModal
    flags: Qt.Dialog | Qt.FramelessWindowHint

    property string category: "general"
    property string problem: ""
    /// Wide enough for the longest caption, and the column everything without one starts in.
    readonly property int labelWidth: 190
    readonly property var values: Preferences.values
    readonly property var categories: [
        {id: "general", name: qsTr("General"), page: general},
        {id: "interface", name: qsTr("Interface"), page: look},
        {id: "media", name: qsTr("Media and Cache"), page: media},
        {id: "editing", name: qsTr("Editing"), page: editing},
        {id: "graphics", name: qsTr("Graphics"), page: graphics},
        {id: "output", name: qsTr("Recording and Streaming"), page: output},
        {id: "audio", name: qsTr("Audio"), page: audio},
        {id: "performance", name: qsTr("Performance"), page: performance},
        {id: "connections", name: qsTr("Connections"), page: connections},
        {id: "shortcuts", name: qsTr("Shortcuts"), page: shortcuts}
    ]

    function open(which) {
        if (which)
            dialog.category = which;
        dialog.problem = "";
        dialog.show();
        dialog.requestActivate();
    }
    /// Show a category, once whatever was being typed has been kept.
    function turnTo(which) {
        dialog.contentItem.forceActiveFocus();
        dialog.problem = "";
        dialog.category = which;
    }
    function put(key, value) {
        dialog.problem = Preferences.set(key, value) ? ""
                       : qsTr("That could not be kept. A folder has to be a full path.");
    }
    function labels(rows, id, name) {
        const out = {};
        for (const row of rows)
            out[id(row)] = name(row);
        return out;
    }
    onClosing: dialog.contentItem.forceActiveFocus()
    Shortcut { sequence: "Escape"; enabled: dialog.visible && dialog.category !== "shortcuts"; onActivated: dialog.close() }

    // ---- one setting each -------------------------------------------------------------------

    component Section: Text {
        topPadding: 8
        width: parent ? parent.width : 0
        color: Theme.c.text
        font { pixelSize: 13; bold: true }
    }
    component Note: Text {
        x: dialog.labelWidth + 4
        width: parent ? parent.width - x : 0
        color: Theme.c.textMuted
        wrapMode: Text.WordWrap
        font.pixelSize: 11
    }
    component Check: CheckLabel {
        property string key: ""
        objectName: "preference-" + key
        x: dialog.labelWidth + 4
        width: parent ? parent.width - x : 0
        checked: key !== "" && dialog.values[key] === true
        onToggled: dialog.put(key, !checked)
    }
    component Number: NumberField {
        required property string key
        objectName: "preference-" + key
        width: parent ? parent.width : 0
        labelWidth: dialog.labelWidth
        decimals: 0
        steppers: true
        value: dialog.values[key]
        onCommitted: value => dialog.put(key, value)
    }
    component Choice: ChoiceField {
        required property string key
        objectName: "preference-" + key
        width: parent ? parent.width : 0
        labelWidth: dialog.labelWidth
        value: String(dialog.values[key])
        onCommitted: value => dialog.put(key, value)
    }
    component Folder: TextLine {
        required property string key
        objectName: "preference-" + key
        width: parent ? parent.width : 0
        labelWidth: dialog.labelWidth
        browsable: true
        value: dialog.values[key]
        onCommitted: value => dialog.put(key, value)
        onBrowseRequested: {
            const chosen = FileDialog.directory(label, dialog.values[key]);
            if (chosen !== "")
                dialog.put(key, chosen);
        }
    }
    /// The size and rate of something new: `about`Width, `about`Height and `about`Rate.
    component Format: Column {
        id: format
        required property string about
        readonly property string size: dialog.values[about + "Width"] + "x" + dialog.values[about + "Height"]
        readonly property var usual: ({
            "1280x720": qsTr("1280 x 720 HD"), "1920x1080": qsTr("1920 x 1080 Full HD"),
            "2560x1440": qsTr("2560 x 1440 QHD"), "3840x2160": qsTr("3840 x 2160 Ultra HD"),
            "1080x1920": qsTr("1080 x 1920 Vertical"), "1080x1080": qsTr("1080 x 1080 Square")
        })
        width: parent ? parent.width : 0
        spacing: 8
        ChoiceField {
            objectName: "preference-" + format.about + "Size"
            width: parent.width
            label: qsTr("Resolution"); labelWidth: dialog.labelWidth
            choices: format.usual[format.size] ? Object.keys(format.usual)
                                               : Object.keys(format.usual).concat([format.size])
            choiceLabels: format.usual[format.size] ? format.usual
                : Object.assign({[format.size]: qsTr("Custom")}, format.usual)
            value: format.size
            onCommitted: value => {
                const [w, h] = value.split("x").map(Number);
                dialog.put(format.about + "Width", w);
                dialog.put(format.about + "Height", h);
            }
        }
        Number { key: format.about + "Width"; label: qsTr("Width"); suffix: "px"; minimum: 16; maximum: 8192; step: 2 }
        Number { key: format.about + "Height"; label: qsTr("Height"); suffix: "px"; minimum: 16; maximum: 8192; step: 2 }
        Choice {
            key: format.about + "Rate"
            label: qsTr("Frame rate")
            choices: ["24000/1001", "24/1", "25/1", "30000/1001", "30/1", "50/1", "60000/1001", "60/1"]
            choiceLabels: ({"24000/1001": "23.976", "24/1": "24", "25/1": "25", "30000/1001": "29.97",
                            "30/1": "30", "50/1": "50", "60000/1001": "59.94", "60/1": "60"})
        }
    }

    // ---- the categories ---------------------------------------------------------------------

    Component {
        id: general
        Column {
            spacing: 8
            Section { text: qsTr("Projects") }
            Check { key: "reopenProject"; text: qsTr("Open the last project when MunkiCast starts") }
            Folder { key: "projectFolder"; label: qsTr("New projects go in"); placeholder: qsTr("Beside the open project") }
            Number { key: "autosaveSeconds"; label: qsTr("Save after a change"); suffix: qsTr("s"); minimum: 1; maximum: 300 }
            Note { text: qsTr("Nothing is saved while you are recording or streaming. It catches up afterwards.") }
            Section { text: qsTr("Closing") }
            Check { key: "confirmQuit"; text: qsTr("Ask before closing while recording or streaming") }
        }
    }
    Component {
        id: look
        Column {
            spacing: 8
            Section { text: qsTr("Appearance") }
            Check {
                key: "systemTheme"
                enabled: Theme.systemPresent()
                opacity: enabled ? 1 : 0.5
                text: qsTr("Use the colours of the desktop theme")
            }
            Note {
                visible: !Theme.systemPresent()
                text: qsTr("This desktop has no Omarchy theme to follow, so the built-in colours are used.")
            }
            Check { key: "statusBar"; text: qsTr("Show the status bar") }
            Number { key: "noticeSeconds"; label: qsTr("Messages stay for"); suffix: qsTr("s"); minimum: 2; maximum: 60 }
            Section { text: qsTr("Panels") }
            Check {
                text: qsTr("Show tabs on the Edit and Media pages' panels")
                checked: Preferences.editPage.tabs === true
                onToggled: Preferences.setEditPage("tabs", !checked)
            }
            Check {
                objectName: "showOutputMissedFrames"
                text: qsTr("Show output frames missed in Broadcast Stats")
                checked: Preferences.showOutputMissedFrames
                onToggled: Preferences.setShowOutputMissedFrames(!checked)
            }
            Section { text: qsTr("Project problems") }
            DialogButton {
                x: dialog.labelWidth + 4
                enabled: Document.hiddenProblems > 0
                text: Document.hiddenProblems > 0 ? qsTr("Show %1 Hidden").arg(Document.hiddenProblems)
                                                  : qsTr("None Hidden")
                onClicked: Document.showHiddenProblems()
            }
        }
    }
    Component {
        id: media
        Column {
            spacing: 8
            Section { text: qsTr("Show cache") }
            Check {
                enabled: !AssetCache.building
                text: qsTr("Play the show from prepared local copies")
                checked: AssetCache.enabled
                onToggled: Preferences.setCachingEnabled(!checked)
            }
            TextLine {
                objectName: "cacheDirField"
                width: parent.width
                label: qsTr("Folder"); labelWidth: dialog.labelWidth
                value: Preferences.cacheDir
                browsable: true
                function use(folder) {
                    dialog.problem = Preferences.setCacheDir(folder) ? ""
                        : qsTr("Could not save: the cache folder must be a full path.");
                }
                onCommitted: folder => use(folder)
                onBrowseRequested: {
                    const chosen = FileDialog.directory(qsTr("Select cache directory"), Preferences.cacheDir);
                    if (chosen !== "")
                        use(chosen);
                    else
                        dialog.problem = FileDialog.lastError();
                }
            }
            Row {
                x: dialog.labelWidth + 4
                spacing: 8
                DialogButton {
                    objectName: "clearCache"
                    text: qsTr("Clear Cache")
                    enabled: !AssetCache.building
                    onClicked: cacheConfirm.ask("clear")
                }
                DialogButton {
                    objectName: "rebuildCacheFromPreferences"
                    text: qsTr("Rebuild Cache")
                    enabled: !AssetCache.building
                    onClicked: cacheConfirm.ask("rebuild")
                }
            }
            Note {
                text: AssetCache.bytesHeld > 0
                    ? qsTr("Holding %1 MiB. Changing the folder does not move what is already prepared; the new one fills on the next build.")
                        .arg(Math.round(AssetCache.bytesHeld / 1048576))
                    : qsTr("Nothing is prepared yet.")
            }
            Section { text: qsTr("Proxies") }
            Check {
                text: qsTr("Play proxies where there are any")
                checked: Media.proxies
                onToggled: Media.proxies = !Media.proxies
            }
            ChoiceField {
                width: parent.width
                label: qsTr("Make them as"); labelWidth: dialog.labelWidth
                choices: ["h264", "prores"]
                choiceLabels: ({"h264": qsTr("H.264 (smallest)"), "prores": qsTr("ProRes 422 Proxy (smoothest to edit)")})
                value: Media.proxyFormat
                onCommitted: value => Media.proxyFormat = value
            }
            ChoiceField {
                width: parent.width
                label: qsTr("Size"); labelWidth: dialog.labelWidth
                choices: ["540", "720", "1080", "0"]
                choiceLabels: ({"540": qsTr("540 lines"), "720": qsTr("720 lines"),
                                "1080": qsTr("1080 lines"), "0": qsTr("Full size")})
                value: String(Media.proxyHeight)
                onCommitted: value => Media.proxyHeight = Number(value)
            }
            Note { text: qsTr("For proxies made from now on. The ones there are stay as they are.") }
            Section { text: qsTr("Reviewing") }
            Check {
                text: qsTr("Go to the next clip after rating one")
                checked: Media.autoAdvance
                onToggled: Media.autoAdvance = !Media.autoAdvance
            }
        }
    }
    Component {
        id: editing
        Column {
            spacing: 8
            Section { text: qsTr("New timelines") }
            Format { about: "timeline" }
            Number { key: "timelineVideoTracks"; label: qsTr("Video tracks"); minimum: 1; maximum: 16 }
            Number { key: "timelineAudioTracks"; label: qsTr("Audio tracks"); minimum: 1; maximum: 16 }
            Section { text: qsTr("Clips") }
            Number { key: "stillSeconds"; label: qsTr("Length of stills and titles"); suffix: qsTr("s"); decimals: 1; minimum: 0.1; maximum: 3600; step: 0.5 }
            Choice {
                id: transitions
                readonly property var kinds: Edit.library().filter(row => row.section === "video-transitions" && row.type)
                key: "transitionKind"
                label: qsTr("Usual transition")
                choices: transitions.kinds.map(row => row.type)
                choiceLabels: dialog.labels(transitions.kinds, row => row.type, row => row.title)
            }
            Number { key: "transitionSeconds"; label: qsTr("Length of transitions"); suffix: qsTr("s"); decimals: 1; minimum: 0.1; maximum: 60; step: 0.1 }
            Section { text: qsTr("Working") }
            Check { key: "snapping"; text: qsTr("Snap clips to edits and the playhead") }
            Check { key: "linkedSelection"; text: qsTr("Select a clip's picture and sound together") }
            Number { key: "jumpSeconds"; label: qsTr("Jump back or ahead by"); suffix: qsTr("s"); decimals: 1; minimum: 0.1; maximum: 60 }
            Number { key: "playAroundSeconds"; label: qsTr("Play Around, each side"); suffix: qsTr("s"); decimals: 1; minimum: 0.1; maximum: 60 }
            Section { text: qsTr("Timeline view") }
            Check {
                text: qsTr("Pictures on clips")
                checked: Preferences.editPage.thumbnails !== false
                onToggled: Preferences.setEditPage("thumbnails", !checked)
            }
            Check {
                text: qsTr("Waveforms on clips")
                checked: Preferences.editPage.waveforms !== false
                onToggled: Preferences.setEditPage("waveforms", !checked)
            }
            Section { text: qsTr("Quick Export") }
            Choice {
                id: exports
                readonly property var formats: Edit.deliveryFormats()
                key: "exportFormat"
                label: qsTr("Format")
                choices: exports.formats.map(row => row.id)
                choiceLabels: dialog.labels(exports.formats, row => row.id, row => row.title)
            }
            Choice {
                readonly property var rows: {
                    Document.encoders;
                    return Document.exportEncoders(dialog.values.exportFormat);
                }
                key: "exportEncoder"
                label: qsTr("Encoder")
                visible: rows.length > 0
                choices: rows.map(row => row.id)
                choiceLabels: dialog.labels(rows, row => row.id, row => row.title)
            }
            Choice {
                key: "exportHeight"
                label: qsTr("Resolution")
                choices: ["0", "2160", "1080", "720"]
                choiceLabels: ({"0": qsTr("Same as the timeline"), "2160": "2160p", "1080": "1080p", "720": "720p"})
            }
        }
    }
    Component {
        id: graphics
        Column {
            spacing: 8
            Section { text: qsTr("New graphics") }
            Format { about: "graphic" }
            Number { key: "graphicSeconds"; label: qsTr("Length"); suffix: qsTr("s"); decimals: 1; minimum: 0.1; maximum: 3600 }
            Section { text: qsTr("Working") }
            Check {
                text: qsTr("Snap layers into line with what is around them")
                checked: Preferences.snapGraphics
                onToggled: Preferences.setSnapGraphics(!checked)
            }
        }
    }
    Component {
        id: output
        Column {
            spacing: 8
            Section { text: qsTr("Recordings") }
            Folder { key: "recordingFolder"; label: qsTr("Folder"); placeholder: qsTr("The collection's own Recordings folder") }
            Note { text: qsTr("Used where a recording has no folder of its own on the Encoder Flow page. Recordings kept outside the project do not appear in its Recordings bin.") }
            TextLine {
                id: naming
                objectName: "preference-recordingName"
                width: parent.width
                label: qsTr("File name"); labelWidth: dialog.labelWidth
                placeholder: qsTr("Automatic")
                commitOnEdit: true
                value: dialog.values.recordingName
                onCommitted: value => dialog.put("recordingName", value)
            }
            Note {
                text: dialog.values.recordingName === ""
                    ? qsTr("Words and any of {output}, {date} and {time}. Leave it empty for a name that is never the same twice.")
                    : qsTr("Example: %1. A number is added when the name is taken.")
                        .arg(Document.recordingName(dialog.values.recordingName, "Main-Output", new Date()))
            }
            Section { text: qsTr("New scene collections and canvases") }
            Format { about: "canvas" }
            Section { text: qsTr("New outputs") }
            ChoiceField {
                objectName: "preference-encoder"
                width: parent.width
                label: qsTr("Video encoder"); labelWidth: dialog.labelWidth
                readonly property var here: Document.encoders
                // The one that needs no hardware, until another is chosen.
                readonly property string kept: dialog.values.encoder
                    || choices.find(id => /x264|mediafoundation/.test(id)) || ""
                choices: here.map(e => e.id)
                choiceLabels: dialog.labels(here, e => e.id, e => e.title)
                value: choices.includes(kept) ? kept : qsTr("%1, not on this computer").arg(kept)
                onCommitted: value => dialog.put("encoder", value)
            }
            Number { key: "videoKbps"; label: qsTr("Video bitrate"); suffix: "kbps"; minimum: 100; maximum: 300000; step: 500 }
            Number { key: "keyframeSeconds"; label: qsTr("Keyframe every"); suffix: qsTr("s"); decimals: 1; minimum: 0.1; maximum: 20 }
            Number { key: "audioKbps"; label: qsTr("Audio bitrate"); suffix: "kbps"; minimum: 32; maximum: 512; step: 32 }
            Section { text: qsTr("New replay buffers") }
            Number { key: "replaySeconds"; label: qsTr("Length"); suffix: qsTr("s"); minimum: 1; maximum: 86400 }
            Number { key: "replayMegabytes"; label: qsTr("Most memory"); suffix: "MB"; minimum: 1; maximum: 1048576; step: 128 }
            Note { text: qsTr("Outputs there already are keep what they have. Change those on the Encoder Flow page.") }
        }
    }
    Component {
        id: audio
        Column {
            id: sound
            spacing: 8
            // Asked once, as the page is turned to: listing the devices takes a moment.
            readonly property var speakers: Edit.speakers()
            property var monitors: Document.monitoringOutputChoices()
            Section { text: qsTr("Edit and Media pages") }
            Choice {
                key: "editSpeaker"
                label: qsTr("Play sound on")
                readonly property string kept: dialog.values.editSpeaker
                choices: [""].concat(sound.speakers.map(s => s.id))
                         .concat(kept === "" || sound.speakers.some(s => s.id === kept) ? [] : [kept])
                choiceLabels: Object.assign({[kept]: qsTr("Not connected")}, {"": qsTr("System default")},
                                            dialog.labels(sound.speakers, s => s.id, s => s.name))
            }
            Section { text: qsTr("Show monitoring") }
            ChoiceField {
                width: parent.width
                label: qsTr("Monitor on"); labelWidth: dialog.labelWidth
                choices: sound.monitors.choices
                choiceLabels: sound.monitors.choiceLabels
                value: Document.monitoringOutput
                onCommitted: value => Document.setMonitoringOutput(value)
            }
            Note { text: qsTr("Kept with this scene collection, and also in the Audio Mixer.") }
        }
    }
    Component {
        id: performance
        Column {
            id: speed
            spacing: 8
            property bool automatic: Preferences.gpuBudgetMib === 0
            property int budgetMib: Preferences.gpuBudgetMib || 2048
            readonly property bool live: Preview.recording || Preview.streaming
            Section { text: qsTr("GPU memory for the show") }
            CheckLabel {
                objectName: "gpuBudgetAutomatic"
                x: dialog.labelWidth + 4
                width: parent.width - x
                text: qsTr("Automatic: half of what is free when the renderer starts")
                checked: speed.automatic
                onToggled: speed.automatic = !speed.automatic
            }
            NumberField {
                objectName: "gpuBudgetMib"
                width: parent.width; label: qsTr("Limit"); labelWidth: dialog.labelWidth
                enabled: !speed.automatic
                opacity: enabled ? 1 : 0.5
                decimals: 0; minimum: 256; maximum: 65536; step: 256; steppers: true; suffix: "MiB"
                value: speed.budgetMib
                onCommitted: value => speed.budgetMib = Math.round(value)
            }
            DialogButton {
                objectName: "applyGpuBudget"
                x: dialog.labelWidth + 4
                enabled: !speed.live && (speed.automatic ? 0 : speed.budgetMib) !== Preferences.gpuBudgetMib
                text: qsTr("Apply and Restart the Renderer")
                onClicked: dialog.problem = Preferences.setGpuBudgetMib(speed.automatic ? 0 : speed.budgetMib)
                    ? "" : qsTr("Could not save: enter 256 to 65536 MiB.")
            }
            Note {
                text: speed.live ? qsTr("Not while you are recording or streaming: it blanks the program.")
                    : qsTr("Images, effects and decoded frames held on the GPU. A show that needs more stops compositing on the GPU. Applying blanks the preview and program for a moment.")
            }
        }
    }
    Component {
        id: connections
        Column {
            spacing: 8
            Section { text: qsTr("WebSocket server") }
            WebsocketSettings { width: parent.width; labelWidth: dialog.labelWidth }
            Section { text: qsTr("MCP server") }
            McpSettings { width: parent.width; labelWidth: dialog.labelWidth }
        }
    }
    Component {
        id: shortcuts
        ShortcutsPanel {}
    }

    // ---- the window -------------------------------------------------------------------------

    DialogGeometry { target: dialog; title: dialog.title; minimumWidth: dialog.minimumWidth; minimumHeight: dialog.minimumHeight }

    Rectangle {
        id: side
        anchors { left: parent.left; top: parent.top; bottom: parent.bottom; topMargin: 32 }
        width: 190
        color: Theme.c.window

        Column {
            anchors { fill: parent; topMargin: 8 }
            Repeater {
                model: dialog.categories
                delegate: Rectangle {
                    id: row
                    required property var modelData
                    readonly property bool current: dialog.category === row.modelData.id
                    objectName: "preferencesCategory-" + row.modelData.id
                    width: side.width
                    height: 28
                    color: row.current ? Theme.c.panelHeaderActive
                         : pointer.containsMouse ? Qt.alpha(Theme.c.text, 0.08) : "transparent"
                    activeFocusOnTab: true
                    border { width: row.activeFocus ? 1 : 0; color: Theme.c.accent }
                    Accessible.role: Accessible.PageTab
                    Accessible.name: row.modelData.name
                    Accessible.onPressAction: dialog.turnTo(row.modelData.id)
                    Keys.onReturnPressed: dialog.turnTo(row.modelData.id)
                    Keys.onSpacePressed: dialog.turnTo(row.modelData.id)
                    Rectangle {
                        width: 2; height: parent.height
                        visible: row.current
                        color: Theme.c.accent
                    }
                    Text {
                        anchors { left: parent.left; leftMargin: 14; right: parent.right; rightMargin: 6
                                  verticalCenter: parent.verticalCenter }
                        text: row.modelData.name
                        elide: Text.ElideRight
                        font.pixelSize: 12
                        color: row.current ? Theme.c.text : Theme.c.textMuted
                    }
                    MouseArea {
                        id: pointer
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: dialog.turnTo(row.modelData.id)
                    }
                }
            }
        }
    }

    Flickable {
        id: view
        readonly property bool whole: dialog.category === "shortcuts" // it scrolls by itself
        anchors { left: side.right; right: parent.right; top: parent.top; bottom: foot.top
                  leftMargin: view.whole ? 0 : 16; topMargin: view.whole ? 32 : 40; bottomMargin: 10 }
        clip: true
        interactive: false
        boundsBehavior: Flickable.StopAtBounds
        contentWidth: view.width
        contentHeight: view.whole ? view.height : page.height + 12
        Controls.ScrollBar.vertical: Controls.ScrollBar {
            // Always there when there is more, or nothing says that there is.
            policy: view.contentHeight > view.height ? Controls.ScrollBar.AlwaysOn : Controls.ScrollBar.AlwaysOff
        }
        NoDragScroll { enabled: !view.whole }

        Loader {
            id: page
            objectName: "preferencesPage"
            active: dialog.visible
            width: view.width - (view.whole ? 0 : 20)
            Binding on height { when: view.whole; value: view.height }
            sourceComponent: dialog.categories.find(c => c.id === dialog.category).page
            onLoaded: view.contentY = 0
        }
    }

    Item {
        id: foot
        anchors { left: side.right; right: parent.right; bottom: parent.bottom; margins: 12 }
        height: 26
        Text {
            anchors { left: parent.left; right: closeButton.left; rightMargin: 8; verticalCenter: parent.verticalCenter }
            text: dialog.problem
            elide: Text.ElideRight
            color: Theme.c.error
            font.pixelSize: 11
        }
        DialogButton {
            id: closeButton
            objectName: "closePreferences"
            anchors.right: parent.right
            text: qsTr("Close"); primary: true
            onClicked: dialog.close()
        }
    }

    // Both destructive, both confirmed. Hosted here rather than in MainMenu so the dialog is
    // self-contained: Preferences is its own Window and an overlay parented to the workspace
    // would appear behind it.
    CacheConfirm {
        id: cacheConfirm
        anchors.fill: parent
        z: 2000
    }
}
