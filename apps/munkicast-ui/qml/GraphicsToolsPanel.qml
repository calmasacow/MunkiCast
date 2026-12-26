// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// What can be added to the stage, and below it how things on the stage line up.
///
/// Few kinds, not thirty. A broadcast template is boxes, text and the occasional logo; shape
/// tools beyond that are a drawing application's job, and an SVG brought in as a picture covers
/// the cases this cannot draw.
///
/// The panel stands beside the stage or lies along the top or bottom of it. It goes by its own
/// shape and not by where it is docked, so it is right wherever it is put.
Item {
    id: panel

    objectName: "graphicsTools"

    /// Wider than it is tall: the tools run in a row, and the divider stands between them.
    readonly property bool lying: panel.width > panel.height
    readonly property real length: panel.lying ? panel.width : panel.height

    /// Where the divider is while it is being dragged, or below zero.
    property real dragged: -1
    /// Neither section can be closed altogether: there would be nothing to say it was there.
    readonly property real least: Math.min(30, panel.length / 2)
    readonly property real cut: Math.round(Math.max(panel.least, Math.min(
        panel.length - panel.least,
        panel.dragged >= 0 ? panel.dragged : panel.length * Preferences.graphicsToolsSplit)))

    /// There is a selected layer that is free to move.
    readonly property bool movable: Graphics.frame.some(l => l.chosen && !l.locked)

    /// Space between two groups of buttons.
    component Gap: Item {
        width: panel.lying ? 8 : 1
        height: panel.lying ? 1 : 8
    }

    /// One side of the divider. Its buttons run along the panel, go into a second line when they
    /// run out of length and there is width for one, and scroll with the wheel when there is not.
    component Section: Flickable {
        id: section

        default property alias tools: flow.data
        /// How many buttons and gaps it holds.
        required property int buttons
        required property int gaps

        readonly property real along: panel.lying ? section.width : section.height
        readonly property real over: panel.lying ? section.height : section.width
        /// Everything end to end, and how many lines there is room for.
        readonly property real whole: section.buttons * (panel.lying ? 26 : 24) + section.gaps * 12
        readonly property int lines: Math.max(1, Math.floor(
            (section.over + 4) / (panel.lying ? 24 : 26)))
        readonly property real run: section.whole <= section.along - 8 ? section.along - 8
            : Math.max(section.along - 8, section.whole / section.lines + 26)

        // Whatever was scrolled to is somewhere else once the lines have been laid out again.
        onRunChanged: {
            section.contentX = 0;
            section.contentY = 0;
        }

        clip: true
        interactive: false
        boundsBehavior: Flickable.StopAtBounds
        contentWidth: panel.lying ? section.run + 8 : section.width
        contentHeight: panel.lying ? section.height : section.run + 8
        NoDragScroll {}

        Flow {
            id: flow

            flow: panel.lying ? Flow.LeftToRight : Flow.TopToBottom
            spacing: 4
            x: panel.lying ? 6 : Math.max(0, Math.round((section.width - flow.childrenRect.width) / 2))
            y: panel.lying ? Math.max(0, Math.round((section.height - flow.childrenRect.height) / 2)) : 6
            width: panel.lying ? section.run : section.width
            height: panel.lying ? section.height : section.run
        }
    }

    component AlignButton: ToolButton {
        id: align

        required property bool across
        required property int side
        /// What it does to a layer by itself, and to several.
        required property string alone
        required property string together

        objectName: "graphicsAlign"
        label: ""
        tip: Graphics.selectedLayers.length > 1 ? align.together : align.alone
        enabled: panel.movable
        onClicked: Graphics.alignSelectedLayers(align.across, align.side)

        AlignIcon {
            anchors.centerIn: parent
            across: align.across
            side: align.side
            color: Theme.c.text
            opacity: align.enabled ? 1 : 0.3
        }
    }

    Section {
        width: panel.lying ? panel.cut - 3 : panel.width
        height: panel.lying ? panel.height : panel.cut - 3
        enabled: !Graphics.rehearsing
        buttons: 8
        gaps: 2

        ToolButton {
            objectName: "graphicsFirstTool"
            label: "▭"
            tip: qsTr("Add a box")
            enabled: Graphics.hasGraphic
            onClicked: Graphics.addLayer("rect")
        }
        ToolButton {
            label: "◯"
            tip: qsTr("Add an ellipse")
            enabled: Graphics.hasGraphic
            onClicked: Graphics.addLayer("ellipse")
        }
        ToolButton {
            label: "T"
            tip: qsTr("Add text")
            enabled: Graphics.hasGraphic
            onClicked: Graphics.addLayer("text")
        }
        ToolButton {
            label: "▨"
            tip: qsTr("Add a picture")
            enabled: Graphics.hasGraphic
            onClicked: {
                const path = FileDialog.pick(qsTr("Choose a picture"), "", true);
                if (path !== "")
                    Graphics.addImage(path);
            }
        }
        Gap {}
        ToolButton {
            label: "⧉"
            tip: qsTr("Duplicate what is selected")
            enabled: Graphics.selectedLayer !== ""
            onClicked: Graphics.duplicateSelectedLayer()
        }
        ToolButton {
            label: "⌫"
            tip: qsTr("Remove what is selected")
            enabled: Graphics.selectedLayer !== ""
            onClicked: Graphics.removeSelectedLayer()
        }
        Gap {}
        ToolButton {
            label: "↶"
            tip: Graphics.canUndo ? qsTr("Undo in this graphic") : qsTr("Nothing to undo")
            enabled: Graphics.canUndo
            onClicked: Graphics.undo()
        }
        ToolButton {
            label: "↷"
            tip: Graphics.canRedo ? qsTr("Redo in this graphic") : qsTr("Nothing to redo")
            enabled: Graphics.canRedo
            onClicked: Graphics.redo()
        }
    }

    Section {
        x: panel.lying ? panel.cut + 4 : 0
        y: panel.lying ? 0 : panel.cut + 4
        width: panel.lying ? panel.width - x : panel.width
        height: panel.lying ? panel.height : panel.height - y
        enabled: !Graphics.rehearsing
        buttons: 7
        gaps: 2

        ToolButton {
            id: snap
            objectName: "graphicsSnap"
            label: ""
            tip: Preferences.snapGraphics
                 ? qsTr("Snapping is on. Hold Ctrl while dragging to move freely")
                 : qsTr("Snapping is off")
            active: Preferences.snapGraphics
            onClicked: Preferences.setSnapGraphics(!Preferences.snapGraphics)
            MagnetIcon {
                anchors.centerIn: parent
                color: snap.active ? Theme.c.window : Theme.c.text
            }
        }
        Gap {}
        AlignButton {
            across: true
            side: -1
            alone: qsTr("Align to the left edge of the graphic")
            together: qsTr("Line up the left edges")
        }
        AlignButton {
            across: true
            side: 0
            alone: qsTr("Centre from side to side in the graphic")
            together: qsTr("Line up the middles, side to side")
        }
        AlignButton {
            across: true
            side: 1
            alone: qsTr("Align to the right edge of the graphic")
            together: qsTr("Line up the right edges")
        }
        Gap {}
        AlignButton {
            across: false
            side: -1
            alone: qsTr("Align to the top edge of the graphic")
            together: qsTr("Line up the top edges")
        }
        AlignButton {
            across: false
            side: 0
            alone: qsTr("Centre from top to bottom in the graphic")
            together: qsTr("Line up the middles, top to bottom")
        }
        AlignButton {
            across: false
            side: 1
            alone: qsTr("Align to the bottom edge of the graphic")
            together: qsTr("Line up the bottom edges")
        }
    }

    MouseArea {
        id: divider

        objectName: "graphicsToolsDivider"

        /// Where on the divider it was taken hold of, so that it does not jump.
        property real grab: 0

        function finish() {
            if (panel.dragged >= 0)
                Preferences.setGraphicsToolsSplit(panel.cut / panel.length);
            panel.dragged = -1;
        }

        x: panel.lying ? panel.cut - 3 : 0
        y: panel.lying ? 0 : panel.cut - 3
        width: panel.lying ? 7 : panel.width
        height: panel.lying ? panel.height : 7
        hoverEnabled: true
        preventStealing: true
        cursorShape: panel.lying ? Qt.SplitHCursor : Qt.SplitVCursor

        onPressed: mouse => divider.grab = panel.lying ? mouse.x : mouse.y
        onPositionChanged: mouse => {
            if (!divider.pressed)
                return;
            // Against the panel: the divider itself moves with the drag.
            const at = divider.mapToItem(panel, mouse.x, mouse.y);
            panel.dragged = Math.max(0, (panel.lying ? at.x : at.y) - divider.grab + 3);
        }
        onReleased: divider.finish()
        onCanceled: divider.finish()

        Rectangle {
            anchors.centerIn: parent
            width: panel.lying ? 1 : parent.width
            height: panel.lying ? parent.height : 1
            color: divider.containsMouse || divider.pressed ? Theme.c.accent : Theme.c.divider
        }
        // Something to see that it can be taken hold of.
        Rectangle {
            anchors.centerIn: parent
            width: panel.lying ? 3 : 16
            height: panel.lying ? 16 : 3
            radius: 1
            color: divider.containsMouse || divider.pressed ? Theme.c.accent : Theme.c.textMuted
        }
    }
}
