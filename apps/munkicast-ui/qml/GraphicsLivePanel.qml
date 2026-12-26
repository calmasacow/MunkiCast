// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// Every graphic in the show: what it says, and Play, Update and Stop.
Item {
    id: panel
    objectName: "graphicsLivePanel"

    Text {
        anchors.centerIn: parent
        width: parent.width - 24
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.WordWrap
        visible: list.count === 0
        text: qsTr("No graphics in this show. Open one on the Graphics tab and add it to a scene.")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    ListView {
        id: list

        // Rows by position: typing changes the values, and rows made again for every letter
        // would take the cursor out of the field being typed in.
        model: OnAir.graphics.length
        anchors.fill: parent
        anchors.bottomMargin: clear.visible ? clear.height + 12 : 0
        anchors.margins: 8
        spacing: 8
        clip: true
        interactive: false
        boundsBehavior: Flickable.StopAtBounds

        NoDragScroll {}

        delegate: Rectangle {
            id: card

            required property int index
            readonly property var graphic: OnAir.graphics[card.index] ??
                ({ id: "", name: "", fields: [], onAir: false, pending: false, found: true })

            width: ListView.view.width
            height: body.height + 16
            radius: 3
            color: Theme.c.panelHeader
            border.width: 1
            border.color: card.graphic.onAir ? Theme.c.error : Theme.c.border

            Column {
                id: body
                x: 8
                y: 8
                width: parent.width - 16
                spacing: 5

                Item {
                    width: parent.width
                    height: 20
                    Text {
                        anchors.left: parent.left
                        anchors.right: state.left
                        anchors.rightMargin: 6
                        anchors.verticalCenter: parent.verticalCenter
                        text: card.graphic.name
                        font.pixelSize: 12
                        font.weight: Font.DemiBold
                        color: Theme.c.text
                        elide: Text.ElideRight
                    }
                    Text {
                        id: state
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: !card.graphic.found ? qsTr("no graphic chosen")
                            : card.graphic.onAir ? qsTr("PLAYING")
                            : card.graphic.auto ? qsTr("plays with its scene") : qsTr("off")
                        font.pixelSize: 9
                        color: card.graphic.onAir ? Theme.c.error : Theme.c.textMuted
                    }
                }

                Repeater {
                    model: card.graphic.fields.length
                    delegate: GraphicsFieldRow {
                        required property int index
                        width: body.width
                        field: card.graphic.fields[index] ??
                               ({ key: "", label: "", type: "text", options: [], value: "" })
                        value: field.value
                        onCommitted: newValue => OnAir.setField(card.graphic.id, field.key, newValue)
                    }
                }

                Row {
                    spacing: 6
                    DialogButton {
                        objectName: "graphicsLivePlay"
                        text: card.graphic.onAir ? qsTr("Play again") : qsTr("Play")
                        minimumWidth: 64
                        primary: !card.graphic.onAir
                        enabled: card.graphic.found
                        onClicked: OnAir.play(card.graphic.id)
                    }
                    DialogButton {
                        text: card.graphic.pending ? qsTr("Update •") : qsTr("Update")
                        minimumWidth: 64
                        primary: card.graphic.pending && card.graphic.onAir
                        enabled: card.graphic.pending
                        onClicked: OnAir.update(card.graphic.id)
                    }
                    DialogButton {
                        text: qsTr("Stop")
                        minimumWidth: 56
                        enabled: card.graphic.onAir || card.graphic.auto === true
                        onClicked: OnAir.stop(card.graphic.id)
                    }
                }
            }
        }
    }

    DialogButton {
        id: clear
        visible: list.count > 0
        anchors.left: parent.left
        anchors.bottom: parent.bottom
        anchors.margins: 8
        text: qsTr("Clear all graphics now")
        onClicked: OnAir.clearAll()
    }
}
