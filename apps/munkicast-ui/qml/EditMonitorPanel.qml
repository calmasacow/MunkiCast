// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Window
import MunkiCast

/// The Timeline viewer: the frame under the playhead, as it will be delivered.
///
/// Every track that shows, with its effects, its transforms and its transitions, made by the
/// same code an export is made with.
Item {
    id: panel

    readonly property var doc: Edit.timelineSummary
    readonly property bool ready: Edit.hasTimeline
    readonly property int total: panel.ready ? (panel.doc.duration || 0) : 0
    readonly property int inPoint: panel.ready ? (panel.doc.inPoint ?? -1) : -1
    readonly property int outPoint: panel.ready ? (panel.doc.outPoint ?? -1) : -1
    /// "", "transform" or "crop": what is drawn over the picture to be dragged.
    property string overlay: ""
    property bool fullScreen: false
    // It shows the timeline, so the keys are the timeline's, wherever it was opened from.
    onFullScreenChanged: if (panel.fullScreen) Workspace.focusPanel("edit-program")

    readonly property var zooms: [0, 0.25, 0.5, 0.75, 1, 1.5, 2, 4]
    function zoomName(z) { return z === 0 ? qsTr("Fit") : Math.round(z * 100) + "%"; }

    function transport(verb) {
        if (verb === "first") Edit.goToStart();
        else if (verb === "last") Edit.goToEnd();
        else if (verb === "stop") Edit.pause();
        else if (verb === "play") Edit.rate > 0 ? Edit.pause() : (Edit.pause(), Edit.play());
        else if (verb === "reverse") Edit.shuttle(-1);
        else if (verb === "loop") Edit.looping = !Edit.looping;
    }

    Connections {
        target: Edit
        function onViewRequested(what) {
            if (what === "full-screen")
                panel.fullScreen = !panel.fullScreen;
        }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.panelBackground
    }
    MouseArea {
        anchors.fill: parent
        onPressed: event => { Workspace.focusPanel("edit-program"); event.accepted = false; }
    }

    EditMenus { id: menus; home: panel }

    // ---- the line over the picture ----
    Rectangle {
        id: head

        anchors { left: parent.left; right: parent.right; top: parent.top }
        height: 26
        color: Theme.c.panelHeader

        Row {
            id: headLeft
            anchors { left: parent.left; leftMargin: 6; verticalCenter: parent.verticalCenter }
            spacing: 6

            EditDrop {
                objectName: "viewerZoom"
                text: panel.zoomName(viewer.zoom)
                enabled: panel.ready
                onPressed: menus.show(this, 0, height, panel.zooms.map(z => ({
                    text: panel.zoomName(z), checked: viewer.zoom === z,
                    action: () => viewer.zoom = z})))
            }
            EditFps {
                objectName: "programFps"
                anchors.verticalCenter: parent.verticalCenter
                visible: panel.ready
                screen: viewer
                source: panel.ready ? Edit.fps : 0
                rate: Edit.rate
            }
            Text {
                objectName: "timelineLength"
                anchors.verticalCenter: parent.verticalCenter
                visible: head.width > 330
                // The marked part when there is one, or all of it.
                text: panel.ready
                      ? Edit.durationCode((panel.outPoint >= 0 ? panel.outPoint : panel.total)
                                          - Math.max(0, panel.inPoint)) : ""
                font.pixelSize: 11
                font.features: ({"tnum": 1})
                color: Theme.c.text
            }
        }
        EditDrop {
            objectName: "viewerTimeline"
            anchors.centerIn: parent
            width: Math.min(implicitWidth, head.width - 2 * Math.max(headLeft.width, clock.width + full.width) - 40)
            visible: panel.ready
            color: Theme.c.accent
            text: panel.doc.name || ""
            onPressed: menus.show(this, 0, height, Edit.timelines.map(t => ({
                text: t.name, checked: t.open === true,
                action: () => Edit.openTimeline(t.id)})))
        }
        Text {
            id: clock
            objectName: "programTimecode"
            anchors { right: full.left; rightMargin: 6; verticalCenter: parent.verticalCenter }
            text: panel.ready ? Edit.position : ""
            font.pixelSize: 11
            font.features: ({"tnum": 1})
            color: Theme.c.text
        }
        EditButton {
            id: full
            objectName: "viewerFullScreen"
            anchors { right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }
            icon: "full-screen"; iconSize: 14
            tip: qsTr("Full screen viewer"); action: "full-screen"
            enabled: panel.ready
            onClicked: Edit.perform("full-screen")
        }
    }

    // ---- the picture ----
    Rectangle {
        id: stage

        anchors { left: parent.left; right: parent.right; top: head.bottom; bottom: scrub.top }
        color: Theme.c.window
        clip: true

        EditViewer {
            id: viewer
            objectName: "programViewer"
            anchors.fill: parent
            visible: panel.ready && !panel.fullScreen
        }

        // Click for play and stop, drag to look round a picture bigger than the viewer.
        MouseArea {
            id: hand

            property point from
            property point pan0
            property bool moved: false

            anchors.fill: parent
            enabled: panel.ready
            onPressed: event => {
                Workspace.focusPanel("edit-program");
                hand.from = Qt.point(event.x, event.y);
                hand.pan0 = viewer.pan;
                hand.moved = false;
            }
            onPositionChanged: event => {
                if (!hand.pressed || viewer.zoom === 0)
                    return;
                hand.moved = true;
                viewer.pan = Qt.point(hand.pan0.x + event.x - hand.from.x,
                                      hand.pan0.y + event.y - hand.from.y);
            }
            onDoubleClicked: viewer.zoom = 0
            onWheel: wheel => {
                const at = panel.zooms.indexOf(viewer.zoom);
                if (wheel.modifiers & Qt.ControlModifier)
                    viewer.zoom = panel.zooms[Math.max(0, Math.min(panel.zooms.length - 1,
                        (at < 0 ? 0 : at) + (wheel.angleDelta.y > 0 ? 1 : -1)))];
                else
                    Edit.step(wheel.angleDelta.y > 0 ? -1 : 1);
            }
        }

        Loader {
            anchors.fill: parent
            active: panel.overlay !== "" && panel.ready && !Edit.playing
                    && !!Edit.inspector.hasVideo && Edit.inspector.underPlayhead === true
            sourceComponent: EditTransformBox {
                picture: viewer.pictureRect
                factor: viewer.shownScale
                clip: Edit.inspector
                mode: panel.overlay
            }
        }

        Text {
            anchors.centerIn: parent
            visible: !panel.ready
            text: qsTr("No timeline open")
            font.pixelSize: 11
            color: Theme.c.textMuted
        }
    }

    EditScrub {
        id: scrub
        anchors { left: parent.left; right: parent.right; bottom: deck.top
                  leftMargin: 10; rightMargin: 10 }
        handleName: "programPlayhead"
        total: panel.total
        position: Edit.playhead
        inPoint: panel.inPoint
        outPoint: panel.outPoint
        markers: panel.ready ? (panel.doc.markers || []).map(
            m => ({at: m.at, color: menus.css(m.color)})) : []
        onScrubbed: to => Edit.setPlayhead(Math.round(to))
    }

    EditTransport {
        id: deck

        objectName: "programTransport"
        anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
        enabled: panel.ready
        rate: Edit.rate
        looping: Edit.looping
        onPressed: verb => { Workspace.focusPanel("edit-program"); panel.transport(verb); }

        EditButton {
            objectName: "viewerOverlay"
            icon: "transform"; iconSize: 14; drop: true
            tip: qsTr("Transform or crop in the viewer")
            active: panel.overlay !== ""; activeColor: Theme.c.accent
            onClicked: panel.overlay = panel.overlay === "" ? "transform" : ""
            onMenu: menus.show(this, 0, 0, [
                {text: qsTr("Off"), checked: panel.overlay === "", action: () => panel.overlay = ""},
                {text: qsTr("Transform"), checked: panel.overlay === "transform",
                 action: () => panel.overlay = "transform"},
                {text: qsTr("Crop"), checked: panel.overlay === "crop",
                 action: () => panel.overlay = "crop"}])
        }
        EditButton {
            visible: deck.width > 420
            icon: "previous-edit"; iconSize: 12; tip: qsTr("Previous edit"); action: "previous-edit"
            onClicked: Edit.perform("previous-edit")
        }
        EditButton {
            visible: deck.width > 420
            icon: "next-edit"; iconSize: 12; tip: qsTr("Next edit"); action: "next-edit"
            onClicked: Edit.perform("next-edit")
        }
        trailing: [
            EditButton {
                visible: deck.width > 330
                icon: "match-frame"; iconSize: 14; tip: qsTr("Match frame"); action: "match-frame"
                onClicked: Edit.perform("match-frame")
            },
            EditButton {
                objectName: "programMarkIn"
                icon: "mark-in"; iconSize: 14; tip: qsTr("Mark in"); action: "mark-in"
                active: panel.inPoint >= 0
                onClicked: Edit.setInPoint()
            },
            EditButton {
                objectName: "programMarkOut"
                icon: "mark-out"; iconSize: 14; tip: qsTr("Mark out"); action: "mark-out"
                active: panel.outPoint >= 0
                onClicked: Edit.setOutPoint()
            }
        ]
    }

    // ---- the whole screen ----
    Loader {
        active: panel.fullScreen
        // Over the page in the page's own window. A window of its own leaves this one covered, and
        // a desktop gives a covered window no frames: everything then waits a tenth of a second
        // for each one it draws.
        sourceComponent: Rectangle {
            id: big

            property var page: null
            property int was: Window.Windowed
            property Item had: null

            objectName: "fullScreenViewer"
            parent: panel.Window.contentItem
            anchors.fill: parent
            z: 1000
            color: "black"
            Component.onCompleted: {
                big.page = panel.Window.window;
                big.was = big.page.visibility;
                big.had = big.page.activeFocusItem;
                big.page.visibility = Window.FullScreen;
                big.forceActiveFocus();
            }
            Component.onDestruction: {
                if (big.page)
                    big.page.visibility = big.was;
                if (big.had)
                    big.had.forceActiveFocus();
            }
            // Only this one. The page's own shortcuts answer every other key.
            Keys.onEscapePressed: panel.fullScreen = false
            MouseArea {
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.AllButtons
                onDoubleClicked: panel.fullScreen = false
                onWheel: wheel => wheel.accepted = true
            }
            EditViewer { anchors.fill: parent }
        }
    }
}
