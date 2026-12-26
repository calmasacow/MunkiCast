// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtWebEngine
import MunkiCast

/// The stage: the graphic as it stands at the playhead.
///
/// The picture is the exported page, held at the playhead, in a web view. It used to be QML items
/// that imitated the page, and the two disagreed about where a rotated layer sits and how text
/// is centred -- so what was designed was not what played.
///
/// The handles over it are native. They outlive the drag that moves them, which the items could
/// not: every edit replaces `Graphics.frame`, a Repeater answers that by rebuilding its
/// delegates, and the one holding the mouse was destroyed after the first pixel.
Item {
    id: panel

    readonly property var doc: Graphics.graphic
    readonly property bool ready: Graphics.hasGraphic

    /// Stage pixels to screen pixels.
    readonly property real zoom: panel.ready
        ? Math.min((panel.width - 40) / panel.doc.width,
                   (panel.height - 40) / panel.doc.height)
        : 1

    /// The selected layer at the playhead, or null. Of several, the one that leads.
    readonly property var current: Graphics.frame.find(l => l.selected) ?? null
    readonly property bool several: Graphics.selectedLayers.length > 1

    /// The topmost layer under a point in graphic pixels, or null.
    ///
    /// A layer faded to nothing is passed over unless it is the selected one: it should not
    /// catch a click meant for what can be seen beneath it.
    function layerAt(px, py) {
        const layers = Graphics.frame;
        for (let i = layers.length - 1; i >= 0; --i) {
            const l = layers[i];
            if (!l.visible || l.locked || (l.opacity <= 0 && !l.selected))
                continue;
            const p = panel.turn(px - l.x - l.width / 2, py - l.y - l.height / 2, -l.rotation);
            if (Math.abs(p.x) <= l.width / 2 && Math.abs(p.y) <= l.height / 2)
                return l;
        }
        return null;
    }

    function turn(x, y, degrees) {
        const a = degrees * Math.PI / 180;
        return Qt.point(x * Math.cos(a) - y * Math.sin(a), x * Math.sin(a) + y * Math.cos(a));
    }

    /// How close, in screen pixels, an edge or a middle has to come before it snaps.
    readonly property real snapPx: 6

    /// What the drag in progress is lined up with: `across` for a line down the stage, where it
    /// is, and how far it runs. Graphic pixels.
    property var guides: []

    /// The upright box around a layer, which for a turned one is bigger than the layer.
    function boundsOf(l) {
        const a = l.rotation * Math.PI / 180;
        const w = Math.abs(l.width * Math.cos(a)) + Math.abs(l.height * Math.sin(a));
        const h = Math.abs(l.width * Math.sin(a)) + Math.abs(l.height * Math.cos(a));
        return Qt.rect(l.x + (l.width - w) / 2, l.y + (l.height - h) / 2, w, h);
    }

    /// The one upright box around several layers.
    function boundsOfAll(layers) {
        const all = layers.map(l => panel.boundsOf(l));
        const x = Math.min(...all.map(b => b.x)), y = Math.min(...all.map(b => b.y));
        return Qt.rect(x, y, Math.max(...all.map(b => b.x + b.width)) - x,
                       Math.max(...all.map(b => b.y + b.height)) - y);
    }

    /// Everything a layer can line up with: the edges and middle of the graphic, the safe area,
    /// and every other layer that can be seen. Taken once per drag, since nothing else moves.
    /// `moving` is the layers being dragged.
    function snapLines(moving) {
        const across = [], down = [];
        const add = (b, middle) => {
            for (const f of middle ? [0, 0.5, 1] : [0, 1]) {
                across.push({ at: b.x + b.width * f, from: b.y, to: b.y + b.height });
                down.push({ at: b.y + b.height * f, from: b.x, to: b.x + b.width });
            }
        };
        const w = panel.doc.width, h = panel.doc.height;
        add(Qt.rect(0, 0, w, h), true);
        add(Qt.rect(w * 0.05, h * 0.05, w * 0.9, h * 0.9), false);
        for (const l of Graphics.frame)
            if (!moving.some(m => m.id === l.id) && l.visible && l.opacity > 0)
                add(panel.boundsOf(l), true);
        return { across: across, down: down };
    }

    /// How far to shift so that the nearest of `edges` meets a line, or 0 if none is in reach.
    function pull(edges, lines) {
        let best = panel.snapPx / panel.zoom, shift = 0;
        for (const edge of edges)
            for (const line of lines) {
                const d = line.at - edge;
                if (Math.abs(d) < best) {
                    best = Math.abs(d);
                    shift = d;
                }
            }
        return shift;
    }

    /// Draw a guide along every line these edges now sit on, long enough to reach both things.
    function showGuides(b, xs, ys, lines) {
        const out = [];
        const collect = (edges, along, across, from, to) => {
            for (const edge of edges) {
                const met = along.filter(line => Math.abs(line.at - edge) < 0.01);
                if (met.length > 0)
                    out.push({ across: across, at: edge,
                               from: Math.min(from, ...met.map(line => line.from)),
                               to: Math.max(to, ...met.map(line => line.to)) });
            }
        };
        collect(xs, lines.across, true, b.y, b.y + b.height);
        collect(ys, lines.down, false, b.x, b.x + b.width);
        panel.guides = out;
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.window
    }

    Text {
        anchors.centerIn: parent
        visible: !panel.ready
        text: qsTr("No graphic open. Start one, or pick a template, in the Library panel.")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    // The stage itself. Checkerboard, because a broadcast graphic is transparent everywhere it
    // has not been drawn on and a flat background would hide exactly that.
    Rectangle {
        id: stage

        anchors.centerIn: parent
        visible: panel.ready
        width: panel.ready ? Math.round(panel.doc.width * panel.zoom) : 0
        height: panel.ready ? Math.round(panel.doc.height * panel.zoom) : 0
        color: "#1a1a1a"
        border.width: 1
        border.color: Theme.c.border

        Canvas {
            anchors.fill: parent
            onPaint: {
                const ctx = getContext("2d");
                ctx.reset();
                const s = 10;
                for (let y = 0; y < height; y += s) {
                    for (let x = 0; x < width; x += s) {
                        ctx.fillStyle = ((x / s + y / s) % 2 === 0) ? "#1f1f1f" : "#262626";
                        ctx.fillRect(x, y, s, s);
                    }
                }
            }
        }

        WebEngineView {
            id: page

            objectName: "graphicsStageView"

            property bool loaded: false
            readonly property string script: Graphics.stageScript
            readonly property string fonts: Graphics.stageFonts

            function bringUpToDate() {
                if (page.loaded && page.script !== "")
                    page.runJavaScript(page.script);
            }

            Connections {
                target: Graphics
                enabled: page.loaded
                function onPlayheadChanged() {
                    if (!Graphics.rehearsing)
                        page.runJavaScript("seek(" + Graphics.playhead + ")");
                }
                function onStageCommand(script) { page.runJavaScript(script); }
            }

            // What the script has to say for itself, while there is one running.
            Timer {
                interval: 250
                repeat: true
                running: Graphics.rehearsing && page.loaded
                onTriggered: page.runJavaScript("graphicState().errors",
                                                errors => Graphics.reportProblems(errors ?? []))
            }

            anchors.fill: parent
            backgroundColor: "transparent"
            // Pictures are files on this machine. Nothing on the stage comes from anywhere else.
            settings.localContentCanAccessRemoteUrls: false
            settings.focusOnNavigationEnabled: false
            Component.onCompleted: page.loadHtml(Graphics.stagePage, "file:///")
            onScriptChanged: if (!Graphics.rehearsing) page.bringUpToDate()
            onFontsChanged: if (page.loaded && page.fonts !== "") page.runJavaScript(page.fonts)
            onLoadingChanged: request => {
                page.loaded = request.status === WebEngineView.LoadSucceededStatus;
                if (page.loaded && page.fonts !== "")
                    page.runJavaScript(page.fonts);
                page.bringUpToDate();
            }
            onRenderProcessTerminated: {
                page.loaded = false;
                page.loadHtml(Graphics.stagePage, "file:///");
            }
        }
    }

    // The safe area, which is the one overlay a broadcast designer actually needs: text outside
    // it gets cropped on someone's screen.
    Rectangle {
        anchors.centerIn: stage
        width: stage.width * 0.9
        height: stage.height * 0.9
        visible: panel.ready
        color: "transparent"
        border.width: 1
        border.color: Theme.c.textMuted
        opacity: 0.25
    }

    DropArea {
        anchors.fill: stage
        enabled: panel.ready
        onDropped: drop => {
            for (const url of drop.urls)
                Graphics.addImage(String(url));
            drop.accept(Qt.CopyAction);
        }
    }

    Rectangle {
        visible: Graphics.rehearsing
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.top: parent.top
        anchors.topMargin: 4
        width: notice.implicitWidth + 20
        height: 20
        radius: 10
        color: Theme.c.warning
        Text {
            id: notice
            anchors.centerIn: parent
            text: qsTr("Rehearsing. Click to go back to editing")
            font.pixelSize: 10
            color: Theme.c.window
        }
        MouseArea {
            anchors.fill: parent
            onClicked: Graphics.rehearse(false)
        }
    }

    // ---- handles ----

    // Over the whole panel, and above the page, so the page never sees the pointer: a click past
    // the edge of the stage deselects, and a layer hanging off it can still be caught.
    MouseArea {
        id: surface

        objectName: "graphicsStageSurface"

        property point grab
        property point origin
        property bool holding: false
        property bool moving: false
        /// The selected layer pressed on. What that means waits for the release: a drag moves the
        /// whole selection, a click picks this one from it, or with a key held takes it out.
        property string picked: ""
        property bool adding: false
        /// Drawing a box around layers to select them, from `grab` to here.
        property bool sweeping: false
        property point reach
        readonly property rect swept: Qt.rect(Math.min(surface.grab.x, surface.reach.x),
                                              Math.min(surface.grab.y, surface.reach.y),
                                              Math.abs(surface.reach.x - surface.grab.x),
                                              Math.abs(surface.reach.y - surface.grab.y))
        /// The box around what is dragged as it was taken hold of, and what it can line up with.
        property rect bounds
        property var lines: null

        /// Select every layer the box touches, besides what is selected already if adding.
        function gather() {
            const at = surface.mapToItem(stage, surface.swept.x, surface.swept.y);
            const x = at.x / panel.zoom, y = at.y / panel.zoom;
            const w = surface.swept.width / panel.zoom, h = surface.swept.height / panel.zoom;
            Graphics.selectLayers(Graphics.frame.filter(l => {
                if (surface.adding && l.chosen)
                    return true;
                const b = panel.boundsOf(l);
                return l.visible && !l.locked && l.opacity > 0 && b.x < x + w && b.x + b.width > x
                    && b.y < y + h && b.y + b.height > y;
            }).map(l => l.id));
        }

        function finish() {
            panel.guides = [];
            surface.holding = false;
            surface.moving = false;
            surface.sweeping = false;
            surface.picked = "";
            Graphics.endGesture();
        }

        anchors.fill: parent
        enabled: panel.ready && !Graphics.rehearsing
        // The right button is taken and ignored, or the web view opens a browser's menu.
        acceptedButtons: Qt.LeftButton | Qt.RightButton

        onPressed: mouse => {
            if (mouse.button !== Qt.LeftButton)
                return;
            const at = surface.mapToItem(stage, mouse.x, mouse.y);
            const hit = panel.layerAt(at.x / panel.zoom, at.y / panel.zoom);
            surface.adding = (mouse.modifiers & (Qt.ShiftModifier | Qt.ControlModifier)) !== 0;
            surface.grab = Qt.point(mouse.x, mouse.y);
            surface.reach = surface.grab;
            surface.holding = hit !== null;
            surface.sweeping = hit === null;
            surface.picked = "";
            if (!hit) {
                if (!surface.adding)
                    Graphics.selectLayer("");
                return;
            }
            if (hit.chosen) {
                surface.picked = hit.id;
                Graphics.leadWith(hit.id);
            } else if (surface.adding) {
                Graphics.toggleLayer(hit.id);
            } else {
                Graphics.selectLayer(hit.id);
            }
            const dragged = Graphics.frame.filter(l => l.chosen && !l.locked);
            surface.origin = Qt.point(hit.x, hit.y);
            surface.bounds = panel.boundsOfAll(dragged);
            surface.lines = panel.snapLines(dragged);
        }
        onPositionChanged: mouse => {
            if (surface.sweeping)
                surface.reach = Qt.point(mouse.x, mouse.y);
            if (!surface.holding)
                return;
            let dx = mouse.x - surface.grab.x;
            let dy = mouse.y - surface.grab.y;
            // A click is not a drag: selecting a layer must not nudge it.
            if (!surface.moving && Math.hypot(dx, dy) < 3)
                return;
            surface.moving = true;
            const straight = mouse.modifiers & Qt.ShiftModifier;
            const sideways = Math.abs(dx) > Math.abs(dy);
            if (straight) {
                if (sideways)
                    dy = 0;
                else
                    dx = 0;
            }
            let x = Math.round(surface.origin.x + dx / panel.zoom);
            let y = Math.round(surface.origin.y + dy / panel.zoom);
            // Control lets go of the lines for as long as it is held.
            if (Preferences.snapGraphics && !(mouse.modifiers & Qt.ControlModifier)) {
                const b = surface.bounds;
                const xs = at => [0, 0.5, 1].map(f => b.x + at - surface.origin.x + b.width * f);
                const ys = at => [0, 0.5, 1].map(f => b.y + at - surface.origin.y + b.height * f);
                // Held to one direction, it is not pulled in the other.
                if (!straight || sideways)
                    x += panel.pull(xs(x), surface.lines.across);
                if (!straight || !sideways)
                    y += panel.pull(ys(y), surface.lines.down);
                panel.showGuides(Qt.rect(xs(x)[0], ys(y)[0], b.width, b.height),
                                 xs(x), ys(y), surface.lines);
            } else {
                panel.guides = [];
            }
            Graphics.moveSelectedLayer(x, y);
        }
        onReleased: {
            if (surface.sweeping && surface.swept.width + surface.swept.height >= 3)
                surface.gather();
            else if (surface.picked !== "" && !surface.moving) {
                if (surface.adding)
                    Graphics.toggleLayer(surface.picked);
                else if (panel.several)
                    Graphics.selectLayer(surface.picked);
            }
            surface.finish();
        }
        onCanceled: surface.finish()
    }

    // The rest of the selection. No handles: only a layer by itself can be resized.
    Repeater {
        model: panel.several && !Graphics.rehearsing
               ? Graphics.frame.filter(l => l.chosen && !l.selected) : []

        delegate: Rectangle {
            required property var modelData

            objectName: "graphicsAlsoSelected"
            x: stage.x + modelData.x * panel.zoom
            y: stage.y + modelData.y * panel.zoom
            width: modelData.width * panel.zoom
            height: modelData.height * panel.zoom
            rotation: modelData.rotation
            color: "transparent"
            border.width: 1
            border.color: Theme.c.accent
        }
    }

    Rectangle {
        visible: surface.sweeping && surface.swept.width + surface.swept.height >= 3
        x: surface.swept.x
        y: surface.swept.y
        width: surface.swept.width
        height: surface.swept.height
        color: Qt.alpha(Theme.c.accent, 0.12)
        border.width: 1
        border.color: Theme.c.accent
    }

    Rectangle {
        id: box

        objectName: "graphicsSelection"
        visible: panel.current !== null && !Graphics.rehearsing
        x: stage.x + (panel.current?.x ?? 0) * panel.zoom
        y: stage.y + (panel.current?.y ?? 0) * panel.zoom
        width: (panel.current?.width ?? 0) * panel.zoom
        height: (panel.current?.height ?? 0) * panel.zoom
        rotation: panel.current?.rotation ?? 0
        color: "transparent"
        border.width: 1
        border.color: Theme.c.accent

        // Which layer is a slot the show fills in. On the handles rather than in the picture,
        // because the picture is what goes to air.
        Text {
            anchors.left: parent.left
            anchors.bottom: parent.top
            anchors.bottomMargin: 6
            visible: text !== ""
            text: panel.current?.dataField ?? ""
            font.pixelSize: 10
            font.family: "monospace"
            color: Theme.c.accent
        }

        Repeater {
            // Fixed, so these are never rebuilt under the pointer.
            model: [Qt.point(-1, -1), Qt.point(1, -1), Qt.point(-1, 1), Qt.point(1, 1)]

            delegate: Rectangle {
                id: handle

                required property point modelData

                objectName: "graphicsHandle"
                x: (handle.modelData.x + 1) / 2 * box.width - width / 2
                y: (handle.modelData.y + 1) / 2 * box.height - height / 2
                width: 9
                height: 9
                visible: !panel.several && !(panel.current?.locked ?? true)
                color: Theme.c.window
                border.width: 1
                border.color: Theme.c.accent

                MouseArea {
                    id: corner

                    property point grab
                    /// The layer as it was when the corner was taken.
                    property var from: null
                    property var lines: null

                    function finish() {
                        panel.guides = [];
                        corner.from = null;
                        Graphics.endGesture();
                    }

                    anchors.fill: parent
                    anchors.margins: -4
                    cursorShape: handle.modelData.x === handle.modelData.y
                                 ? Qt.SizeFDiagCursor : Qt.SizeBDiagCursor

                    onPressed: mouse => {
                        // Measured against the panel: the handle itself moves with the drag.
                        corner.grab = corner.mapToItem(panel, mouse.x, mouse.y);
                        corner.from = panel.current;
                        corner.lines = panel.snapLines([panel.current]);
                    }
                    onPositionChanged: mouse => {
                        const l = corner.from;
                        if (!l)
                            return;
                        const at = corner.mapToItem(panel, mouse.x, mouse.y);
                        // Along the layer's own axes, so a turned layer grows the way its
                        // corner is pulled.
                        const d = panel.turn((at.x - corner.grab.x) / panel.zoom,
                                             (at.y - corner.grab.y) / panel.zoom, -l.rotation);
                        const sx = handle.modelData.x, sy = handle.modelData.y;
                        let w = Math.max(1, Math.round(l.width + d.x * sx));
                        let h = Math.max(1, Math.round(l.height + d.y * sy));
                        // A turned layer's corner moves along slanted lines, and there is
                        // nothing upright for it to meet.
                        if (Preferences.snapGraphics && l.rotation % 360 === 0 &&
                                !(mouse.modifiers & Qt.ControlModifier)) {
                            const right = () => sx > 0 ? l.x + w : l.x + l.width - w;
                            const bottom = () => sy > 0 ? l.y + h : l.y + l.height - h;
                            w = Math.max(1, w + sx * panel.pull([right()], corner.lines.across));
                            h = Math.max(1, h + sy * panel.pull([bottom()], corner.lines.down));
                            panel.showGuides(Qt.rect(sx > 0 ? l.x : right(),
                                                     sy > 0 ? l.y : bottom(), w, h),
                                             [right()], [bottom()], corner.lines);
                        } else {
                            panel.guides = [];
                        }
                        // The opposite corner stays put, so the centre moves by half the growth.
                        const c = panel.turn((w - l.width) / 2 * handle.modelData.x,
                                             (h - l.height) / 2 * handle.modelData.y, l.rotation);
                        Graphics.resizeSelectedLayer(l.x + l.width / 2 + c.x - w / 2,
                                                     l.y + l.height / 2 + c.y - h / 2, w, h);
                    }
                    onReleased: corner.finish()
                    onCanceled: corner.finish()
                }
            }
        }
    }

    Repeater {
        model: panel.guides

        delegate: Rectangle {
            required property var modelData

            objectName: "graphicsGuide"
            x: stage.x + Math.round((modelData.across ? modelData.at : modelData.from) * panel.zoom)
            y: stage.y + Math.round((modelData.across ? modelData.from : modelData.at) * panel.zoom)
            width: modelData.across ? 1 : (modelData.to - modelData.from) * panel.zoom
            height: modelData.across ? (modelData.to - modelData.from) * panel.zoom : 1
            // Not the theme's: it has to stand out from whatever has been drawn, in any theme.
            color: "#ff2fd0"
        }
    }

    Text {
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 8
        visible: panel.ready
        text: panel.ready ? panel.doc.width + "×" + panel.doc.height + " · " +
                            Math.round(panel.zoom * 100) + "%" : ""
        font.pixelSize: 10
        font.family: "monospace"
        color: Theme.c.textMuted
    }
}
