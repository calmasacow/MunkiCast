// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The Mixer: a strip for each audio track, and the main output.
///
/// Separate from the show's Audio Mixer panel, which meters buses going to air. This one is
/// the timeline's, and its levels are kept in the timeline -- a cut carries its own balance to
/// whatever machine opens it.
Item {
    id: panel

    readonly property var levels: Edit.levels
    readonly property bool ready: Edit.hasTimeline
    readonly property real stripWidth: Math.max(46, Math.min(58,
        (panel.width - 1) / Math.max(1, panel.levels.length + 1)))

    /// How far up a strip a level is. Even in decibels down to -20 and tighter below: the top
    /// of the range is where mixing is done.
    function share(db) {
        const marks = [[-100, 0], [-60, 0.06], [-40, 0.2], [-20, 0.45], [-10, 0.63], [0, 0.84], [10, 1]];
        if (db <= marks[0][0])
            return 0;
        for (let i = 1; i < marks.length; ++i)
            if (db <= marks[i][0]) {
                const a = marks[i - 1], b = marks[i];
                return a[1] + (b[1] - a[1]) * (db - a[0]) / (b[0] - a[0]);
            }
        return 1;
    }
    /// The same backwards, for a fader to land under the pointer.
    function level(share) {
        const marks = [[-100, 0], [-60, 0.06], [-40, 0.2], [-20, 0.45], [-10, 0.63], [0, 0.84], [10, 1]];
        for (let i = 1; i < marks.length; ++i)
            if (share <= marks[i][1]) {
                const a = marks[i - 1], b = marks[i];
                return a[0] + (b[0] - a[0]) * (share - a[1]) / (b[1] - a[1]);
            }
        return 10;
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.panelBackground
    }
    MouseArea {
        anchors.fill: parent
        onPressed: event => { Workspace.focusPanel("edit-audio"); event.accepted = false; }
    }

    EditMenus { id: menus; home: panel }

    Text {
        anchors.centerIn: parent
        width: parent.width - 20
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.WordWrap
        visible: !panel.ready
        text: qsTr("No timeline open")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    /// One colour's worth of a meter bar.
    component Part: Rectangle {
        required property real level
        required property real from
        required property real to
        readonly property real upper: Math.min(panel.share(to), panel.share(level))
        width: 5
        y: parent.height * (1 - upper)
        height: Math.max(0, parent.height * (upper - panel.share(from)))
    }

    component Strip: Item {
        id: strip

        property string number: ""
        property string name: ""
        property bool main: false
        property real gain: 0
        property real pan: 0
        property real leftDb: -100
        property real rightDb: -100
        property real peak: -100
        property bool muted: false
        property bool solo: false
        property bool audible: true
        property color tint: Theme.c.accent

        signal gained(real db)
        signal panned(real pan)
        signal mutePressed
        signal soloPressed
        signal menuAsked(var item, real x, real y)

        width: panel.stripWidth

        Rectangle {
            anchors { right: parent.right; top: parent.top; bottom: parent.bottom }
            width: 1
            color: Theme.c.border
        }
        Column {
            id: head
            anchors { left: parent.left; right: parent.right; top: parent.top }

            Item {
                width: parent.width
                height: 24
                Rectangle {
                    anchors { left: parent.left; right: parent.right; top: parent.top; rightMargin: 1 }
                    height: 2
                    color: strip.main ? Theme.c.warning : Theme.c.good
                }
                Text {
                    anchors.centerIn: parent
                    text: strip.number
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    color: Theme.c.text
                }
                MouseArea {
                    anchors.fill: parent
                    acceptedButtons: Qt.RightButton
                    onClicked: event => strip.menuAsked(this, event.x, event.y)
                }
            }
            // Where it sits, left to right: a square with a spot in it.
            Rectangle {
                id: field
                objectName: "mixerPan"
                visible: !strip.main
                anchors.horizontalCenter: parent.horizontalCenter
                width: strip.width - 14
                height: 26
                radius: 2
                color: Theme.c.window
                Rectangle {
                    anchors { horizontalCenter: parent.horizontalCenter; top: parent.top; bottom: parent.bottom
                              topMargin: 4; bottomMargin: 4 }
                    width: 1
                    color: Theme.c.border
                }
                Rectangle {
                    x: (field.width - 6) * (strip.pan + 1) / 2
                    anchors.verticalCenter: parent.verticalCenter
                    width: 6; height: 6; radius: 3
                    color: Theme.c.accent
                }
                MouseArea {
                    id: panMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    preventStealing: true
                    function put(x) {
                        let to = Math.max(-1, Math.min(1, (x - 3) / (field.width - 6) * 2 - 1));
                        if (Math.abs(to) < 0.06) to = 0;
                        strip.panned(to);
                    }
                    onPressed: event => panMouse.put(event.x)
                    onPositionChanged: event => { if (panMouse.pressed) panMouse.put(event.x); }
                    onReleased: Edit.endGesture()
                    onDoubleClicked: { strip.panned(0); Edit.endGesture(); }
                }
                ToolTipText {
                    text: Math.abs(strip.pan) < 0.005 ? qsTr("Pan: center")
                        : (strip.pan < 0 ? qsTr("Pan: left %1") : qsTr("Pan: right %1"))
                          .arg(Math.round(Math.abs(strip.pan) * 100))
                    visible: panMouse.containsMouse
                    hoverArea: panMouse
                }
            }
            Item { visible: strip.main; width: 1; height: 26 }
            Text {
                width: parent.width
                height: 20
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                text: strip.name
                font.pixelSize: 10
                color: strip.audible ? Theme.c.text : Theme.c.textMuted
                elide: Text.ElideRight
            }
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                height: 20
                spacing: 3
                Repeater {
                    model: strip.main ? [] : ["S", "M"]
                    delegate: Rectangle {
                        id: key
                        required property string modelData
                        readonly property bool on: key.modelData === "S" ? strip.solo : strip.muted
                        objectName: "mixer" + key.modelData
                        width: 17; height: 15; radius: 2
                        color: key.on ? (key.modelData === "S" ? Theme.c.warning : Theme.c.error) : "transparent"
                        border.width: 1
                        border.color: key.on ? "transparent" : Theme.c.border
                        Text {
                            anchors.centerIn: parent
                            text: key.modelData
                            font.pixelSize: 9
                            color: key.on ? Theme.c.window : Theme.c.textMuted
                        }
                        MouseArea {
                            anchors.fill: parent
                            onClicked: key.modelData === "S" ? strip.soloPressed() : strip.mutePressed()
                        }
                    }
                }
            }
            EditNumber {
                objectName: "mixerGain"
                anchors.horizontalCenter: parent.horizontalCenter
                width: strip.width - 12
                value: strip.gain
                decimals: 1
                minimum: -100; maximum: 10
                pace: 0.1
                onMoved: v => strip.gained(v)
                onReleased: Edit.endGesture()
            }
        }

        Item {
            id: run
            anchors { left: parent.left; right: parent.right; top: head.bottom; bottom: parent.bottom
                      topMargin: 10; bottomMargin: 10 }

            Repeater {
                model: strip.width >= 50 ? [10, 0, -10, -20, -40] : []
                delegate: Text {
                    required property int modelData
                    x: strip.width / 2 - 8
                    width: 14
                    horizontalAlignment: Text.AlignHCenter
                    y: run.height * (1 - panel.share(modelData)) - height / 2
                    text: Math.abs(modelData)
                    font.pixelSize: 8
                    color: Theme.c.textMuted
                }
            }

            // The fader.
            Rectangle {
                id: slot
                x: 13
                width: 2
                height: parent.height
                color: Theme.c.window
            }
            Rectangle {
                objectName: "mixerFader"
                x: slot.x - 5
                y: run.height * (1 - panel.share(strip.gain)) - height / 2
                width: 12; height: 18; radius: 2
                color: grab.pressed ? Theme.c.accent : Theme.c.text
                Rectangle {
                    anchors { left: parent.left; right: parent.right; verticalCenter: parent.verticalCenter }
                    height: 2
                    color: Theme.c.window
                }
            }
            MouseArea {
                id: grab
                objectName: "mixerFaderArea"
                x: 2
                width: 24
                height: parent.height
                preventStealing: true
                property real off: 0
                onPressed: event => {
                    const cap = run.height * (1 - panel.share(strip.gain));
                    // Taken by the cap it does not jump; anywhere else it goes there.
                    grab.off = Math.abs(event.y - cap) < 10 ? event.y - cap : 0;
                    if (grab.off === 0)
                        strip.gained(panel.level(1 - event.y / run.height));
                }
                onPositionChanged: event => {
                    if (grab.pressed)
                        strip.gained(panel.level(Math.max(0, Math.min(1,
                            1 - (event.y - grab.off) / run.height))));
                }
                onReleased: Edit.endGesture()
                onDoubleClicked: { strip.gained(0); Edit.endGesture(); }
            }

            // The meter: two bars, green to -10, yellow to 0, red over.
            Row {
                anchors { right: parent.right; rightMargin: 7 }
                height: parent.height
                spacing: 1
                Repeater {
                    model: 2
                    delegate: Rectangle {
                        id: well
                        required property int index
                        readonly property real db: well.index === 0 ? strip.leftDb : strip.rightDb
                        width: 5
                        height: run.height
                        color: Theme.c.window

                        Part { level: well.db; from: -100; to: -10; color: Theme.c.good }
                        Part { level: well.db; from: -10; to: 0; color: Theme.c.warning }
                        Part { level: well.db; from: 0; to: 10; color: Theme.c.error }
                        Rectangle {
                            visible: strip.peak > -60
                            width: 5; height: 1
                            y: well.height * (1 - panel.share(strip.peak))
                            color: strip.peak > 0 ? Theme.c.error : Theme.c.text
                        }
                    }
                }
            }
        }
    }

    // Main stays put on the right; the tracks scroll beside it.
    Flickable {
        id: tracks
        anchors { left: parent.left; right: main.left; top: parent.top; bottom: parent.bottom }
        visible: panel.ready
        contentWidth: strips.width
        clip: true
        boundsBehavior: Flickable.StopAtBounds

        NoDragScroll {}

        Row {
            id: strips
            height: tracks.height

            Repeater {
                // By number, so that a meter moving does not build every strip again.
                model: panel.levels.length
                delegate: Strip {
                    id: one
                    required property int index
                    readonly property var lane: panel.levels[one.index] || ({})
                    objectName: "mixerStrip"
                    height: strips.height
                    number: "A" + (one.index + 1)
                    name: one.lane.name || ""
                    gain: one.lane.gain || 0
                    pan: one.lane.pan || 0
                    leftDb: one.lane.left ?? -100
                    rightDb: one.lane.right ?? -100
                    peak: one.lane.peak ?? -100
                    muted: !!one.lane.muted
                    solo: !!one.lane.solo
                    audible: one.lane.audible !== false
                    onGained: db => Edit.setTrackGain(one.lane.track, db)
                    onPanned: pan => Edit.setTrackPan(one.lane.track, pan)
                    onMutePressed: Edit.toggleTrack(one.lane.track, "muted")
                    onSoloPressed: Edit.toggleTrack(one.lane.track, "solo")
                    onMenuAsked: (item, x, y) => menus.show(item, x, y, [
                        {text: qsTr("Reset Level"), action: () => Edit.setTrackGain(one.lane.track, 0)},
                        {text: qsTr("Reset Pan"), action: () => Edit.setTrackPan(one.lane.track, 0)}])
                }
            }
        }
    }
    Strip {
        id: main
        objectName: "mixerMain"
        anchors { right: parent.right; top: parent.top; bottom: parent.bottom }
        visible: panel.ready
        main: true
        number: "M1"
        name: qsTr("Main 1")
        gain: Edit.masterGain
        leftDb: Edit.masterLevel.left
        rightDb: Edit.masterLevel.right
        peak: Edit.masterLevel.peak
        onGained: db => Edit.setMasterGain(db)
    }
}
