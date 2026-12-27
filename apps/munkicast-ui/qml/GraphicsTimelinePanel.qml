// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// Layers down, frames across: when each is on screen, and its keyframes.
///
/// Everything that can be dragged is hit-tested by one area over the lanes rather than owning an
/// area of its own. Every edit replaces `Graphics.graphic`, a Repeater answers that by rebuilding
/// its delegates, and a bar or a key holding the mouse would be destroyed by its first pixel.
Item {
    id: panel

    readonly property var doc: Graphics.graphic
    /// Asked of the document itself. `Graphics.hasGraphic` is a second binding on the same signal,
    /// and for a moment after the graphic is closed the two disagree.
    readonly property bool ready: panel.doc.layers !== undefined
    readonly property int headerWidth: 170
    readonly property int rowHeight: 22
    readonly property int duration: panel.ready ? panel.doc.duration : 0

    /// 1 shows the whole graphic.
    property real zoom: 1
    property real offset: 0
    readonly property real laneWidth: Math.max(1, panel.width - panel.headerWidth - 20)
    readonly property real scale: panel.duration > 0
        ? panel.laneWidth / panel.duration * panel.zoom : 1

    /// The keyframe the footer acts on: layer, channel (empty for all of them) and frame.
    property var picked: null
    /// Null as well once an undo, or opening another graphic, has taken it away.
    readonly property var key: {
        const k = panel.picked;
        const row = k ? panel.rows.find(r => r.layer.id === k.layer && r.channel === k.channel) : null;
        const at = row ? panel.keysOf(row).find(x => x.at === k.at) : null;
        return at ? { layer: k.layer, channel: k.channel, at: k.at, ease: at.ease } : null;
    }

    /// Topmost layer first, as they are seen. The selected one opens to a lane per channel.
    readonly property var rows: {
        const out = [];
        if (!panel.ready)
            return out;
        const layers = panel.doc.layers;
        for (let i = layers.length - 1; i >= 0; --i) {
            const l = layers[i];
            out.push({ layer: l, index: i, channel: "" });
            if (l.id !== Graphics.selectedLayer)
                continue;
            for (const name of ["x", "y", "width", "height", "rotation", "opacity"])
                if (l.channels[name].keys.length > 0)
                    out.push({ layer: l, index: i, channel: name });
        }
        return out;
    }

    function xOf(frame) {
        return panel.headerWidth + frame * panel.scale - panel.offset;
    }

    function frameAt(x) {
        return Math.max(0, Math.min(panel.duration,
            Math.round((x - panel.headerWidth + panel.offset) / panel.scale)));
    }

    function keysOf(row) {
        const seen = {};
        for (const name in row.layer.channels)
            if (row.channel === "" || row.channel === name)
                for (const k of row.layer.channels[name].keys)
                    seen[k.at] = k.ease;
        return Object.keys(seen).map(at => ({ at: Number(at), ease: seen[at] }));
    }

    function outOf(layer) {
        return layer.out < 0 ? panel.duration : Math.min(layer.out, panel.duration);
    }

    function pan(to) {
        panel.offset = Math.max(0, Math.min(panel.laneWidth * (panel.zoom - 1), to));
    }

    // ---- playing ----

    /// Frames of the graphic per frame of time: 1 plays, -1 plays backwards, 0 is stopped.
    property real speed: 0
    property bool looping: true
    property real clock: 0

    function shuttle(direction) {
        if (!panel.ready)
            return;
        // A second press goes faster, the way every editor's J and L do.
        const same = panel.speed * direction > 0;
        panel.speed = direction * (same ? Math.min(8, Math.abs(panel.speed) * 2) : 1);
        panel.clock = Graphics.playhead;
        if (direction > 0 && !same && Graphics.playhead >= panel.duration)
            panel.clock = 0;
    }

    function toggle() {
        if (panel.speed !== 0)
            panel.speed = 0;
        else
            panel.shuttle(1);
    }

    onReadyChanged: if (!panel.ready) panel.speed = 0

    FrameAnimation {
        running: panel.speed !== 0 && panel.ready && !Graphics.rehearsing
        onTriggered: {
            let at = panel.clock + frameTime * panel.doc.fps * panel.speed;
            if (at > panel.duration || at < 0) {
                if (panel.looping) {
                    at = at < 0 ? panel.duration : 0;
                } else {
                    at = Math.max(0, Math.min(panel.duration, at));
                    panel.speed = 0;
                }
            }
            panel.clock = at;
            if (Math.floor(at) !== Graphics.playhead)
                Graphics.setPlayhead(Math.floor(at));
        }
    }

    Repeater {
        model: ["graphics-timeline", "graphics-stage"]
        delegate: TransportKeys {
            required property string modelData
            panelId: modelData
            enabled: panel.ready
            onReverse: panel.shuttle(-1)
            onForward: panel.shuttle(1)
            onStop: panel.speed = 0
            onToggle: panel.toggle()
        }
    }

    Shortcut {
        sequence: "Delete"
        enabled: panel.visible && panel.key !== null &&
                 Workspace.focusedPanel === "graphics-timeline"
        onActivated: panel.removeKey()
    }

    function removeKey() {
        const k = panel.key;
        panel.picked = null;
        if (k)
            Graphics.removeKeyframe(k.layer, k.channel, k.at);
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.window
    }

    Text {
        anchors.centerIn: parent
        visible: !panel.ready
        text: qsTr("No graphic open")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    // ---- ruler ----
    Rectangle {
        id: ruler

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: 24
        visible: panel.ready
        color: Theme.c.panelHeader

        Row {
            z: 2
            anchors.left: parent.left
            anchors.leftMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4

            ToolButton {
                label: "⏮"
                tip: qsTr("To the first frame")
                onClicked: Graphics.setPlayhead(0)
            }
            ToolButton {
                objectName: "graphicsPlay"
                label: panel.speed !== 0 ? "⏸" : "▶"
                tip: panel.speed !== 0 ? qsTr("Pause (Space)") : qsTr("Play (Space, or J K L)")
                active: panel.speed !== 0
                onClicked: panel.toggle()
            }
            ToolButton {
                label: "⟳"
                tip: qsTr("Go round again at the end")
                active: panel.looping
                onClicked: panel.looping = !panel.looping
            }
        }

        Item {
            anchors.left: parent.left
            anchors.leftMargin: panel.headerWidth - 6
            anchors.right: parent.right
            height: parent.height
            clip: true

            Repeater {
                // A tick every second. A graphic is seconds long, so seconds are the only unit
                // that needs labelling.
                model: panel.ready ? Math.floor(panel.duration / panel.doc.fps) + 1 : 0

                delegate: Item {
                    required property int index

                    x: panel.xOf(index * panel.doc.fps) - panel.headerWidth + 6
                    height: ruler.height

                    Rectangle {
                        width: 1
                        height: parent.height
                        color: Theme.c.border
                    }
                    Text {
                        x: 3
                        y: 2
                        text: parent.index + "s"
                        font.pixelSize: 9
                        color: Theme.c.textMuted
                    }
                }
            }

            // Where Play goes round, and where it holds.
            Rectangle {
                readonly property int from: panel.ready ? panel.doc.loop : -1
                readonly property int to: panel.ready && panel.doc.stop >= 0
                                          ? panel.doc.stop : panel.duration
                visible: from >= 0
                x: panel.xOf(from) - panel.headerWidth + 6
                width: Math.max(1, (to - from) * panel.scale)
                y: parent.height - 5
                height: 5
                color: Theme.c.accent
                opacity: 0.6
            }
            Rectangle {
                visible: panel.ready && panel.doc.stop >= 0
                x: panel.xOf(panel.ready ? panel.doc.stop : 0) - panel.headerWidth + 1
                y: parent.height - 13
                width: 10
                height: 13
                radius: 1
                color: Theme.c.warning
                Text {
                    anchors.centerIn: parent
                    text: "■"
                    font.pixelSize: 7
                    color: Theme.c.window
                }
            }
        }

        MouseArea {
            id: rulerMouse

            property string holding: ""

            anchors.fill: parent
            anchors.leftMargin: panel.headerWidth - 6
            hoverEnabled: true

            function near(frame, x) {
                return frame >= 0 && Math.abs(panel.xOf(frame) - x) < 7;
            }
            function at(mouse) { return mouse.x + panel.headerWidth - 6; }

            onPressed: mouse => {
                const low = mouse.y > height - 14;
                rulerMouse.holding =
                    low && rulerMouse.near(panel.doc.stop, rulerMouse.at(mouse)) ? "stop"
                    : low && rulerMouse.near(panel.doc.loop, rulerMouse.at(mouse)) ? "loop"
                    : "playhead";
                panel.speed = 0;
                if (rulerMouse.holding === "playhead")
                    Graphics.setPlayhead(panel.frameAt(rulerMouse.at(mouse)));
            }
            onPositionChanged: mouse => {
                if (!pressed)
                    return;
                const to = panel.frameAt(rulerMouse.at(mouse));
                if (rulerMouse.holding === "stop")
                    Graphics.setPlayout(Math.max(to, panel.doc.loop + 1), panel.doc.loop);
                else if (rulerMouse.holding === "loop")
                    Graphics.setPlayout(panel.doc.stop, Math.min(to,
                        (panel.doc.stop >= 0 ? panel.doc.stop : panel.duration) - 1));
                else
                    Graphics.setPlayhead(to);
            }
            onReleased: {
                rulerMouse.holding = "";
                Graphics.endGesture();
            }
        }
        ToolTipText {
            text: qsTr("Play stops at ■ and holds. Stop plays what comes after it.")
            visible: rulerMouse.containsMouse && !rulerMouse.pressed && panel.ready &&
                     rulerMouse.near(panel.doc.stop, rulerMouse.mouseX + panel.headerWidth - 6)
            hoverArea: rulerMouse
        }
    }

    // ---- lanes ----
    Flickable {
        id: view

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: ruler.bottom
        anchors.bottom: footer.top
        visible: panel.ready
        clip: true
        interactive: false
        contentWidth: width
        contentHeight: panel.rows.length * panel.rowHeight

        Repeater {
            // Count rather than array, so editing a layer updates rows in place instead of
            // destroying and recreating every layer delegate and keyframe diamond.
            model: panel.rows.length

            delegate: Item {
                id: row

                required property int index
                readonly property var modelData: panel.rows[row.index] || ({layer: {id: "", name: "", kind: "", visible: true, locked: false, in: 0, out: -1, channels: {}}, index: 0, channel: ""})
                readonly property var node: row.modelData.layer
                readonly property bool whole: row.modelData.channel === ""
                readonly property bool current: Graphics.selectedLayers.includes(row.node.id)

                y: row.index * panel.rowHeight
                width: view.width
                height: panel.rowHeight

                Rectangle {
                    anchors.fill: parent
                    color: row.current ? Theme.c.accent
                         : row.index % 2 === 0 ? Theme.c.panelBackground : "transparent"
                    opacity: row.current ? (row.whole ? 0.2 : 0.08) : 1
                }

                Item {
                    x: panel.headerWidth - 6
                    width: row.width - x
                    height: row.height
                    clip: true

                    Rectangle {
                        visible: row.whole
                        x: panel.xOf(row.node.in) - panel.headerWidth + 6
                        width: Math.max(2, (panel.outOf(row.node) - row.node.in) * panel.scale)
                        y: 3
                        height: parent.height - 6
                        radius: 2
                        color: Qt.alpha(Theme.c.accent, row.node.visible ? 0.3 : 0.1)
                        border.width: 1
                        border.color: Qt.alpha(Theme.c.accent, row.current ? 0.9 : 0.4)
                    }

                    Repeater {
                        model: panel.keysOf(row.modelData)

                        delegate: Rectangle {
                            required property var modelData
                            readonly property bool chosen: panel.key !== null &&
                                panel.key.layer === row.node.id &&
                                panel.key.at === modelData.at &&
                                (panel.key.channel === "" ||
                                 panel.key.channel === row.modelData.channel)

                            x: panel.xOf(modelData.at) - panel.headerWidth + 6 - 4
                            y: (row.height - 8) / 2
                            width: 8
                            height: 8
                            // Shaped by how it leaves: square holds, round eases.
                            radius: modelData.ease === "linear" || modelData.ease === "hold" ? 0 : 2
                            rotation: modelData.ease === "hold" ? 0 : 45
                            color: chosen ? Theme.c.warning
                                 : row.current ? Theme.c.accent : Theme.c.textMuted
                        }
                    }
                }

                Text {
                    anchors.left: parent.left
                    anchors.leftMargin: row.whole ? 28 : 40
                    anchors.verticalCenter: parent.verticalCenter
                    width: panel.headerWidth - anchors.leftMargin - 26
                    text: row.whole ? row.node.name : row.modelData.channel
                    font.pixelSize: row.whole ? 11 : 10
                    color: row.whole && row.node.visible ? Theme.c.text : Theme.c.textMuted
                    elide: Text.ElideRight
                }
                Text {
                    visible: row.whole
                    x: 8
                    anchors.verticalCenter: parent.verticalCenter
                    text: ({ text: "T", image: "▨", ellipse: "◯", composition: "◈" })[row.node.kind] ?? "▭"
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                }
                Text {
                    visible: row.whole && row.node.locked
                    x: panel.headerWidth - 24
                    anchors.verticalCenter: parent.verticalCenter
                    text: "🔒"
                    font.pixelSize: 9
                    color: Theme.c.textMuted
                }
            }
        }

        // Where a layer dragged by its name will land.
        Rectangle {
            visible: hand.what === "order" && hand.moved
            x: 0
            y: hand.dropRow * panel.rowHeight - 1
            width: view.width
            height: 2
            color: Theme.c.accent
        }

        MouseArea {
            id: hand

            property string what: ""
            property var row: null
            property int grabbed: 0
            property bool moved: false
            property int dropRow: 0
            property point from

            function hit(x, y) {
                const row = panel.rows[Math.floor(y / panel.rowHeight)];
                if (!row)
                    return { what: "", row: null };
                if (x < panel.headerWidth - 6)
                    return { what: row.channel === "" ? "order" : "", row: row };
                for (const k of panel.keysOf(row))
                    if (Math.abs(panel.xOf(k.at) - x) <= 6)
                        return { what: "key", row: row, at: k.at };
                if (row.channel !== "")
                    return { what: "", row: row };
                const start = panel.xOf(row.layer.in), end = panel.xOf(panel.outOf(row.layer));
                return { what: Math.abs(x - start) <= 5 ? "in" : Math.abs(x - end) <= 5 ? "out"
                               : x > start && x < end ? "bar" : "", row: row };
            }

            objectName: "graphicsTimelineSurface"
            width: view.width
            height: Math.max(view.height, view.contentHeight)
            hoverEnabled: true
            cursorShape: {
                const what = hand.pressed ? hand.what : hand.hit(mouseX, mouseY).what;
                return what === "in" || what === "out" || what === "key" ? Qt.SizeHorCursor
                     : Qt.ArrowCursor;
            }

            onPressed: mouse => {
                const h = hand.hit(mouse.x, mouse.y);
                hand.what = h.what;
                hand.row = h.row;
                hand.moved = false;
                hand.from = Qt.point(mouse.x, mouse.y);
                panel.picked = null;
                if (!h.row) {
                    Graphics.selectLayer("");
                    return;
                }
                // As in any list: Control adds one or takes it out, Shift takes all in between.
                if (mouse.modifiers & (Qt.ControlModifier | Qt.ShiftModifier)) {
                    const id = h.row.layer.id;
                    const ids = panel.doc.layers.map(l => l.id);
                    const from = ids.indexOf(Graphics.selectedLayer), to = ids.indexOf(id);
                    if ((mouse.modifiers & Qt.ShiftModifier) && from >= 0) {
                        const run = ids.slice(Math.min(from, to), Math.max(from, to) + 1);
                        Graphics.selectLayers(run);
                        // Still the one the next Shift counts from.
                        Graphics.leadWith(ids[from]);
                    } else {
                        Graphics.toggleLayer(id);
                    }
                    hand.what = "";
                    return;
                }
                if (h.what === "key") {
                    panel.picked = { layer: h.row.layer.id, channel: h.row.channel, at: h.at };
                    hand.grabbed = h.at;
                } else {
                    hand.grabbed = panel.frameAt(mouse.x) - h.row.layer.in;
                }
                if (h.row.layer.id !== Graphics.selectedLayer || Graphics.selectedLayers.length > 1)
                    Graphics.selectLayer(h.row.layer.id);
            }
            onPositionChanged: mouse => {
                if (!pressed || !hand.row || hand.what === "")
                    return;
                if (!hand.moved && Math.hypot(mouse.x - hand.from.x, mouse.y - hand.from.y) < 3)
                    return;
                hand.moved = true;
                const at = panel.frameAt(mouse.x);
                const l = hand.row.layer;
                if (hand.what === "key") {
                    if (Graphics.moveKeyframe(l.id, hand.row.channel, hand.grabbed, at)) {
                        hand.grabbed = at;
                        panel.picked = { layer: l.id, channel: hand.row.channel, at: at };
                    }
                } else if (hand.what === "in") {
                    Graphics.setLayerSpan(l.id, Math.min(at, panel.outOf(l) - 1), l.out, false);
                } else if (hand.what === "out") {
                    // Pulled to the very end it follows the end, however long that becomes.
                    Graphics.setLayerSpan(l.id, l.in, at >= panel.duration ? -1
                                          : Math.max(at, l.in + 1), false);
                } else if (hand.what === "bar") {
                    const now = panel.doc.layers.find(x => x.id === l.id);
                    const to = Math.max(0, at - hand.grabbed);
                    if (now && to !== now.in)
                        Graphics.setLayerSpan(l.id, to, now.out < 0 ? -1 : now.out, true);
                } else if (hand.what === "order") {
                    hand.dropRow = Math.max(0, Math.min(panel.rows.length,
                                                        Math.round(mouse.y / panel.rowHeight)));
                }
            }
            onReleased: {
                if (hand.what === "order" && hand.moved) {
                    // Rows run from the top layer down; the document from the bottom up.
                    const above = panel.rows.slice(0, hand.dropRow)
                        .filter(r => r.channel === "" && r.layer.id !== hand.row.layer.id).length;
                    Graphics.reorderLayer(hand.row.layer.id, panel.doc.layers.length - 1 - above);
                }
                hand.what = "";
                hand.moved = false;
                Graphics.endGesture();
            }
            onCanceled: {
                hand.what = "";
                hand.moved = false;
                Graphics.endGesture();
            }
            onWheel: wheel => {
                const by = wheel.angleDelta.y / 120;
                if (wheel.modifiers & Qt.ControlModifier) {
                    // About the pointer, so what is under it stays under it.
                    const frame = (wheel.x - panel.headerWidth + panel.offset) / panel.scale;
                    panel.zoom = Math.max(1, Math.min(40, panel.zoom * Math.pow(1.25, by)));
                    panel.pan(frame * panel.scale - wheel.x + panel.headerWidth);
                } else if (wheel.modifiers & Qt.ShiftModifier || view.contentHeight <= view.height) {
                    panel.pan(panel.offset - by * 60);
                } else {
                    view.contentY = Math.max(0, Math.min(view.contentHeight - view.height,
                                                         view.contentY - by * 40));
                }
            }
        }
    }

    // ---- playhead ----
    Rectangle {
        visible: panel.ready && x >= panel.headerWidth - 1
        x: panel.xOf(Graphics.playhead)
        y: 0
        width: 1
        height: footer.y
        color: Theme.c.error
    }

    Rectangle {
        id: footer

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 26
        visible: panel.ready
        color: Theme.c.panelHeader

        Row {
            anchors.left: parent.left
            anchors.leftMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            spacing: 6

            Text {
                anchors.verticalCenter: parent.verticalCenter
                width: 116
                text: panel.ready ? qsTr("frame %1 of %2").arg(Graphics.playhead).arg(panel.duration)
                                  : ""
                font.pixelSize: 10
                font.family: "monospace"
                color: Theme.c.textMuted
            }
            ToolButton {
                label: "■"
                tip: active ? qsTr("Remove the hold: play to the end and stay there")
                            : qsTr("Hold here on Play. Stop plays the rest")
                active: panel.ready && panel.doc.stop === Graphics.playhead
                onClicked: Graphics.setPlayout(active ? -1 : Graphics.playhead,
                    !active && panel.doc.loop >= Graphics.playhead ? -1 : panel.doc.loop)
            }
            ToolButton {
                label: "⟲"
                tip: active ? qsTr("Stand still while holding")
                            : qsTr("While holding, go round again from here")
                active: panel.ready && panel.doc.loop === Graphics.playhead
                enabled: panel.ready && Graphics.playhead <
                         (panel.doc.stop >= 0 ? panel.doc.stop : panel.duration)
                onClicked: Graphics.setPlayout(panel.doc.stop, active ? -1 : Graphics.playhead)
            }
            ChoiceField {
                visible: panel.key !== null
                anchors.verticalCenter: parent.verticalCenter
                width: 170
                label: qsTr("Leaves")
                labelWidth: 44
                choices: ["linear", "smooth", "in", "out", "hold", "back"]
                choiceLabels: ({ linear: qsTr("Linear"), smooth: qsTr("Ease in and out"),
                                 in: qsTr("Slow start"), out: qsTr("Slow finish"),
                                 hold: qsTr("Hold, then jump"), back: qsTr("Overshoot") })
                value: panel.key ? panel.key.ease : ""
                onCommitted: value => Graphics.setKeyframeEase(panel.key.layer, panel.key.channel,
                                                               panel.key.at, value)
            }
            ToolButton {
                visible: panel.key !== null
                label: "✕"
                tip: qsTr("Remove this keyframe (Delete)")
                onClicked: panel.removeKey()
            }
        }

        Row {
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            spacing: 6

            // One diamond per channel: lit when the selected layer is keyed at this frame,
            // which is the control every keyframe animator reaches for first.
            Repeater {
                model: [["x", "X"], ["y", "Y"], ["width", "W"], ["height", "H"],
                        ["rotation", "R"], ["opacity", "O"]]

                delegate: Rectangle {
                    id: diamond

                    required property var modelData

                    /// A plain property refreshed on a signal, not a binding: `hasKeyframe` is a
                    /// function call, and a binding on one would never be evaluated again.
                    property bool keyed: false

                    function refresh() {
                        diamond.keyed = Graphics.selectedLayer !== "" &&
                                        Graphics.hasKeyframe(diamond.modelData[0]);
                    }

                    Component.onCompleted: diamond.refresh()

                    Connections {
                        target: Graphics

                        // `diamond`, not `parent`: inside Connections the parent is the Row.
                        function onFrameChanged() { diamond.refresh(); }
                        function onSelectionChanged() { diamond.refresh(); }
                    }

                    width: 26
                    height: 20
                    radius: 2
                    color: keyMouse.containsMouse ? Theme.c.panelHeaderActive : "transparent"
                    border.width: 1
                    border.color: Theme.c.border
                    opacity: Graphics.selectedLayer ? 1.0 : 0.35

                    Row {
                        anchors.centerIn: parent
                        spacing: 4
                        Rectangle {
                            anchors.verticalCenter: parent.verticalCenter
                            width: 6
                            height: 6
                            rotation: 45
                            color: diamond.keyed ? Theme.c.accent : "transparent"
                            border.width: 1
                            border.color: diamond.keyed ? Theme.c.accent : Theme.c.textMuted
                        }
                        Text {
                            text: diamond.modelData[1]
                            font.pixelSize: 9
                            color: Theme.c.textMuted
                        }
                    }

                    MouseArea {
                        id: keyMouse

                        anchors.fill: parent
                        hoverEnabled: true
                        enabled: Graphics.selectedLayer !== ""
                        onClicked: Graphics.setKeyframe(diamond.modelData[0], !diamond.keyed)
                    }

                    ToolTipText {
                        text: diamond.keyed
                              ? qsTr("Remove the %1 keyframe here").arg(diamond.modelData[0])
                              : qsTr("Key %1 at this frame").arg(diamond.modelData[0])
                        visible: keyMouse.containsMouse
                        hoverArea: keyMouse
                    }
                }
            }
        }
    }
}
