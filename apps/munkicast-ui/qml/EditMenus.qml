// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The Edit page's menus.
///
/// Over the whole window rather than inside the panel that asked: a clip's menu is taller than
/// a timeline is. Every row is an action by name, so what it says is on the key is what is on
/// the key, and what it does is what the key does.
Item {
    id: menus

    objectName: "editMenus"
    parent: menus.home ? menus.home.Window.contentItem : null
    anchors.fill: parent
    z: 9000

    /// The panel these belong to.
    property Item home

    readonly property var clipColors: [
        [qsTr("Orange"), 0xEB6E01], [qsTr("Apricot"), 0xFFA833], [qsTr("Yellow"), 0xD4AD1F],
        [qsTr("Lime"), 0x9FC615], [qsTr("Olive"), 0x5E9921], [qsTr("Green"), 0x448F65],
        [qsTr("Teal"), 0x009899], [qsTr("Navy"), 0x005278], [qsTr("Blue"), 0x4376A1],
        [qsTr("Purple"), 0x9972A0], [qsTr("Violet"), 0xD0568D], [qsTr("Pink"), 0xE98CB5],
        [qsTr("Tan"), 0xB9AF97], [qsTr("Beige"), 0xC4A07C], [qsTr("Brown"), 0x996601],
        [qsTr("Chocolate"), 0x8C5A3F]
    ]
    readonly property var markColors: [
        [qsTr("Blue"), 0x2A7FDB], [qsTr("Cyan"), 0x00CED0], [qsTr("Green"), 0x00AD00],
        [qsTr("Yellow"), 0xF09D00], [qsTr("Red"), 0xE12401], [qsTr("Pink"), 0xFF44C8],
        [qsTr("Purple"), 0x9013FE], [qsTr("Fuchsia"), 0xC02E6F], [qsTr("Rose"), 0xFFA1B9],
        [qsTr("Lavender"), 0xA193C8], [qsTr("Sky"), 0x92E2FD], [qsTr("Mint"), 0x72DB00],
        [qsTr("Lemon"), 0xDCE95A], [qsTr("Sand"), 0xC4915E], [qsTr("Cocoa"), 0x6E5143],
        [qsTr("Cream"), 0xF5EBE1]
    ]

    function css(packed) { return "#" + ("000000" + packed.toString(16)).slice(-6); }

    function show(item, x, y, rows) {
        const p = item.mapToItem(menus, x, y);
        menu.popup(p.x, p.y, rows);
    }
    function hide() { menu.close(); }

    /// A row that does one of the page's actions.
    function act(text, verb, checked) {
        return {
            text: text, checked: !!checked, shortcut: Shortcuts.keyFor("timeline." + verb),
            enabled: Edit.canPerform(verb), action: () => Edit.perform(verb)
        };
    }
    function line() { return {separator: true}; }

    function palette(list, current, then) {
        return list.map(c => ({text: c[0], swatch: menus.css(c[1]), checked: false,
                               action: () => then(c[1])}));
    }

    function clipRows(open) {
        return [
            menus.act(qsTr("Cut"), "cut"), menus.act(qsTr("Copy"), "copy"),
            menus.act(qsTr("Paste"), "paste"),
            menus.act(qsTr("Paste Attributes…"), "paste-attributes"),
            menus.act(qsTr("Duplicate"), "duplicate"),
            menus.line(),
            menus.act(qsTr("Delete Selected"), "lift"),
            menus.act(qsTr("Ripple Delete"), "ripple-delete"),
            menus.line(),
            menus.act(qsTr("Split at Playhead"), "split"),
            menus.act(qsTr("Freeze Frame"), "freeze"),
            menus.act(qsTr("Change Clip Speed…"), "change-speed"),
            menus.act(qsTr("Add Speed Point"), "speed-point"),
            menus.act(qsTr("Reset Speed"), "clear-speed-points"),
            menus.line(),
            menus.act(qsTr("Enable Clip"), "enable", open.enabled !== false),
            menus.act(qsTr("Link Clips"), "link", !!open.linked),
            menus.line(),
            {text: qsTr("Clip Colour"), children:
                [{text: qsTr("Clear Colour"), action: () => Edit.setClipColor(0)}, menus.line()]
                .concat(menus.palette(menus.clipColors, 0, c => Edit.setClipColor(c)))},
            {text: qsTr("Flags"), children:
                [menus.act(qsTr("Clear Flags"), "clear-flags"), menus.line()]
                .concat(menus.palette(menus.markColors, 0, c => Edit.addFlag(c)))},
            menus.act(qsTr("Rename…"), "rename"),
            menus.line(),
            menus.act(qsTr("New Compound Clip…"), "compound"),
            menus.act(qsTr("Decompose in Place"), "decompose"),
            menus.act(qsTr("Open in Timeline"), "open-in-timeline"),
            menus.line(),
            menus.act(qsTr("Match Frame"), "match-frame"),
            {text: qsTr("Relink Media…"), enabled: !!open.source && !open.generator, action: () => {
                const path = FileDialog.pick(qsTr("Choose the file to use"), open.source, false);
                if (path)
                    Edit.relink(path);
            }},
            {text: qsTr("Add Transition"), children: menus.transitionRows()}
        ];
    }

    function transitionRows() {
        const rows = [];
        for (const row of Edit.library())
            if (row.section === "video-transitions" && row.type)
                rows.push({text: row.title, action: () => Edit.addTransition(row.type)});
        return rows;
    }

    function cutRows(clip) {
        return [
            {text: qsTr("Start at Cut"), checked: clip.transitionAlign === "start",
             action: () => Edit.setTransitionAlign("start")},
            {text: qsTr("Centre on Cut"), checked: clip.transitionAlign === "centre",
             action: () => Edit.setTransitionAlign("centre")},
            {text: qsTr("End at Cut"), checked: clip.transitionAlign === "end",
             action: () => Edit.setTransitionAlign("end")},
            menus.line()
        ].concat([1, 2, 4, 6].map(n => ({
            text: n === 2 ? qsTr("Half a Second") : n === 1 ? qsTr("One Second")
                : n === 4 ? qsTr("A Quarter of a Second") : qsTr("A Few Frames"),
            action: () => Edit.setTransitionLength(Math.max(1, Math.round(Edit.fps / n)))
        }))).concat([
            menus.line(),
            {text: qsTr("Change To"), children: menus.transitionRows()},
            menus.act(qsTr("Delete Transition"), "lift")
        ]);
    }

    function gapRows() {
        return [
            menus.act(qsTr("Ripple Delete"), "ripple-delete"),
            menus.act(qsTr("Delete Gaps"), "close-gaps"),
            menus.line(),
            menus.act(qsTr("Paste"), "paste"), menus.act(qsTr("Paste Insert"), "paste-insert"),
            menus.line()
        ].concat(menus.trackRows({}));
    }

    function trackRows(track) {
        const rows = [
            {text: qsTr("Add Video Track"), action: () => Edit.addTrack("video")},
            {text: qsTr("Add Audio Track"), action: () => Edit.addTrack("audio")}
        ];
        if (track.id)
            rows.push(
                {text: qsTr("Insert Track Above"),
                 action: () => Edit.insertTrack(track.kind, track.id, true)},
                {text: qsTr("Insert Track Below"),
                 action: () => Edit.insertTrack(track.kind, track.id, false)},
                menus.line(),
                {text: qsTr("Move Track Up"), action: () => Edit.moveTrack(track.id, 1)},
                {text: qsTr("Move Track Down"), action: () => Edit.moveTrack(track.id, -1)},
                {text: qsTr("Track Colour"), children:
                    [{text: qsTr("Clear Colour"), action: () => Edit.setTrackColor(track.id, 0)},
                     menus.line()].concat(menus.palette(menus.clipColors, 0,
                                          c => Edit.setTrackColor(track.id, c)))},
                {text: qsTr("Lock Track"), checked: !!track.locked,
                 action: () => Edit.toggleTrack(track.id, "locked")},
                menus.line(),
                {text: qsTr("Delete Track"), action: () => Edit.removeTrack(track.id)});
        rows.push(menus.act(qsTr("Delete Empty Tracks"), "delete-empty-tracks"));
        return rows;
    }

    function rulerRows() {
        return [
            menus.act(qsTr("Add Marker"), "marker"),
            menus.act(qsTr("Modify Marker…"), "modify-marker"),
            menus.act(qsTr("Delete Marker"), "delete-marker"),
            menus.line(),
            menus.act(qsTr("Mark In"), "mark-in"), menus.act(qsTr("Mark Out"), "mark-out"),
            menus.act(qsTr("Mark Clip"), "mark-clip"),
            menus.act(qsTr("Mark Selection"), "mark-selection"),
            menus.act(qsTr("Clear In and Out"), "clear-range"),
            menus.line(),
            menus.act(qsTr("Zoom to Fit"), "zoom-fit")
        ];
    }

    StripMenu {
        id: menu
        objectName: "editMenu"
        onVisibleChanged: if (!menu.visible && menus.home) menus.home.forceActiveFocus()
    }
}
