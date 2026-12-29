// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The timeline: its toolbar, its tabs, the track headers, and the lanes.
///
/// The lanes are `TimelineView`, which paints them and knows what the pointer means over them.
/// The headers are items, because they are buttons -- each wants a hover, a tip and somewhere
/// to be clicked -- and there are never many of them. They ask the view where its lanes are.
FocusScope {
    id: panel

    readonly property var doc: Edit.timelineSummary
    readonly property bool hasDocument: Edit.hasTimeline
    // `|| []`: a timeline just made is announced before its tracks are filled in.
    readonly property var tracks: panel.hasDocument ? (panel.doc.tracks || []) : []
    readonly property var options: Preferences.editPage
    readonly property int headerWidth: 172
    property bool optionsOpen: false

    function track(id) {
        for (const t of panel.tracks)
            if (t.id === id)
                return t;
        return {};
    }

    /// The zoom slider is even in what it does to the eye, which is to multiply.
    function zoomShare() { return Math.log(lanes.scale / 0.01) / Math.log(60 / 0.01); }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.panelBackground
    }

    MouseArea {
        anchors.fill: parent
        onPressed: event => { Workspace.focusPanel("edit-timeline"); event.accepted = false; }
    }

    EditMenus {
        id: menus
        home: panel
    }

    Text {
        anchors.centerIn: parent
        visible: !panel.hasDocument
        text: qsTr("No timeline open. Make one with + in the Media Pool, or drop a clip on one "
                   + "that is there.")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    // ---- the toolbar ---------------------------------------------------------------------
    Rectangle {
        id: toolbar

        anchors { left: parent.left; right: parent.right; top: parent.top }
        height: 32
        color: Theme.c.panelHeader

        component Rule: Rectangle {
            anchors.verticalCenter: parent ? parent.verticalCenter : undefined
            width: 1
            height: 14
            color: Theme.c.border
        }

        EditButton {
            id: viewButton
            objectName: "timelineViewOptions"
            anchors { left: parent.left; leftMargin: 8; verticalCenter: parent.verticalCenter }
            icon: "view"
            tip: qsTr("Timeline view options")
            active: panel.optionsOpen
            onClicked: panel.optionsOpen = !panel.optionsOpen
        }

        Row {
            id: tools

            readonly property bool tight: toolbar.width < 860
            x: Math.max(viewButton.x + viewButton.width + 8,
                        (toolbar.width - width - zoomRow.width) / 2)
            anchors.verticalCenter: parent.verticalCenter
            spacing: tools.tight ? 1 : 5
            enabled: panel.hasDocument

            EditButton {
                objectName: "toolSelect"
                icon: "pointer"; tip: qsTr("Selection mode"); action: "select-mode"
                active: Edit.tool === "select" && !Edit.dynamicTrim; activeColor: Theme.c.accent
                onClicked: Edit.perform("select-mode")
            }
            EditButton {
                objectName: "toolTrim"
                icon: "trim"; tip: qsTr("Trim edit mode"); action: "trim-mode"
                active: Edit.tool === "trim"; activeColor: Theme.c.accent
                onClicked: Edit.perform("trim-mode")
            }
            EditButton {
                objectName: "toolDynamicTrim"
                icon: "dynamic-trim"
                tip: Edit.slideMode ? qsTr("Dynamic trim mode, sliding clips")
                                    : qsTr("Dynamic trim mode, slipping clips")
                action: "dynamic-trim"
                active: Edit.dynamicTrim; activeColor: Theme.c.accent
                onClicked: Edit.perform("dynamic-trim")
                onMenu: menus.show(this, 0, height, [
                    {text: qsTr("Slip"), checked: !Edit.slideMode,
                     action: () => Edit.slideMode = false},
                    {text: qsTr("Slide"), checked: Edit.slideMode,
                     action: () => Edit.slideMode = true}])
            }
            EditButton {
                objectName: "toolBlade"
                icon: "blade"; tip: qsTr("Blade edit mode"); action: "blade-mode"
                active: Edit.tool === "blade"; activeColor: Theme.c.accent
                onClicked: Edit.perform("blade-mode")
            }
            EditButton {
                objectName: "toolRange"
                icon: "range"; tip: qsTr("Range selection mode"); action: "range-mode"
                active: Edit.tool === "range"; activeColor: Theme.c.accent
                onClicked: Edit.perform("range-mode")
            }
            Rule {}
            EditButton {
                objectName: "editInsert"
                icon: "insert"; tip: qsTr("Insert clip"); action: "insert"
                onClicked: Edit.perform("insert")
            }
            EditButton {
                objectName: "editOverwrite"
                icon: "overwrite"; tip: qsTr("Overwrite clip"); action: "overwrite"
                onClicked: Edit.perform("overwrite")
            }
            EditButton {
                objectName: "editReplace"
                icon: "replace"; tip: qsTr("Replace clip"); action: "replace"; drop: true
                onClicked: menus.show(this, 0, height, [
                    menus.act(qsTr("Replace"), "replace"),
                    menus.act(qsTr("Fit to Fill"), "fit-to-fill"),
                    menus.act(qsTr("Place on Top"), "place-on-top"),
                    menus.act(qsTr("Append at End"), "append"),
                    menus.act(qsTr("Ripple Overwrite"), "ripple-overwrite")])
            }
            Rule {}
            EditButton {
                objectName: "toggleSnapping"
                icon: "magnet"; tip: qsTr("Snapping"); action: "snapping"
                active: Edit.snapping
                onClicked: Edit.perform("snapping")
            }
            EditButton {
                objectName: "toggleLinked"
                icon: "link"; tip: qsTr("Linked selection"); action: "linked-selection"
                active: Edit.linkedSelection
                onClicked: Edit.perform("linked-selection")
            }
            Rule {}
            EditButton {
                objectName: "addFlag"
                icon: "flag"; tip: qsTr("Flag the selected clips"); action: "flag"; drop: true
                color: menus.css(Edit.flagColor)
                onClicked: Edit.perform("flag")
                onMenu: menus.show(this, 0, height,
                    [menus.act(qsTr("Clear Flags"), "clear-flags"), menus.line()].concat(
                        menus.palette(menus.markColors, 0,
                                      c => { Edit.flagColor = c; Edit.addFlag(c); })))
            }
            EditButton {
                objectName: "addMarker"
                icon: "marker"; tip: qsTr("Add a marker"); action: "marker"; drop: true
                color: menus.css(Edit.markerColor)
                onClicked: Edit.perform("marker")
                onMenu: menus.show(this, 0, height,
                    menus.palette(menus.markColors, 0, c => {
                        Edit.markerColor = c;
                        Edit.perform("marker");
                    }))
            }
        }

        Row {
            id: zoomRow

            anchors { right: parent.right; rightMargin: 8; verticalCenter: parent.verticalCenter }
            spacing: 2
            enabled: panel.hasDocument

            EditButton {
                objectName: "zoomFit"
                icon: "zoom-fit"; tip: qsTr("Zoom to fit"); action: "zoom-fit"
                onClicked: Edit.perform("zoom-fit")
            }
            EditButton {
                icon: "zoom-detail"; tip: qsTr("Zoom in on the playhead")
                onClicked: { lanes.scale = 12; lanes.reveal(); }
            }
            EditButton {
                icon: "minus"; tip: qsTr("Zoom out"); action: "zoom-out"
                onClicked: Edit.perform("zoom-out")
            }
            EditSlider {
                objectName: "zoomSlider"
                anchors.verticalCenter: parent.verticalCenter
                width: tools.tight ? 60 : 96
                value: { lanes.scale; return panel.zoomShare(); }
                onMoved: v => lanes.zoomAbout(0.01 * Math.pow(60 / 0.01, v) / lanes.scale,
                                              Math.max(0, Math.min(lanes.width, lanes.playheadX)))
            }
            EditButton {
                icon: "plus"; tip: qsTr("Zoom in"); action: "zoom-in"
                onClicked: Edit.perform("zoom-in")
            }
            Rule {}
            EditButton {
                objectName: "monitorMute"
                icon: Edit.monitorMuted ? "speaker-off" : "speaker"
                tip: qsTr("Listen, or do not. What is exported is not changed")
                active: Edit.monitorMuted; activeColor: Theme.c.accent
                onClicked: Edit.monitorMuted = !Edit.monitorMuted
            }
            EditSlider {
                anchors.verticalCenter: parent.verticalCenter
                width: tools.tight ? 44 : 70
                value: Edit.monitorVolume
                home: 1
                onMoved: v => Edit.monitorVolume = v
            }
        }
    }

    // ---- the open timelines --------------------------------------------------------------
    Rectangle {
        id: tabRow

        anchors { left: parent.left; right: parent.right; top: toolbar.bottom }
        height: panel.hasDocument ? 22 : 0
        visible: panel.hasDocument
        color: Theme.c.window

        Row {
            height: parent.height

            Repeater {
                model: Edit.tabs

                delegate: Rectangle {
                    id: tab

                    required property var modelData
                    required property int index

                    objectName: "timelineTab"
                    width: Math.min(240, tabName.implicitWidth + 40)
                    height: tabRow.height
                    color: tab.modelData.current ? Theme.c.panelBackground
                         : tabMouse.containsMouse ? Theme.c.panelHeader : "transparent"

                    Rectangle {
                        objectName: "tabDivider"
                        anchors { right: parent.right; top: parent.top; bottom: parent.bottom; topMargin: 4; bottomMargin: 4 }
                        width: 1
                        visible: !tab.modelData.current && !Edit.tabs[tab.index + 1]?.current
                        color: Theme.c.border
                    }
                    EditIcon {
                        anchors { left: parent.left; leftMargin: 6; verticalCenter: parent.verticalCenter }
                        name: "close"
                        size: 9
                        color: Theme.c.textMuted
                    }
                    Text {
                        id: tabName
                        anchors { left: parent.left; leftMargin: 20; right: parent.right
                                  rightMargin: 8; verticalCenter: parent.verticalCenter }
                        text: tab.modelData.name
                        font.pixelSize: 11
                        color: tab.modelData.current ? Theme.c.accent : Theme.c.textMuted
                        elide: Text.ElideRight
                    }
                    MouseArea {
                        id: tabMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        acceptedButtons: Qt.LeftButton | Qt.RightButton | Qt.MiddleButton
                        onClicked: event => {
                            if (event.button === Qt.RightButton)
                                menus.show(tab, event.x, tab.height, [
                                    {text: qsTr("Rename…"), action: () => {
                                        Edit.openTimeline(tab.modelData.path);
                                        dialogs.open("rename-timeline", "");
                                    }},
                                    {text: qsTr("Duplicate Timeline"),
                                     action: () => Edit.duplicateTimeline(tab.modelData.path)},
                                    {separator: true},
                                    {text: qsTr("Close"),
                                     action: () => Edit.closeTab(tab.modelData.path)},
                                    {text: qsTr("Delete Timeline…"), action: () =>
                                        Edit.dialogRequested("delete-timeline", tab.modelData.path)}]);
                            else if (event.button === Qt.MiddleButton || event.x < 18)
                                Edit.closeTab(tab.modelData.path);
                            else if (!tab.modelData.current)
                                Edit.openTimeline(tab.modelData.path);
                        }
                    }
                }
            }

            EditButton {
                height: tabRow.height
                icon: "plus"
                iconSize: 12
                tip: qsTr("Open another timeline")
                onClicked: menus.show(this, 0, height, Edit.timelines.map(
                    t => ({text: t.name, checked: t.open, action: () => Edit.openTimeline(t.id)})))
            }
        }
    }

    // ---- the headers ---------------------------------------------------------------------
    Item {
        id: gutter

        anchors { left: parent.left; top: tabRow.bottom; bottom: parent.bottom }
        width: panel.headerWidth
        visible: panel.hasDocument
        clip: true

        Rectangle { anchors.fill: parent; color: Theme.c.panelBackground }

        Item {
            id: clock
            width: parent.width
            height: lanes.rulerHeight
            z: 2

            Rectangle { anchors.fill: parent; color: Theme.c.panelBackground }

            Text {
                objectName: "timelineTimecode"
                anchors.centerIn: parent
                visible: !entry.visible
                text: Edit.position
                font.pixelSize: 19
                font.features: { "tnum": 1 }
                color: Theme.c.text
            }
            MouseArea {
                anchors.fill: parent
                cursorShape: Qt.IBeamCursor
                onDoubleClicked: { entry.text = ""; entry.visible = true; entry.forceActiveFocus(); }
            }
            Rectangle {
                anchors.fill: entry
                visible: entry.visible
                color: Theme.c.window
                border.color: Theme.c.accent
            }
            TextInput {
                id: entry
                objectName: "timelineTimecodeEntry"
                anchors { fill: parent; margins: 6 }
                visible: false
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                font.pixelSize: 16
                color: Theme.c.text
                onAccepted: { Edit.goToTimecode(entry.text); entry.visible = false; panel.forceActiveFocus(); }
                onActiveFocusChanged: if (!entry.activeFocus) entry.visible = false
                Keys.onEscapePressed: { entry.visible = false; panel.forceActiveFocus(); }
            }
            Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Theme.c.divider }
        }

        component Headers: Item {
            id: half

            required property bool audio
            required property real upper
            required property real lower

            y: half.upper
            width: panel.headerWidth
            height: Math.max(0, half.lower - half.upper)
            clip: true

            Repeater {
                model: lanes.lanes.length

                delegate: Item {
                    id: header

                    required property int index
                    readonly property var lane: lanes.lanes[header.index] || ({})
                    readonly property var track: panel.track(header.lane.id)
                    readonly property bool tall: header.height >= 46
                    readonly property color ink: header.track.enabled === false ? Theme.c.textMuted
                                                                                : Theme.c.text

                    objectName: "trackHeader"
                    visible: header.lane.audio === half.audio
                    y: (header.lane.y || 0) - half.upper
                    width: half.width
                    height: header.lane.height || 0

                    Rectangle {
                        anchors.fill: parent
                        color: Theme.c.panelBackground
                    }
                    Rectangle {
                        width: 3
                        height: parent.height - 1
                        visible: !!header.track.color
                        color: header.track.color ? menus.css(header.track.color) : "transparent"
                    }
                    Rectangle {
                        anchors.bottom: parent.bottom
                        width: parent.width
                        height: 1
                        color: Theme.c.divider
                    }

                    MouseArea {
                        anchors.fill: parent
                        acceptedButtons: Qt.RightButton
                        onClicked: event => menus.show(header, event.x, event.y,
                                                       menus.trackRows(header.track))
                    }

                    // Where source edits land: ringed in red when it is this one.
                    Rectangle {
                        id: badge
                        objectName: "trackBadge"
                        x: 14
                        y: header.tall ? 6 : (header.height - height) / 2
                        width: 28
                        height: 17
                        radius: 2
                        color: "transparent"
                        border.width: header.track.patched ? 1 : 0
                        border.color: Theme.c.accent

                        Text {
                            anchors.centerIn: parent
                            text: (header.lane.audio ? "A" : "V") + (header.lane.number || "")
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                            color: header.track.patched ? Theme.c.accent : Theme.c.text
                        }
                        MouseArea {
                            id: badgeMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            onClicked: Edit.setDestination(header.track.id)
                        }
                        ToolTipText {
                            text: qsTr("Source edits land on this track")
                            visible: badgeMouse.containsMouse
                            hoverArea: badgeMouse
                        }
                    }

                    Text {
                        id: name
                        anchors { left: badge.right; leftMargin: 8; verticalCenter: badge.verticalCenter
                                  right: parent.right; rightMargin: 6 }
                        visible: header.tall && !nameEntry.visible
                        text: header.track.name || ""
                        font.pixelSize: 11
                        color: header.ink
                        elide: Text.ElideRight
                    }
                    MouseArea {
                        anchors.fill: name
                        enabled: header.tall
                        onDoubleClicked: {
                            nameEntry.text = header.track.name || "";
                            nameEntry.visible = true;
                            nameEntry.forceActiveFocus();
                            nameEntry.selectAll();
                        }
                    }
                    TextInput {
                        id: nameEntry
                        anchors.fill: name
                        visible: false
                        font.pixelSize: 11
                        color: Theme.c.text
                        selectionColor: Theme.c.accent
                        verticalAlignment: Text.AlignVCenter
                        onAccepted: {
                            if (nameEntry.text !== "")
                                Edit.renameTrack(header.track.id, nameEntry.text);
                            nameEntry.visible = false;
                            panel.forceActiveFocus();
                        }
                        onActiveFocusChanged: if (!nameEntry.activeFocus) nameEntry.visible = false
                        Keys.onEscapePressed: { nameEntry.visible = false; panel.forceActiveFocus(); }
                    }

                    Row {
                        id: flags

                        x: header.tall ? badge.x + 4 : badge.x + badge.width + 4
                        y: header.tall ? badge.y + badge.height + 5
                                       : (header.height - height) / 2
                        spacing: 3

                        EditTrackFlag {
                            icon: header.track.locked ? "lock" : "unlock"
                            tip: qsTr("Lock the track")
                            on: !!header.track.locked
                            onClicked: Edit.toggleTrack(header.track.id, "locked")
                        }
                        EditTrackFlag {
                            icon: "auto-select"
                            tip: qsTr("Auto select: whether pasting, rippling and marking a clip "
                                      + "include this track")
                            on: !!header.track.autoSelect
                            onClicked: Edit.toggleTrack(header.track.id, "autoSelect")
                        }
                        EditTrackFlag {
                            visible: !header.lane.audio
                            icon: header.track.enabled === false ? "picture-off" : "picture"
                            tip: qsTr("Show the track, or do not")
                            on: header.track.enabled !== false
                            onClicked: Edit.toggleTrack(header.track.id, "enabled")
                        }
                        EditTrackFlag {
                            visible: !!header.lane.audio
                            icon: ""
                            letter: "S"
                            lit: Theme.c.warning
                            tip: qsTr("Solo")
                            on: !!header.track.solo
                            onClicked: Edit.toggleTrack(header.track.id, "solo")
                        }
                        EditTrackFlag {
                            visible: !!header.lane.audio
                            icon: ""
                            letter: "M"
                            lit: Theme.c.accent
                            tip: qsTr("Mute")
                            on: !!header.track.muted
                            onClicked: Edit.toggleTrack(header.track.id, "muted")
                        }
                    }

                    Text {
                        anchors { left: flags.left; top: flags.bottom; topMargin: 3 }
                        visible: !header.lane.audio && header.height >= 62
                        objectName: "trackCount"
                        readonly property int count: header.track.clipCount || 0
                        text: count === 1 ? qsTr("1 Clip") : qsTr("%1 Clips").arg(count)
                        font.pixelSize: 10
                        color: Theme.c.textMuted
                        opacity: 0.7
                    }
                    Text {
                        anchors { right: parent.right; rightMargin: 8; verticalCenter: flags.verticalCenter }
                        visible: !!header.lane.audio
                        text: "2.0"
                        font.pixelSize: 10
                        color: Theme.c.textMuted
                    }

                    // The edge away from the middle is the one that is pulled.
                    MouseArea {
                        width: parent.width
                        height: 5
                        y: header.lane.audio ? parent.height - 5 : 0
                        cursorShape: Qt.SizeVerCursor
                        preventStealing: true

                        property real from: 0
                        property real was: 0

                        onPressed: event => {
                            from = mapToItem(gutter, 0, event.y).y;
                            was = header.height;
                        }
                        onPositionChanged: event => {
                            const by = mapToItem(gutter, 0, event.y).y - from;
                            Edit.setTrackHeight(header.track.id,
                                                Math.round(was + (header.lane.audio ? by : -by)));
                        }
                        onReleased: Edit.endGesture()
                    }
                }
            }
        }

        Headers { audio: false; upper: lanes.rulerHeight; lower: lanes.divider }
        Headers { audio: true; upper: lanes.divider + 5; lower: gutter.height - 10 }
        Rectangle {
            y: lanes.divider
            width: parent.width
            height: 5
            color: Theme.c.divider
        }
    }

    // ---- the lanes -----------------------------------------------------------------------
    TimelineView {
        id: lanes

        objectName: "timelineLanes"
        anchors { left: gutter.right; leftMargin: 1; right: parent.right; top: tabRow.bottom
                  bottom: scrollBar.top }
        visible: panel.hasDocument
        showThumbnails: panel.options.thumbnails !== false
        showWaveforms: panel.options.waveforms !== false

        onMenuRequested: (what, id, x, y) => {
            let rows = menus.rulerRows();
            if (what === "clip" || what === "transition") {
                const c = Edit.clipDetails(id);
                if (c && c.id)
                    rows = what === "clip" ? menus.clipRows(c) : menus.cutRows(c);
            }
            if (what === "gap")
                rows = menus.gapRows();
            if (what === "track")
                rows = menus.trackRows(panel.track(id));
            menus.show(lanes, x, y, rows);
        }
        onClipDoubleClicked: Edit.inspectorRequested()

        // The first look at a timeline is all of it.
        readonly property string opened: {
            for (const tab of Edit.tabs)
                if (tab.current)
                    return tab.path;
            return "";
        }
        onOpenedChanged: fit.restart()
        Timer {
            id: fit
            interval: 0
            onTriggered: if (lanes.contentFrames > 0) lanes.zoomToFit()
        }

        Item {
            id: playhead

            objectName: "timelinePlayhead"
            x: Math.round(lanes.playheadX)
            height: parent.height
            visible: x >= -8 && x <= parent.width + 8

            Rectangle { width: 1; y: 14; height: parent.height - 14; color: Theme.c.accent }
            EditIcon { x: -7.5; y: 8; name: "marker"; color: Theme.c.accent }
        }

        Rectangle {
            visible: lanes.status !== ""
            x: Math.min(parent.width - width - 4, lanes.pointer.x + 14)
            y: Math.min(parent.height - height - 4, lanes.pointer.y + 18)
            width: said.implicitWidth + 12
            height: 20
            radius: 3
            color: Qt.alpha(Theme.c.window, 0.92)
            border.color: Theme.c.border

            Text {
                id: said
                objectName: "timelineStatus"
                anchors.centerIn: parent
                text: lanes.status
                font.pixelSize: 11
                color: Theme.c.text
            }
        }
    }

    // How much there is and how much of it this is.
    Rectangle {
        id: scrollBar

        readonly property real span: Math.max(lanes.contentFrames * 1.1,
                                              lanes.offset + lanes.width / lanes.scale, 1)

        anchors { left: gutter.right; right: parent.right; bottom: parent.bottom }
        height: 10
        visible: panel.hasDocument
        color: Theme.c.panelHeader

        Rectangle {
            objectName: "timelineScrollHandle"
            x: Math.max(0, lanes.offset / scrollBar.span * scrollBar.width)
            width: Math.max(24, lanes.width / lanes.scale / scrollBar.span * scrollBar.width)
            y: 3
            height: 4
            radius: 2
            color: scrollMouse.containsMouse || scrollMouse.pressed ? Theme.c.textMuted
                                                                    : Theme.c.border
        }
        MouseArea {
            id: scrollMouse
            anchors.fill: parent
            hoverEnabled: true
            property real from: 0
            property real was: 0
            onPressed: event => { from = event.x; was = lanes.offset; }
            onPositionChanged: event => {
                if (scrollMouse.pressed)
                    lanes.offset = was + (event.x - from) / scrollBar.width * scrollBar.span;
            }
        }
    }

    // ---- things carried in ---------------------------------------------------------------
    //
    // A range out of the Source viewer, a file straight from the pool, or a row of the effects
    // library. What it would do is drawn as it is carried; Ctrl and Shift push along what is
    // there instead of recording over it.
    DropArea {
        id: timelineDrop

        objectName: "timelineDrop"
        anchors.fill: lanes
        keys: ["application/x-munkicast-source", "text/uri-list", "application/x-munkicast-effect"]

        /// The drag over this came from the pool, and its payload was made on the way in.
        property bool fromPool: false

        function payload(drag) {
            return drag.source && drag.source.effect ? drag.source.effect : ({});
        }

        onEntered: drag => {
            timelineDrop.fromPool = !!drag.source && drag.source.objectName === "poolDragGhost"
                                    && drag.source.path !== "";
            if (timelineDrop.fromPool)
                Edit.beginFileDrag(drag.source.path, drag.source.keys);
            lanes.hoverDrop(drag.x, drag.y, timelineDrop.payload(drag), Edit.insertHeld());
        }
        onPositionChanged: drag => lanes.hoverDrop(drag.x, drag.y, timelineDrop.payload(drag),
                                                   Edit.insertHeld())
        onExited: {
            lanes.leaveDrop();
            // Carried on past, to the Source viewer say: nothing is on its way here.
            if (timelineDrop.fromPool)
                Edit.cancelSourceDrag();
            timelineDrop.fromPool = false;
        }
        onDropped: drop => {
            if (lanes.drop(drop.x, drop.y, timelineDrop.payload(drop), Edit.insertHeld()))
                drop.accept();
            timelineDrop.fromPool = false;
            Workspace.focusPanel("edit-timeline");
        }
    }

    // ---- how it is drawn -----------------------------------------------------------------
    MouseArea {
        anchors.fill: parent
        visible: panel.optionsOpen
        onPressed: panel.optionsOpen = false
    }
    Rectangle {
        objectName: "timelineOptions"
        visible: panel.optionsOpen
        x: 8
        y: toolbar.height + 2
        width: 250
        height: optionRows.implicitHeight + 20
        radius: 4
        color: Theme.c.panelBackground
        border.color: Theme.c.border

        MouseArea { anchors.fill: parent }

        Column {
            id: optionRows
            anchors { left: parent.left; right: parent.right; top: parent.top; margins: 10 }
            spacing: 9

            CheckLabel {
                text: qsTr("Pictures on video clips")
                checked: lanes.showThumbnails
                onToggled: Preferences.setEditPage("thumbnails", !lanes.showThumbnails)
            }
            CheckLabel {
                text: qsTr("Waveforms on audio clips")
                checked: lanes.showWaveforms
                onToggled: Preferences.setEditPage("waveforms", !lanes.showWaveforms)
            }
            Repeater {
                model: [{kind: "video", text: qsTr("Video track height"), normal: 76},
                        {kind: "audio", text: qsTr("Audio track height"), normal: 54}]
                delegate: Item {
                    id: tallness
                    required property var modelData
                    width: optionRows.width
                    height: 18
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: tallness.modelData.text
                        font.pixelSize: 11
                        color: Theme.c.textMuted
                    }
                    EditSlider {
                        anchors { right: parent.right; verticalCenter: parent.verticalCenter }
                        from: 24
                        to: 200
                        home: tallness.modelData.normal
                        value: {
                            for (const t of panel.tracks)
                                if ((t.kind === "audio") === (tallness.modelData.kind === "audio"))
                                    return t.height || tallness.modelData.normal;
                            return tallness.modelData.normal;
                        }
                        onMoved: v => Edit.setTrackHeights(tallness.modelData.kind, Math.round(v))
                        onReleased: Edit.endGesture()
                    }
                }
            }
            CheckLabel {
                text: qsTr("Tabs on the viewers and timeline")
                checked: panel.options.tabs === true
                onToggled: Preferences.setEditPage("tabs", panel.options.tabs !== true)
            }
        }
    }

    EditDialogs {
        id: dialogs
        home: panel
        menus: menus
    }
}
