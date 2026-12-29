// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Window
import QtMultimedia
import MunkiCast

/// The Source viewer: a file being looked at before any of it is used.
///
/// Distinct from the Program viewer, which shows the sequence. This one shows one file, with
/// its own playhead and its own in and out marks, and nothing done here touches the document
/// until the marked range is inserted. That separation is what three-point editing is: decide
/// which part of the file you want here, decide where it goes there.
Item {
    id: panel

    /// Which panel this is, for the page that has it.
    property string panelId: "edit-source"

    readonly property var src: Edit.source
    readonly property bool hasSource: !!panel.src.path
    readonly property real seconds: panel.src.seconds || 0

    /// Where the viewer's own playhead sits, in seconds into the file. Not the sequence's.
    /// Follows the player always -- playing, shuttling or parked -- except while the scrub bar
    /// is held, where the hand is the authority and the player catches up.
    property real position: 0

    /// The file now in the player. Compared by path rather than on every `src` change,
    /// because marking in or out changes `src` too and must not reload the file.
    property string loadedPath: ""
    property string pendingAddress: ""
    property real startAt: 0
    readonly property bool still: panel.src.kind === "still"

    /// Which halves a drag out of the picture carries. Both, until told otherwise.
    property bool dragVideo: true
    /// 0 fits the picture to the viewer.
    property real zoom: 0
    property bool dragAudio: true

    onSrcChanged: panel.load()
    // Built again on every return to the tab: the file is still open in Edit, and the
    // fresh player has to be given it.
    Component.onCompleted: panel.load()

    // Defer QMediaPlayer::setSource briefly so stepping or rating through clips never stalls
    // the UI thread opening intermediate files that are left behind immediately.
    Timer {
        id: loadTimer
        interval: 45
        repeat: false
        onTriggered: panel.commitLoad()
    }

    function commitLoad() {
        loadTimer.stop();
        const address = panel.pendingAddress;
        const again = address === String(player.source) && address !== "";
        player.stop();
        player.source = address;
        if (again)
            Qt.callLater(() => { player.pause(); panel.seekTo(panel.startAt); });
    }

    function load() {
        const path = panel.src.path || "";
        const key = panel.src.key || "";
        const address = !path || panel.still ? "" : String(Media.playUrl(path));
        if (key === panel.loadedPath && address === panel.pendingAddress)
            return;
        // A part of a file is opened at its beginning, and a small copy where the big one was.
        panel.startAt = key === panel.loadedPath ? panel.position
                                                 : (panel.src.inSeconds || 0);
        panel.loadedPath = key;
        panel.pendingAddress = address;
        shuttle.stop();
        panel.position = 0;
        if (address === "") {
            panel.commitLoad();
        } else {
            loadTimer.restart();
        }
    }

    function frameOf(secs) {
        const frames = panel.src.frames || 0;
        if (!(panel.seconds > 0) || frames <= 0)
            return 0;
        return Math.round(secs / panel.seconds * frames);
    }

    /// A jump that keeps whatever is running running, from the new place.
    function seekTo(secs) {
        panel.position = Math.max(0, Math.min(secs, panel.seconds));
        shuttle.seek(panel.position * 1000);
    }

    Shuttle {
        id: shuttle
        objectName: "sourceShuttle"
        player: player
        output: output
    }

    // The page's keys come through `Edit`, which knows which viewer they are for.
    Connections {
        target: Edit

        function onSourceRequested(what) {
            if (!panel.hasSource)
                return;
            if (loadTimer.running)
                panel.commitLoad();
            if (what === "reverse")
                shuttle.reverse();
            else if (what === "stop")
                shuttle.stop();
            else if (what === "forward")
                shuttle.forward();
            else if (what === "toggle")
                shuttle.toggle();
            else {
                shuttle.stop();
                const fps = panel.src.fps || 30;
                if (what.startsWith("step:"))
                    panel.seekTo(panel.position + Number(what.slice(5)) / fps);
                else if (what.startsWith("seek:"))
                    panel.seekTo(Number(what.slice(5)) / fps);
                else if (what === "go-in")
                    panel.seekTo((panel.src.in || 0) / fps);
                else if (what === "go-out")
                    panel.seekTo((panel.src.out || 0) / fps);
                else
                    panel.seekTo(what === "end" ? panel.seconds : 0);
            }
        }
    }
    onPositionChanged: Edit.sourcePosition = panel.frameOf(panel.position)

    Rectangle {
        anchors.fill: parent
        color: Theme.c.window
    }

    // A clip dragged out of the Media Pool lands here, which is how one is auditioned
    // before any of it is used.
    DropArea {
        objectName: "sourceDrop"
        anchors.fill: parent
        keys: ["text/uri-list"]
        // The panel a clip is being carried into is the one being worked in: focused the
        // moment the drag crosses its edge, so its border says where the drop will go and
        // J-K-L land here once it has.
        onEntered: Workspace.focusPanel(panel.panelId)

        onDropped: (drop) => {
            // From the pool the drag is internal, and the file is on the ghost that carried
            // it; from outside the application it is only in the data.
            const carried = drop.source && drop.source.path ? drop.source.path : "";
            const uri = carried ? "" : drop.getDataAsString("text/uri-list");
            if (carried)
                Edit.openSource(carried);
            else if (uri.startsWith("file://"))
                Edit.openSource(Media.localPaths(drop.urls)[0] || "");
            drop.accept();
        }

        Rectangle {
            anchors.fill: parent
            visible: parent.containsDrag
            color: "transparent"
            border.width: 2
            border.color: Theme.c.accent
            opacity: 0.8
        }
    }

    MediaPlayer {
        id: player

        videoOutput: output
        audioOutput: AudioOutput {
            id: speaker
            readonly property string wanted: Preferences.values.editSpeaker
            Binding on device {
                when: speaker.wanted !== ""
                value: Edit.speaker(speaker.wanted)
            }
            volume: Edit.monitorVolume
            muted: Edit.monitorMuted
        }
        onPositionChanged: {
            if (!scrub.pressed)
                panel.position = player.position / 1000;
        }
        // A freshly set source draws nothing until it is played: the old picture stayed up and
        // a new clip looked like no clip. Pausing a loaded file decodes and shows its first
        // frame, which is the refresh that says the drop took.
        onMediaStatusChanged: {
            if (player.mediaStatus === MediaPlayer.LoadedMedia
                    && player.playbackState === MediaPlayer.StoppedState) {
                player.pause();
                panel.seekTo(panel.startAt);
            }
        }
    }

    /// Dragging out of the picture is how a marked range reaches the timeline. The three
    /// buttons below pick which halves go; dragging the picture itself takes both, which is
    /// what an editor means by dragging a shot.
    Item {
        id: dragOut

        objectName: "sourceDragOut"

        // Sized, not anchored: an anchored item cannot be moved, and a drag is the item
        // moving. At rest it sits exactly over `output`, and goes back there on release.
        x: output.x
        y: output.y
        width: output.width
        height: output.height
        z: 5
        visible: panel.hasSource

        Drag.active: dragMouse.drag.active
        // Where the press was, inside the picture. The drop lands at the hot spot, so it
        // has to be the point under the pointer; at the item's corner a press in the
        // middle of the picture dropped half a viewer up and left of the cursor -- usually
        // off the timeline altogether, so letting go did nothing.
        property point grabbed: Qt.point(0, 0)
        Drag.hotSpot.x: dragOut.grabbed.x
        Drag.hotSpot.y: dragOut.grabbed.y
        // DropArea matches these, not the mime formats, for an internal drag.
        Drag.keys: ["application/x-munkicast-source"]
        Drag.mimeData: ({"application/x-munkicast-source": panel.src.path})
        Drag.dragType: Drag.Internal
        Drag.onActiveChanged: {
            Edit.setDragCursor(dragOut.Drag.active);
            if (dragOut.Drag.active)
                outline.home = output.mapToItem(outline.parent, output.contentRect.x,
                                                output.contentRect.y);
        }

        MouseArea {
            id: dragMouse

            anchors.fill: parent
            drag.target: dragOut
            // A click still scrubs nothing and a drag still starts: the threshold keeps a
            // careless press from becoming an edit.
            drag.threshold: 8
            // Not smoothed: smoothing holds the item back by the threshold so it does not jump,
            // which left the drop point that far behind the pointer -- in the ruler when the
            // pointer was on the top track, so the drop found no track.
            drag.smoothed: false
            onPressed: (mouse) => {
                Workspace.focusPanel(panel.panelId);
                panel.forceActiveFocus();
                dragOut.grabbed = Qt.point(mouse.x, mouse.y);
                Edit.beginSourceDrag(panel.dragVideo, panel.dragAudio);
            }
            onReleased: {
                if (dragOut.Drag.active)
                    dragOut.Drag.drop();
                else
                    Edit.cancelSourceDrag();
                dragOut.x = Qt.binding(() => output.x);
                dragOut.y = Qt.binding(() => output.y);
            }
        }
    }

    // What is being carried: the picture's outline, following the pointer until it lets go.
    // On the window, not in the panel: the panel frame clips, and the outline vanished at
    // its edge -- exactly where it starts to matter.
    Rectangle {
        id: outline
        objectName: "sourceDragOutline"
        parent: panel.Window.contentItem
        z: 95
        visible: dragOut.Drag.active
        /// Where the picture sits on the window, taken when the drag starts. The drag only
        /// moves `dragOut`, so its offset from rest is all the outline has to add.
        property point home: Qt.point(0, 0)
        x: home.x + dragOut.x - output.x
        y: home.y + dragOut.y - output.y
        width: output.contentRect.width
        height: output.contentRect.height
        color: "transparent"
        border.width: 2
        border.color: Theme.c.accent
    }

    EditMenus { id: menus; home: panel }

    // ---- the line over the picture ----
    //
    // Which file this is belongs here: the picture alone cannot say when two takes look alike.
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
                text: panel.zoom === 0 ? qsTr("Fit") : Math.round(panel.zoom * 100) + "%"
                enabled: panel.hasSource
                onPressed: menus.show(this, 0, height, [0, 0.5, 1, 2].map(z => ({
                    text: z === 0 ? qsTr("Fit") : Math.round(z * 100) + "%",
                    checked: panel.zoom === z, action: () => panel.zoom = z})))
            }
            EditFps {
                objectName: "sourceFps"
                anchors.verticalCenter: parent.verticalCenter
                visible: panel.hasSource && !panel.still && (panel.src.fps || 0) > 0
                sink: output.videoSink
                source: panel.src.fps || 0
                rate: shuttle.rate
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                visible: panel.hasSource && head.width > 330
                text: Edit.durationCode((panel.src.out || 0) - (panel.src.in || 0))
                font.pixelSize: 11
                font.features: ({"tnum": 1})
                color: Theme.c.text
            }
        }
        Text {
            id: fileName

            objectName: "sourceName"
            anchors.centerIn: parent
            width: Math.min(implicitWidth,
                            head.width - 2 * Math.max(headLeft.width, clock.width) - 40)
            visible: panel.hasSource
            text: panel.src.name || ""
            font.pixelSize: 11
            color: Theme.c.text
            elide: Text.ElideMiddle
        }
        Text {
            id: clock

            objectName: "sourceTimecode"
            anchors { right: parent.right; rightMargin: 10; verticalCenter: parent.verticalCenter }
            text: panel.hasSource ? Edit.durationCode(panel.frameOf(panel.position)) : ""
            font.pixelSize: 11
            font.features: ({"tnum": 1})
            color: Theme.c.text
        }
    }

    Rectangle {
        anchors { left: parent.left; right: parent.right; top: head.bottom; bottom: scrub.top }
        color: Theme.c.window
    }

    VideoOutput {
        id: output
        objectName: "sourceOutput"

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: head.bottom
        anchors.bottom: scrub.top
        fillMode: VideoOutput.PreserveAspectFit
        scale: {
            if (panel.zoom === 0 || output.sourceRect.width <= 0 || output.contentRect.width <= 0)
                return 1;
            return panel.zoom * output.sourceRect.width
                   / (output.contentRect.width * Screen.devicePixelRatio);
        }
        visible: panel.hasSource
    }

    Text {
        anchors.centerIn: output
        visible: !panel.hasSource
        text: qsTr("Double-click a clip in the Media Pool to open it here")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    EditScrub {
        id: scrub

        objectName: "sourceScrub"
        anchors { left: parent.left; right: parent.right; bottom: transport.top
                  leftMargin: 10; rightMargin: 10 }
        handleName: "sourcePlayhead"
        total: panel.hasSource ? panel.seconds : 0
        position: panel.position
        readonly property real each: panel.src.frames > 0 ? panel.seconds / panel.src.frames : 0
        inPoint: (panel.src.in || 0) > 0 ? panel.src.in * scrub.each : -1
        outPoint: panel.hasSource && panel.src.out < panel.src.frames
                  ? panel.src.out * scrub.each : -1
        onScrubbed: to => panel.seekTo(to)
    }

    EditTransport {
        id: transport

        objectName: "sourceTransport"
        anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
        enabled: panel.hasSource
        rate: shuttle.rate
        canLoop: false
        onPressed: verb => {
            Workspace.focusPanel(panel.panelId);
            panel.forceActiveFocus();
            if (verb === "first") { shuttle.stop(); panel.seekTo(0); }
            else if (verb === "last") { shuttle.stop(); panel.seekTo(panel.seconds); }
            else if (verb === "stop") shuttle.stop();
            else if (verb === "play") shuttle.toggle();
            else if (verb === "reverse") shuttle.reverse();
        }

        // Which halves a drag out of the picture carries. A mode rather than a gesture: laying
        // picture over a soundtrack that is already there is an ordinary edit, and the choice
        // has to survive the press that starts the drag.
        EditButton {
            objectName: "sourceVideoOnly"
            icon: "picture"; iconSize: 14
            tip: qsTr("Drag only the video")
            active: panel.dragVideo && !panel.dragAudio; activeColor: Theme.c.accent
            onClicked: {
                const only = panel.dragVideo && !panel.dragAudio;
                panel.dragVideo = true;
                panel.dragAudio = only;
            }
        }
        EditButton {
            objectName: "sourceAudioOnly"
            icon: "note"; iconSize: 14
            tip: qsTr("Drag only the sound")
            active: panel.dragAudio && !panel.dragVideo; activeColor: Theme.c.accent
            onClicked: {
                const only = panel.dragAudio && !panel.dragVideo;
                panel.dragAudio = true;
                panel.dragVideo = only;
            }
        }
        trailing: [
            EditButton {
                visible: transport.width > 330
                icon: "match-frame"; iconSize: 14; tip: qsTr("Match frame"); action: "match-frame"
                onClicked: Edit.perform("match-frame")
            },
            EditButton {
                objectName: "sourceMarkIn"
                icon: "mark-in"; iconSize: 14; tip: qsTr("Mark in"); action: "mark-in"
                active: scrub.inPoint >= 0
                onClicked: Edit.setSourceIn(panel.frameOf(panel.position))
            },
            EditButton {
                objectName: "sourceMarkOut"
                icon: "mark-out"; iconSize: 14; tip: qsTr("Mark out"); action: "mark-out"
                active: scrub.outPoint >= 0
                onClicked: Edit.setSourceOut(panel.frameOf(panel.position))
            }
        ]
    }
}
