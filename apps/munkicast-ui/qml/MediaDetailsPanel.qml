// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// What is known about a clip: what somebody says about it above, and what its file says below.
/// With several picked, what is typed goes to all of them.
Item {
    id: panel

    readonly property var item: Media.selectedItem
    readonly property var all: Media.picked
    readonly property bool some: (panel.all.count || 0) > 0
    readonly property bool many: (panel.all.count || 0) > 1

    Connections {
        target: Media
        enabled: panel.visible
        function onAsked(what) {
            if (what === "keywords" && panel.some)
                entry.forceActiveFocus();
        }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.panelBackground
    }
    MouseArea {
        anchors.fill: parent
        onPressed: { Workspace.focusPanel("media-details"); panel.forceActiveFocus(); }
    }
    Text {
        anchors.centerIn: parent
        visible: !panel.some
        text: qsTr("Select a clip to see its details")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    EditMenus { id: swatches; objectName: "detailSwatches" }

    Flickable {
        id: scroll
        anchors.fill: parent
        visible: panel.some
        clip: true
        interactive: false
        contentHeight: column.height + 20
        boundsBehavior: Flickable.StopAtBounds
        NoDragScroll {}

        Column {
            id: column
            x: 10
            y: 10
            width: scroll.width - 20
            spacing: 8

            Text {
                objectName: "detailName"
                width: parent.width
                text: panel.many ? qsTr("%1 clips").arg(panel.all.count) : panel.item.name || ""
                font.pixelSize: 13
                font.weight: Font.DemiBold
                color: Theme.c.text
                elide: Text.ElideMiddle
            }
            Row {
                spacing: 10
                Stars {
                    objectName: "detailStars"
                    anchors.verticalCenter: parent.verticalCenter
                    editable: true
                    size: 14
                    rating: Math.max(0, panel.all.rating || 0)
                    onRated: n => Media.rate(n)
                }
                EditButton {
                    objectName: "detailGood"
                    icon: "check"; iconSize: 14; label: qsTr("Good")
                    tip: qsTr("Good take"); action: "media.good"
                    active: panel.all.good === 1; activeColor: Theme.c.good
                    onClicked: Media.setGood(panel.all.good !== 1)
                }
                EditButton {
                    objectName: "detailReject"
                    icon: "close"; iconSize: 12; label: qsTr("Reject")
                    tip: qsTr("Not to be used"); action: "media.reject"
                    active: panel.all.rejected === 1; activeColor: Theme.c.error
                    onClicked: Media.setRejected(panel.all.rejected !== 1)
                }
            }
            Flow {
                width: parent.width
                spacing: 4
                Repeater {
                    model: [["", 0]].concat(swatches.clipColors)
                    delegate: Rectangle {
                        id: chip
                        required property var modelData
                        width: 14; height: 14; radius: 3
                        color: chip.modelData[1] === 0 ? "transparent" : swatches.css(chip.modelData[1])
                        border.width: panel.all.color === chip.modelData[1] ? 2 : 1
                        border.color: panel.all.color === chip.modelData[1] ? Theme.c.text : Theme.c.border
                        MouseArea {
                            id: chipMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            onClicked: Media.setColor(chip.modelData[1])
                        }
                        ToolTipText { text: chip.modelData[0] || qsTr("No colour"); visible: chipMouse.containsMouse; hoverArea: chipMouse }
                    }
                }
            }

            // ---- keywords ----
            Text {
                text: qsTr("Keywords")
                font.pixelSize: 11
                color: Theme.c.textMuted
            }
            Flow {
                width: parent.width
                spacing: 4
                readonly property var keywords: panel.all.keywords || []
                Repeater {
                    // Indexed by count so changing clips updates tags in place instead of
                    // tearing down and recreating every pill delegate.
                    model: parent.keywords.length
                    delegate: Rectangle {
                        id: tag
                        required property int index
                        readonly property var modelData: (panel.all.keywords || [])[tag.index] || ({word: "", all: true})
                        objectName: "keywordTag"
                        width: word.implicitWidth + 26
                        height: 18
                        radius: 9
                        color: Theme.c.panelHeaderActive
                        // Not on every clip picked: pressed, it is.
                        opacity: tag.modelData.all ? 1 : 0.55
                        Text {
                            id: word
                            anchors { left: parent.left; leftMargin: 8; verticalCenter: parent.verticalCenter }
                            text: tag.modelData.word
                            font.pixelSize: 11
                            color: Theme.c.text
                        }
                        MouseArea { anchors.fill: parent; onClicked: Media.addKeyword(tag.modelData.word) }
                        EditIcon {
                            anchors { right: parent.right; rightMargin: 5; verticalCenter: parent.verticalCenter }
                            name: "close"; size: 9
                            color: Theme.c.textMuted
                            MouseArea {
                                objectName: "keywordRemove"
                                anchors { fill: parent; margins: -4 }
                                onClicked: Media.removeKeyword(tag.modelData.word)
                            }
                        }
                    }
                }
            }
            Rectangle {
                id: box
                width: parent.width
                height: 20
                radius: 2
                color: Theme.c.window
                border.width: 1
                border.color: entry.activeFocus ? Theme.c.accent : Theme.c.border
                TextInput {
                    id: entry
                    objectName: "keywordEntry"
                    property int at: 0
                    readonly property var offers: {
                        const typed = entry.text.trim().toLowerCase();
                        const has = (panel.all.keywords || []).filter(k => k.all).map(k => k.word);
                        return typed === "" ? [] : Media.keywords.filter(k =>
                            k.toLowerCase().includes(typed) && !has.includes(k)).slice(0, 6);
                    }
                    anchors { fill: parent; leftMargin: 6; rightMargin: 6 }
                    verticalAlignment: TextInput.AlignVCenter
                    font.pixelSize: 11
                    color: Theme.c.text
                    selectionColor: Theme.c.accent
                    selectByMouse: true
                    clip: true
                    function give(word) {
                        // Several at once, as they are written everywhere else.
                        for (const one of word.split(","))
                            if (one.trim() !== "")
                                Media.addKeyword(one);
                        entry.text = "";
                        entry.at = -1;
                    }
                    onTextEdited: entry.at = -1
                    Keys.onReturnPressed: entry.give(entry.offers[entry.at] || entry.text)
                    Keys.onEnterPressed: entry.give(entry.offers[entry.at] || entry.text)
                    Keys.onTabPressed: entry.give(entry.offers[Math.max(0, entry.at)] || entry.text)
                    Keys.onDownPressed: entry.at = Math.min(entry.offers.length - 1, entry.at + 1)
                    Keys.onUpPressed: entry.at = Math.max(-1, entry.at - 1)
                    Keys.onEscapePressed: { entry.text = ""; entry.focus = false; }
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        visible: entry.text === ""
                        text: qsTr("Add a keyword")
                        font.pixelSize: 11
                        color: Theme.c.textMuted
                    }
                }
            }
            Column {
                width: parent.width
                visible: entry.activeFocus && entry.offers.length > 0
                Repeater {
                    model: entry.offers
                    delegate: Rectangle {
                        id: offer
                        required property string modelData
                        required property int index
                        width: column.width
                        height: 18
                        color: offer.index === entry.at || offerMouse.containsMouse ? Theme.c.panelHeaderActive : Theme.c.window
                        Text {
                            anchors { left: parent.left; leftMargin: 6; verticalCenter: parent.verticalCenter }
                            text: offer.modelData
                            font.pixelSize: 11
                            color: Theme.c.text
                        }
                        MouseArea { id: offerMouse; anchors.fill: parent; hoverEnabled: true; onClicked: entry.give(offer.modelData) }
                    }
                }
            }

            // ---- words ----
            Repeater {
                model: [["description", qsTr("Description")], ["comments", qsTr("Comments")],
                        ["scene", qsTr("Scene")], ["shot", qsTr("Shot")], ["take", qsTr("Take")],
                        ["camera", qsTr("Camera")]]
                delegate: TextLine {
                    id: note
                    required property var modelData
                    readonly property var held: (panel.all.notes || {})[note.modelData[0]] || ({value: "", mixed: false})
                    objectName: "note-" + note.modelData[0]
                    width: column.width
                    labelWidth: 74
                    label: note.modelData[1]
                    value: note.held.value
                    placeholder: note.held.mixed ? qsTr("Several") : ""
                    onCommitted: text => Media.setNote(note.modelData[0], text)
                }
            }

            // ---- markers ----
            Column {
                width: parent.width
                visible: !panel.many && (panel.item.markers || []).length > 0
                spacing: 2
                Text {
                    text: qsTr("Markers")
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                    bottomPadding: 2
                }
                Repeater {
                    model: panel.many ? [] : panel.item.markers || []
                    delegate: Item {
                        id: mark
                        required property var modelData
                        objectName: "clipMarker"
                        width: column.width
                        height: 20
                        EditIcon {
                            id: flag
                            anchors.verticalCenter: parent.verticalCenter
                            name: "marker"; size: 11
                            color: mark.modelData.color
                        }
                        Text {
                            id: when
                            anchors { left: flag.right; leftMargin: 6; verticalCenter: parent.verticalCenter }
                            text: Edit.durationCode(Math.round(mark.modelData.at * Edit.fps))
                            font.pixelSize: 11
                            font.features: ({"tnum": 1})
                            color: Theme.c.accent
                            MouseArea {
                                anchors { fill: parent; margins: -3 }
                                onClicked: Edit.seekSource(mark.modelData.at)
                            }
                        }
                        TextLine {
                            anchors { left: when.right; leftMargin: 2; right: gone.left; verticalCenter: parent.verticalCenter }
                            labelWidth: 0
                            label: ""
                            value: mark.modelData.name
                            placeholder: qsTr("Name")
                            onCommitted: text => Media.setMarkerName(panel.item.key, mark.modelData.id, text)
                        }
                        EditButton {
                            id: gone
                            anchors { right: parent.right; verticalCenter: parent.verticalCenter }
                            icon: "close"; iconSize: 9
                            tip: qsTr("Delete marker")
                            onClicked: Media.removeMarker(panel.item.key, mark.modelData.id)
                        }
                    }
                }
            }

            // ---- the file ----
            Rectangle { width: parent.width; height: 1; color: Theme.c.border; visible: !panel.many }
            Column {
                width: parent.width
                visible: !panel.many
                spacing: 2

                Row {
                    visible: !!panel.item.offline
                    spacing: 8
                    bottomPadding: 4
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("The file is missing")
                        font.pixelSize: 11
                        color: Theme.c.error
                    }
                    DialogButton {
                        text: qsTr("Relink…")
                        onClicked: {
                            const to = FileDialog.pick(qsTr("Choose the file to use"), panel.item.path, false);
                            if (to)
                                Media.relinkTo(panel.item.key, to);
                        }
                    }
                }
                // Until the prober has reached this file there is nothing true to say about its
                // streams, so the section says that rather than showing six empty rows.
                Text {
                    visible: !panel.item.probed && !panel.item.offline
                    text: qsTr("Reading the file…")
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                }
                readonly property var facts: [
                    [qsTr("File"), panel.item.file || ""],
                    [qsTr("Folder"), panel.item.folder || ""],
                    [qsTr("Duration"), panel.item.duration || ""],
                    [qsTr("Resolution"), panel.item.resolution || ""],
                    [qsTr("Frame rate"), panel.item.frameRate || ""],
                    [qsTr("Video"), panel.item.codec || ""],
                    [qsTr("Sound"), panel.item.audioCodec ? panel.item.audioCodec + "  " + panel.item.channels
                        + " ch  " + Math.round((panel.item.sampleRate || 0) / 100) / 10 + " kHz" : ""],
                    [qsTr("Synced sound"), panel.item.sound || ""],
                    [qsTr("Start timecode"), panel.item.timecode || ""],
                    [qsTr("Shot on"), panel.item.shot || ""],
                    [qsTr("Modified"), panel.item.modified || ""],
                    [qsTr("Size"), panel.item.size || ""],
                    [qsTr("On timelines"), panel.item.used ? String(panel.item.used) : ""],
                    [qsTr("Proxy"), panel.item.proxy ? qsTr("Yes") : ""]
                ]
                Repeater {
                    // Fixed row count so switching clips updates bindings in place instead of
                    // destroying and recreating up to fourteen row delegates on every click.
                    model: 14
                    delegate: Item {
                        id: fact
                        required property int index
                        readonly property var row: parent.facts[fact.index]
                        readonly property string value: String(fact.row[1] || "")
                        visible: fact.value !== ""
                        width: column.width
                        height: fact.visible ? 18 : 0
                        Text {
                            id: what
                            anchors.verticalCenter: parent.verticalCenter
                            text: fact.row[0]
                            font.pixelSize: 11
                            color: Theme.c.textMuted
                        }
                        Text {
                            anchors { left: what.right; leftMargin: 10; right: parent.right; verticalCenter: parent.verticalCenter }
                            horizontalAlignment: Text.AlignRight
                            text: fact.value
                            font.pixelSize: 11
                            color: Theme.c.text
                            elide: Text.ElideMiddle
                        }
                    }
                }
                Text {
                    width: parent.width
                    topPadding: 6
                    text: panel.item.path || ""
                    wrapMode: Text.WrapAnywhere
                    font.pixelSize: 10
                    color: Theme.c.textMuted
                }
            }
        }
    }
}
