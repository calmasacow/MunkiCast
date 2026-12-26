// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The selected layer, or the graphic itself when none is.
Item {
    id: panel

    // Not `layer`: every Item already has a FINAL `layer` grouped property, and shadowing it
    // makes the whole component unavailable.
    readonly property var current: Graphics.selectedLayerDetails
    readonly property bool chosen: !!panel.current.id
    readonly property var look: panel.current.look ?? ({})
    readonly property string kind: panel.current.kind ?? ""
    readonly property bool shape: panel.kind === "rect" || panel.kind === "ellipse"
    /// Where it is at the playhead.
    readonly property var now: Graphics.frame.find(l => l.selected) ?? ({})
    readonly property int labels: 74

    component Heading: Text {
        topPadding: 8
        font.pixelSize: 10
        font.capitalization: Font.AllUppercase
        color: Theme.c.textMuted
    }

    /// One number of the layer, by the name `Graphics` knows it as.
    component Value: NumberField {
        required property string key
        width: column.width
        labelWidth: panel.labels
        decimals: 1
        minimum: 0
        value: panel.look[key] ?? 0
        onCommitted: newValue => Graphics.setLayerProperty(key, newValue)
    }

    /// One number that can be animated: keyed at the playhead if the channel has keys.
    component Placed: NumberField {
        required property string key
        width: (column.width - 8) / 2
        labelWidth: 52
        decimals: 1
        value: panel.now[key] ?? 0
        onCommitted: newValue => Graphics.setChannelValue(key, newValue)
    }

    component Colour: ColourField {
        required property string key
        width: column.width
        labelWidth: panel.labels
        value: panel.look[key] ?? "#000000"
        onCommitted: newValue => Graphics.setLayerProperty(key, newValue)
    }

    component Flag: CheckLabel {
        required property string key
        checked: panel.look[key] ?? false
        onToggled: Graphics.setLayerProperty(key, !panel.look[key])
    }

    Flickable {
        anchors.fill: parent
        anchors.margins: 10
        contentHeight: column.height
        clip: true
        interactive: false
        boundsBehavior: Flickable.StopAtBounds
        NoDragScroll {}

        Column {
            id: column
            width: parent.width
            spacing: 6

            // ---- the graphic ----
            Column {
                width: parent.width
                spacing: 6
                visible: !panel.chosen && Graphics.hasGraphic

                TextLine {
                    width: parent.width
                    label: qsTr("Name")
                    labelWidth: panel.labels
                    value: Graphics.graphic.name ?? ""
                    onCommitted: newValue => Graphics.renameGraphic(newValue)
                }
                Repeater {
                    model: [["width", qsTr("Width"), 0], ["height", qsTr("Height"), 0],
                            ["fps", qsTr("Frame rate"), 2], ["duration", qsTr("Frames"), 0]]
                    delegate: NumberField {
                        required property var modelData
                        width: column.width
                        label: modelData[1]
                        labelWidth: panel.labels
                        decimals: modelData[2]
                        minimum: 1
                        maximum: modelData[0] === "fps" ? 60 : modelData[0] === "duration" ? 36000 : 4096
                        value: Graphics.graphic[modelData[0]] ?? 1
                        onCommitted: newValue => {
                            const g = Object.assign({}, Graphics.graphic);
                            g[modelData[0]] = newValue;
                            Graphics.setFormat(g.width, g.height, g.fps, g.duration);
                        }
                    }
                }
                Text {
                    width: parent.width
                    text: qsTr("Select a layer to see its properties")
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                    wrapMode: Text.WordWrap
                }
            }

            // ---- the layer ----
            Column {
                width: parent.width
                spacing: 6
                visible: panel.chosen

                Text {
                    width: parent.width
                    visible: Graphics.selectedLayers.length > 1
                    text: qsTr("%1 layers selected. These are the properties of the last one picked.")
                          .arg(Graphics.selectedLayers.length)
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                    wrapMode: Text.WordWrap
                }

                TextLine {
                    width: parent.width
                    label: qsTr("Name")
                    labelWidth: panel.labels
                    value: panel.current.name ?? ""
                    onCommitted: newValue => Graphics.setLayerProperty("name", newValue)
                }
                Row {
                    spacing: 12
                    CheckLabel {
                        text: qsTr("Visible")
                        checked: panel.current.visible ?? true
                        onToggled: Graphics.setLayerProperty("visible", !panel.current.visible)
                    }
                    CheckLabel {
                        text: qsTr("Locked")
                        checked: panel.current.locked ?? false
                        onToggled: Graphics.setLayerProperty("locked", !panel.current.locked)
                    }
                }

                Heading { text: qsTr("Place, at the playhead") }
                Grid {
                    columns: 2
                    columnSpacing: 8
                    rowSpacing: 6
                    enabled: !(panel.current.locked ?? false)
                    Placed { key: "x"; label: "X" }
                    Placed { key: "y"; label: "Y" }
                    Placed { key: "width"; label: qsTr("Width"); minimum: 1 }
                    Placed { key: "height"; label: qsTr("Height"); minimum: 1 }
                    Placed { key: "rotation"; label: qsTr("Turn"); suffix: "°" }
                    Placed { key: "opacity"; label: qsTr("Opacity"); decimals: 2; minimum: 0; maximum: 1 }
                }

                Heading { text: qsTr("Content") }
                TextLine {
                    width: parent.width
                    visible: panel.kind === "text"
                    label: qsTr("Text")
                    labelWidth: panel.labels
                    value: panel.current.text ?? ""
                    onCommitted: newValue => Graphics.setLayerProperty("text", newValue)
                }
                TextLine {
                    width: parent.width
                    visible: panel.kind === "image"
                    label: qsTr("Picture")
                    labelWidth: panel.labels
                    // One that came inside a template has no path worth reading.
                    value: String(panel.current.source ?? "").startsWith("data:")
                           ? qsTr("inside this graphic") : panel.current.source ?? ""
                    browsable: true
                    onCommitted: newValue => Graphics.setLayerProperty("source", newValue)
                    onBrowseRequested: {
                        const path = FileDialog.pick(qsTr("Choose a picture"),
                            String(panel.current.source ?? "").startsWith("/") ? panel.current.source : "", true);
                        if (path !== "")
                            Graphics.setLayerProperty("source", path);
                    }
                }
                TextLine {
                    width: parent.width
                    visible: panel.kind === "text" || panel.kind === "image"
                    label: qsTr("Field")
                    labelWidth: panel.labels
                    value: panel.current.dataField ?? ""
                    placeholder: qsTr("none")
                    onCommitted: newValue => Graphics.setLayerProperty("dataField", newValue)
                }
                ColourField {
                    width: parent.width
                    visible: panel.kind === "text" || panel.shape
                    label: qsTr("Colour")
                    labelWidth: panel.labels
                    value: panel.current.color ?? "#ffffff"
                    onCommitted: newValue => Graphics.setLayerProperty("color", newValue)
                }

                // ---- text ----
                Column {
                    width: parent.width
                    spacing: 6
                    visible: panel.kind === "text"

                    Heading { text: qsTr("Type") }
                    ChoiceField {
                        width: parent.width
                        label: qsTr("Font")
                        labelWidth: panel.labels
                        choices: [""].concat(Graphics.fontFamilies)
                        choiceLabels: ({ "": qsTr("System sans-serif") })
                        value: panel.look.font ?? ""
                        onCommitted: newValue => Graphics.setLayerProperty("font", newValue)
                    }
                    DialogButton {
                        text: qsTr("Add a font file…")
                        onClicked: {
                            const path = FileDialog.pick(qsTr("Choose a font"), "", false);
                            const family = path === "" ? "" : Graphics.addFont(path);
                            if (family !== "")
                                Graphics.setLayerProperty("font", family);
                        }
                    }
                    NumberField {
                        width: parent.width
                        label: qsTr("Size")
                        labelWidth: panel.labels
                        value: panel.current.fontSize ?? 48
                        decimals: 0
                        minimum: 1
                        maximum: 1024
                        steppers: true
                        onCommitted: newValue => Graphics.setLayerProperty("fontSize", newValue)
                    }
                    Value { key: "weight"; label: qsTr("Weight"); decimals: 0; minimum: 100; maximum: 900; step: 100; steppers: true }
                    ChoiceField {
                        width: parent.width
                        label: qsTr("Align")
                        labelWidth: panel.labels
                        choices: ["left", "center", "right"]
                        choiceLabels: ({ left: qsTr("Left"), center: qsTr("Centre"), right: qsTr("Right") })
                        value: panel.look.align ?? "left"
                        onCommitted: newValue => Graphics.setLayerProperty("align", newValue)
                    }
                    Value { key: "letterSpacing"; label: qsTr("Spacing"); minimum: -50; suffix: "px" }
                    Value { key: "lineHeight"; label: qsTr("Line height"); decimals: 2; minimum: 0.5 }
                    Row {
                        spacing: 12
                        Flag { key: "italic"; text: qsTr("Italic") }
                        Flag { key: "wrap"; text: qsTr("Wrap") }
                        Flag { key: "fit"; text: qsTr("Shrink to fit"); enabled: !(panel.look.wrap ?? false) }
                    }
                }

                // ---- fill and edge ----
                Column {
                    width: parent.width
                    spacing: 6
                    visible: panel.shape

                    Flag { key: "gradient"; text: qsTr("Gradient") }
                    Colour { key: "color2"; label: qsTr("To"); visible: panel.look.gradient ?? false }
                    Value { key: "gradientAngle"; label: qsTr("Angle"); visible: panel.look.gradient ?? false; minimum: -360; maximum: 360; suffix: "°" }
                }
                Column {
                    width: parent.width
                    spacing: 6
                    visible: panel.kind !== "text"

                    Heading { text: qsTr("Edge") }
                    ChoiceField {
                        width: parent.width
                        visible: panel.kind === "image"
                        label: qsTr("Fit")
                        labelWidth: panel.labels
                        choices: ["contain", "cover", "fill"]
                        choiceLabels: ({ contain: qsTr("Show all of it"), cover: qsTr("Fill the box"),
                                         fill: qsTr("Stretch") })
                        value: panel.look.imageFit ?? "contain"
                        onCommitted: newValue => Graphics.setLayerProperty("imageFit", newValue)
                    }
                    Value { key: "radius"; label: qsTr("Corners"); visible: panel.kind !== "ellipse"; suffix: "px" }
                    Value { key: "border"; label: qsTr("Border"); suffix: "px" }
                    Colour { key: "borderColor"; label: qsTr("Border colour"); visible: (panel.look.border ?? 0) > 0 }
                }

                Heading { text: qsTr("Effects") }
                Value { key: "shadowOpacity"; label: qsTr("Shadow"); decimals: 2; maximum: 1 }
                Column {
                    width: parent.width
                    spacing: 6
                    visible: (panel.look.shadowOpacity ?? 0) > 0
                    Colour { key: "shadowColor"; label: qsTr("Colour") }
                    Value { key: "shadowX"; label: qsTr("Across"); minimum: -500; suffix: "px" }
                    Value { key: "shadowY"; label: qsTr("Down"); minimum: -500; suffix: "px" }
                    Value { key: "shadowBlur"; label: qsTr("Softness"); suffix: "px" }
                }
                Value { key: "blur"; label: qsTr("Blur"); suffix: "px" }

                ChoiceField {
                    id: maskChoice
                    readonly property var shapes: (Graphics.graphic.layers ?? []).filter(
                        l => l.id !== panel.current.id && (l.kind === "rect" || l.kind === "ellipse"))
                    width: parent.width
                    label: qsTr("Mask")
                    labelWidth: panel.labels
                    choices: [""].concat(maskChoice.shapes.map(l => l.id))
                    choiceLabels: {
                        const out = { "": qsTr("None") };
                        for (const l of maskChoice.shapes)
                            out[l.id] = l.name;
                        return out;
                    }
                    value: panel.current.mask ?? ""
                    onCommitted: newValue => Graphics.setLayerProperty("mask", newValue)
                }
                Text {
                    width: parent.width
                    text: qsTr("A mask is a box or an ellipse of this graphic. The layer shows only inside it, and the shape itself is not drawn.")
                    font.pixelSize: 10
                    color: Theme.c.textMuted
                    wrapMode: Text.WordWrap
                }
            }
        }
    }
}
