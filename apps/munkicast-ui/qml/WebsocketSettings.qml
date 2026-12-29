// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The WebSocket server, in Preferences > Connections.
Column {
    id: dialog
    objectName: "websocketSettingsDialog"
    spacing: 8

    property int labelWidth: 190
    /// Where everything without a caption of its own starts.
    readonly property int fieldX: labelWidth + 4
    property int serverPort: WebsocketServer.port
    property string serverPassword: WebsocketServer.password
    property string serverMode: WebsocketServer.mode
    Component.onCompleted: enableServer.checked = WebsocketServer.enabled

    CheckLabel {
        x: dialog.fieldX
        id: enableServer
        objectName: "websocketEnabled"
        width: parent.width - x
        text: qsTr("Enable WebSocket server")
        onToggled: checked = !checked
        activeFocusOnTab: true
        Keys.onSpacePressed: toggled()
        Accessible.role: Accessible.CheckBox
        Accessible.name: text
        Accessible.checked: checked
        Accessible.onPressAction: toggled()
    }
    NumberField {
        objectName: "websocketPort"
        width: parent.width
        label: qsTr("Port")
        labelWidth: dialog.labelWidth
        decimals: 0
        minimum: 1024
        maximum: 65535
        steppers: true
        value: dialog.serverPort
        onCommitted: value => dialog.serverPort = value
    }
    TextLine {
        id: passwordField
        objectName: "websocketPassword"
        width: parent.width
        label: qsTr("Password")
        labelWidth: dialog.labelWidth
        echoMode: TextInput.Password
        commitOnEdit: true
        value: dialog.serverPassword
        onCommitted: value => dialog.serverPassword = value
        Accessible.name: qsTr("WebSocket password")
    }
    ChoiceField {
        id: modeField
        objectName: "websocketMode"
        width: parent.width
        label: qsTr("Mode")
        labelWidth: dialog.labelWidth
        choices: ["munkicast", "obs"]
        choiceLabels: ({"munkicast": qsTr("MunkiCast"), "obs": qsTr("OBS")})
        value: dialog.serverMode
        onCommitted: value => dialog.serverMode = value
        activeFocusOnTab: true
        Keys.onSpacePressed: committed(value === "munkicast" ? "obs" : "munkicast")
        Keys.onDownPressed: committed("obs")
        Keys.onUpPressed: committed("munkicast")
        Accessible.onPressAction: committed(value === "munkicast" ? "obs" : "munkicast")
        Accessible.role: Accessible.ComboBox
        Accessible.name: qsTr("WebSocket mode")
        Accessible.description: choiceLabels[value]
    }
    Text {
        x: dialog.fieldX
        width: parent.width - x
        text: qsTr("Accepts connections on all IPv4 interfaces. OBS mode supports Companion’s OBS connection. MunkiCast mode adds native controls.")
        font.pixelSize: 11
        color: Theme.c.textMuted
        wrapMode: Text.WordWrap
    }
    Text {
        x: dialog.fieldX
        objectName: "websocketStatus"
        width: parent.width - x
        text: WebsocketServer.error !== "" ? WebsocketServer.error
            : WebsocketServer.running ? qsTr("Listening on 0.0.0.0:%1").arg(WebsocketServer.port)
            : qsTr("Server stopped")
        font.pixelSize: 11
        color: WebsocketServer.error !== "" ? Theme.c.error : Theme.c.textMuted
        wrapMode: Text.WordWrap
    }
    Row {
        x: dialog.fieldX
        spacing: 8
        DialogButton {
            objectName: "applyWebsocketSettings"
            text: qsTr("Apply")
            primary: true
            onClicked: {
                dialog.forceActiveFocus();
                WebsocketServer.applyMode(enableServer.checked, dialog.serverPort, dialog.serverPassword, dialog.serverMode);
            }
            activeFocusOnTab: true
            Keys.onReturnPressed: clicked()
            Keys.onSpacePressed: clicked()
            Accessible.role: Accessible.Button
            Accessible.name: text
            Accessible.onPressAction: clicked()
        }
    }
}
