// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The project's graphics, the templates to start one from, and the ways out of here.
Item {
    id: panel

    component Heading: Rectangle {
        property alias text: title.text
        width: panel.width
        height: 22
        color: Theme.c.panelHeader
        Text {
            id: title
            anchors.left: parent.left
            anchors.leftMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            font.pixelSize: 10
            color: Theme.c.textMuted
        }
    }

    component Wide: DialogButton {
        x: 10
        width: panel.width - 20
    }

    component Entry: Item {
        id: entry
        property alias text: label.text
        property bool open: false
        signal clicked
        width: panel.width
        height: 22
        Rectangle {
            anchors.fill: parent
            color: entry.open ? Theme.c.accent
                 : mouse.containsMouse ? Theme.c.panelHeaderActive : "transparent"
            opacity: entry.open ? 0.22 : 1.0
        }
        Text {
            id: label
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.right: parent.right
            anchors.rightMargin: 60
            anchors.verticalCenter: parent.verticalCenter
            font.pixelSize: 11
            font.weight: entry.open ? Font.DemiBold : Font.Normal
            color: Theme.c.text
            elide: Text.ElideRight
        }
        MouseArea {
            id: mouse
            anchors.fill: parent
            hoverEnabled: true
            onClicked: entry.clicked()
        }
    }

    Flickable {
        anchors.fill: parent
        contentHeight: content.height + 12
        clip: true
        interactive: false
        boundsBehavior: Flickable.StopAtBounds
        NoDragScroll {}

        Column {
            id: content
            width: parent.width

            Heading {
                text: qsTr("In this project")
                ToolButton {
                    anchors.right: parent.right
                    anchors.rightMargin: 4
                    anchors.verticalCenter: parent.verticalCenter
                    label: "+"
                    tip: qsTr("New, empty graphic")
                    onClicked: Graphics.createGraphic(
                        qsTr("Graphic %1").arg(Graphics.graphics.length + 1))
                }
            }
            Repeater {
                model: Graphics.graphics
                delegate: Entry {
                    id: row
                    required property var modelData
                    text: row.modelData.name
                    open: row.modelData.open
                    onClicked: Graphics.openGraphic(row.modelData.id)
                    ToolButton {
                        readonly property bool possible: Graphics.hasGraphic && !row.modelData.open &&
                            Graphics.compositionChoices().some(g => g.id === row.modelData.id)
                        visible: possible
                        anchors.right: parent.right
                        anchors.rightMargin: 4
                        anchors.verticalCenter: parent.verticalCenter
                        label: "◈"
                        tip: qsTr("Play this inside the open graphic")
                        onClicked: Graphics.addComposition(row.modelData.id)
                    }
                }
            }

            Item { width: 1; height: 8 }

            Column {
                width: parent.width
                spacing: 6
                visible: Graphics.hasGraphic

                Wide {
                    objectName: "graphicsAddToScene"
                    text: qsTr("Add to the current scene")
                    primary: true
                    onClicked: {
                        Graphics.save();
                        OnAir.addToScene(Graphics.graphic.id);
                    }
                }
                Wide {
                    text: Graphics.dirty ? qsTr("Save graphic •") : qsTr("Save graphic")
                    enabled: Graphics.dirty
                    onClicked: Graphics.save()
                }
                Text {
                    x: 10
                    width: panel.width - 20
                    wrapMode: Text.WordWrap
                    text: qsTr("Saving puts the new version on air the next time it is off.")
                    font.pixelSize: 10
                    color: Theme.c.textMuted
                }
                Row {
                    x: 10
                    spacing: 6
                    DialogButton {
                        text: qsTr("Duplicate")
                        minimumWidth: 60
                        onClicked: Graphics.duplicateGraphic()
                    }
                    DialogButton {
                        text: qsTr("Remove")
                        minimumWidth: 60
                        onClicked: Graphics.removeGraphic()
                    }
                }
            }

            Item { width: 1; height: 10 }
            Heading { text: qsTr("Start from a template") }
            Repeater {
                model: Graphics.templates
                delegate: Entry {
                    id: choice
                    required property var modelData
                    text: choice.modelData.name
                    onClicked: Graphics.createFromTemplate(choice.modelData.id)
                    ToolButton {
                        visible: choice.modelData.mine
                        anchors.right: parent.right
                        anchors.rightMargin: 4
                        anchors.verticalCenter: parent.verticalCenter
                        label: "✕"
                        tip: qsTr("Move this template to the trash")
                        onClicked: Graphics.removeTemplate(choice.modelData.id)
                    }
                }
            }
            Item { width: 1; height: 6 }
            Wide {
                visible: Graphics.hasGraphic
                text: qsTr("Save the open graphic as a template")
                onClicked: Graphics.saveAsTemplate()
            }

            Item { width: 1; height: 10 }
            Heading { text: qsTr("Export for other systems"); visible: Graphics.hasGraphic }
            Item { width: 1; height: 6 }
            Column {
                width: parent.width
                spacing: 6
                visible: Graphics.hasGraphic
                Repeater {
                    model: [["html", qsTr("Web page (OBS, vMix, a browser)")], ["ograf", "OGraf"],
                            ["casparcg", "CasparCG"], ["spx", "SPX"]]
                    delegate: Wide {
                        required property var modelData
                        text: modelData[1]
                        onClicked: Graphics.exportAs(modelData[0])
                    }
                }
                Text {
                    x: 10
                    width: panel.width - 20
                    wrapMode: Text.WordWrap
                    text: qsTr("Written into the project's Exports folder with its pictures and fonts inside.")
                    font.pixelSize: 10
                    color: Theme.c.textMuted
                }
            }
        }
    }
}
