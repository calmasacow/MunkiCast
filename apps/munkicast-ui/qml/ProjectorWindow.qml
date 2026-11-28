// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Window
import MunkiCast

/// macOS projector: a borderless-on-fullscreen window drawing the renderer's preview stream for
/// one canvas, letterboxed. Escape or closing the window removes it from Preview.projectors().
Window {
    id: projector

    required property var entry
    readonly property string key: entry.canvas
    readonly property int previewEdge: Math.ceil(Math.max(width, height) * Screen.devicePixelRatio)

    objectName: "projectorWindow"
    title: (entry.preview ? qsTr("Preview Projector") : qsTr("Program Projector")) +
           (entry.screen ? " — " + entry.screen : "")
    color: "black"
    width: 960
    height: 540
    screen: Qt.application.screens.find(s => s.name === entry.screen) ?? Qt.application.screens[0]
    visibility: entry.fullscreen ? Window.FullScreen : Window.Windowed
    visible: true

    onPreviewEdgeChanged: Preview.requestSize(projector, previewEdge)
    Component.onCompleted: Preview.requestSize(projector, previewEdge)
    onClosing: Preview.closeProjector(entry.id)

    Image {
        anchors.fill: parent
        fillMode: Image.PreserveAspectFit
        cache: false
        smooth: true
        visible: Preview.generation >= 0 && Preview.hasFrame(projector.key)
        source: visible ? "image://program/" + projector.key + "/" + Preview.generation : ""
    }
    Shortcut {
        sequences: ["Escape"]
        onActivated: Preview.closeProjector(projector.entry.id)
    }
}
