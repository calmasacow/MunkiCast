// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import MunkiCast

/// One value a graphic takes, with the control its type calls for. Shared by the Live panel and
/// rehearsal, so what is rehearsed is filled in the way it will be on the day.
Item {
    id: row

    /// key, label, type, options.
    required property var field
    property string value: ""
    property int labelWidth: 96

    signal committed(string newValue)

    readonly property string title: row.field.label || row.field.key

    implicitHeight: loader.height
    height: implicitHeight

    Loader {
        id: loader
        width: row.width
        sourceComponent: row.field.type === "bool" ? flag
                       : row.field.type === "choice" ? choice
                       : row.field.type === "color" ? colour : line
    }

    Component {
        id: line
        TextLine {
            label: row.title
            labelWidth: row.labelWidth
            value: row.value
            browsable: row.field.type === "image"
            // As it is typed: Play pressed with the cursor still in the field must send what
            // the operator sees.
            commitOnEdit: true
            onCommitted: newValue => row.committed(newValue)
            onBrowseRequested: {
                const path = FileDialog.pick(qsTr("Choose a picture"), row.value, true);
                if (path !== "")
                    row.committed(path);
            }
        }
    }
    Component {
        id: flag
        CheckLabel {
            text: row.title
            checked: row.value === "true"
            onToggled: row.committed(row.value === "true" ? "false" : "true")
        }
    }
    Component {
        id: choice
        ChoiceField {
            label: row.title
            labelWidth: row.labelWidth
            choices: row.field.options
            value: row.value
            onCommitted: newValue => row.committed(newValue)
        }
    }
    Component {
        id: colour
        ColourField {
            label: row.title
            labelWidth: row.labelWidth
            value: row.value
            onCommitted: newValue => row.committed(newValue)
        }
    }
}
