// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound
import QtQuick
import MunkiCast

/// The MCP server, in Preferences > Connections.
Column {
    id: dialog
    objectName: "mcpSettingsDialog"
    spacing: 8

    property int labelWidth: 190
    /// Where everything without a caption of its own starts.
    readonly property int fieldX: labelWidth + 4
    property int serverPort: McpServer.port
    property string serverToken: McpServer.token
    Component.onCompleted: enableServer.checked = McpServer.enabled

    CheckLabel {
        x: dialog.fieldX
        id: enableServer
        objectName: "mcpEnabled"
        width: parent.width - x
        text: qsTr("Enable native MCP server")
        onToggled: checked = !checked
        activeFocusOnTab: true
        Keys.onSpacePressed: toggled()
        Accessible.role: Accessible.CheckBox
        Accessible.name: text
        Accessible.checked: checked
        Accessible.onPressAction: toggled()
    }
    NumberField {
        objectName: "mcpPort"
        width: parent.width
        label: qsTr("Port")
        labelWidth: dialog.labelWidth
        decimals: 0; minimum: 1024; maximum: 65535; steppers: true
        value: dialog.serverPort
        onCommitted: value => dialog.serverPort = value
    }
    TextLine {
        id: tokenField
        objectName: "mcpToken"
        width: parent.width
        label: qsTr("Access token")
        labelWidth: dialog.labelWidth
        echoMode: TextInput.Password
        commitOnEdit: true
        value: dialog.serverToken
        onCommitted: value => dialog.serverToken = value
        Accessible.name: qsTr("MCP access token")
    }
    TextEdit {
        x: dialog.fieldX
        objectName: "mcpEndpoint"
        width: parent.width - x
        text: "http://127.0.0.1:" + dialog.serverPort + "/mcp"
        color: Theme.c.text
        font.pixelSize: 12
        readOnly: true
        selectByMouse: true
        Accessible.name: qsTr("MCP endpoint")
    }
    Text {
        x: dialog.fieldX
        width: parent.width - x
        text: qsTr("Independent AI control of the application: scenes, sources, transforms, menus and settings. Connect an MCP client over Streamable HTTP using this endpoint and a Bearer access token. Listens only on this computer. WebSocket settings are separate.")
        font.pixelSize: 11
        color: Theme.c.textMuted
        wrapMode: Text.WordWrap
    }
    Text {
        x: dialog.fieldX
        objectName: "mcpStatus"
        width: parent.width - x
        text: McpServer.error !== "" ? McpServer.error : McpServer.running ? qsTr("MCP listening at %1").arg(McpServer.endpoint) : qsTr("MCP server stopped")
        color: McpServer.error !== "" ? Theme.c.error : Theme.c.textMuted
        font.pixelSize: 11
        wrapMode: Text.WordWrap
    }
    Row {
        x: dialog.fieldX
        spacing: 8
        DialogButton {
            objectName: "applyMcpSettings"
            text: qsTr("Apply")
            primary: true
            onClicked: { dialog.forceActiveFocus(); McpServer.apply(enableServer.checked, dialog.serverPort, dialog.serverToken); }
            activeFocusOnTab: true
            Keys.onReturnPressed: clicked()
            Keys.onSpacePressed: clicked()
            Accessible.role: Accessible.Button
            Accessible.name: text
            Accessible.onPressAction: clicked()
        }
        DialogButton {
            text: qsTr("New token")
            onClicked: { dialog.forceActiveFocus(); dialog.serverToken = McpServer.newToken(); }
            activeFocusOnTab: true
            Keys.onReturnPressed: clicked()
            Keys.onSpacePressed: clicked()
            Accessible.role: Accessible.Button
            Accessible.name: text
            Accessible.onPressAction: clicked()
        }
        DialogButton {
            text: tokenField.echoMode === TextInput.Password ? qsTr("Show token") : qsTr("Hide token")
            onClicked: tokenField.echoMode = tokenField.echoMode === TextInput.Password ? TextInput.Normal : TextInput.Password
            activeFocusOnTab: true
            Keys.onReturnPressed: clicked()
            Keys.onSpacePressed: clicked()
            Accessible.role: Accessible.Button
            Accessible.name: text
            Accessible.onPressAction: clicked()
        }
    }
}
