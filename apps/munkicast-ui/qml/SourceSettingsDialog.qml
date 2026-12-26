// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as Controls
import MunkiCast

/// What one source is configured to be: the gear at the bottom of the Sources panel, and a
/// double-click on a row.
///
/// The shape is the one OBS gets right and the operator asked for -- a preview above, the
/// fields below it, Defaults on the left of the bottom bar and OK/Cancel on the right -- but
/// the fields are not hand-built per type. They come from `Document.sourceSettingsSchema`, so
/// a new setting on a source type is a line in a table in C++ and nothing in this file.
///
/// Nothing is committed while the panel is open. Every edit goes into `pending`, and OK sends
/// the lot as one `SetSource`, which is one undo step named for the source. That is what makes
/// Cancel honest: there is nothing to put back, because nothing was done. The alternative --
/// committing per field and reverting on Cancel -- leaves the abandoned edits on the undo stack
/// for the operator to press Ctrl+Z through later.
///
/// The preview is honest, the same rule the add dialog follows. A colour shows the colour being
/// chosen. An image shows the file being chosen, from `pending`, so it is on screen before OK.
/// Everything else says there is no pipeline attached, because there is not.
///
/// Drawn inside the workspace rather than as its own window (ADR-0015). Browse is the exception:
/// it opens the desktop's file chooser, the XDG portal, which this machine routes to Omanta.
/// The path lands in `pending` and is not applied until OK.
Item {
    id: dialog

    /// The source being configured. Empty when the panel is closed.
    property string sourceId: ""
    property var details: ({})
    property var schema: []
    /// Edits made since the panel opened, by settings key. Replaced wholesale on every change,
    /// because assigning into a var object in place notifies nothing.
    property var pending: ({})
    property string pendingName: ""

    readonly property bool known: Object.keys(dialog.details).length > 0
    readonly property string typeId: dialog.known ? dialog.details.type : ""
    /// The image file sitting in `pending`, or empty. A local path, the same string OK will store.
    readonly property string pendingFile: {
        const path = dialog.pending["file"];
        return typeof path === "string" ? path : "";
    }

    function localFileUrl(path) {
        if (path === "")
            return "";
        const absolute = path.startsWith("/") ? path : ("/" + path);
        return "file://" + encodeURI(absolute);
    }

    /// The renderer draws this source into a hidden canvas; this is that canvas's key, or
    /// empty. Live, so a camera's framing can be judged while its mode is being chosen.
    ///
    /// It shows the source as it is *now*, not as the unsaved edits would make it: settings
    /// reach the worker only when OK is pressed, and republishing on every keystroke would
    /// reconfigure the worker -- blanking the picture -- on the way to each digit of a
    /// resolution. The colour and image cards below stay as they are, because those two can be
    /// drawn from `pending` directly and so can preview an edit before it is applied.
    property string previewKey: ""
    /// Types whose picture the renderer has to make. A colour or an image file is drawn in QML
    /// from the pending values, which also previews the edit, so neither belongs here.
    readonly property bool renderPreview: ["source.v4l2", "source.blackmagic", "source.media",
                                           "source.slideshow", "source.playlist", "source.screen",
                                           "source.window", "source.game", "source.browser"]
                                          .indexOf(dialog.typeId) >= 0
    /// Settings worth previewing before OK: the ones chosen in one go, rather than typed.
    ///
    /// A file, a device, a screen, a window. Picking one of these is a single decision with a
    /// single answer, and seeing it is the reason the operator picked it. The typed fields --
    /// a resolution, a URL, a frame rate -- are deliberately not here: each keystroke would be
    /// a reconfigure, and the picture would blank on the way to every digit.
    readonly property var previewKeys: ["file", "device", "output", "window", "url", "playlist"]

    function previewEdits() {
        const out = {};
        for (const key of dialog.previewKeys) {
            const value = dialog.pending[key];
            if (value !== undefined && String(value) !== String(dialog.details.settings[key]))
                out[key] = value;
        }
        return out;
    }

    function refreshPreview() {
        const wanted = dialog.visible && dialog.renderPreview ? dialog.sourceId : "";
        // Opening and closing the dialog has to re-ask, not only a resize of the card.
        Preview.requestSize(preview, wanted === "" ? 0 : preview.previewEdge);
        dialog.previewKey = Preview.setPreviewTargetWith(
            "settings", wanted, wanted === "" ? ({}) : dialog.previewEdits());
    }

    signal closed

    anchors.fill: parent
    visible: false
    focus: visible

    function open(id) {
        const found = Document.sourceDetails(id);
        if (Object.keys(found).length === 0) {
            NoticeLog.add(qsTr("That source is no longer in the project."));
            return;
        }
        dialog.sourceId = id;
        dialog.details = found;
        dialog.schema = Document.sourceSettingsSchema(found.type);
        dialog.pending = Object.assign({}, found.settings);
        dialog.pendingName = found.name;
        dialog.visible = true;
        dialog.forceActiveFocus();
        dialog.refreshPreview();
    }

    // The anchor is the node's, applied immediately, so our copy of `details` goes stale the
    // moment we write one -- and `value` is bound to that copy, so the field snapped back to the
    // old choice until the dialog was reopened. Re-read after writing.
    function setAnchor(x, y) {
        Document.setSourceAnchor(dialog.sourceId, x, y);
        dialog.details = Document.sourceDetails(dialog.sourceId);
    }

    function close() {
        dialog.visible = false;
        dialog.sourceId = "";
        dialog.refreshPreview();
        dialog.details = ({});
        dialog.schema = [];
        dialog.pending = ({});
        dialog.closed();
    }

    function setValue(key, value) {
        const next = Object.assign({}, dialog.pending);
        next[key] = value;
        // A newly picked capture device starts at its own CoreMediaIO default; the toggle can
        // still override it before OK.
        if (key === "device" && next.useCoreMediaIO !== undefined)
            next.useCoreMediaIO = Document.coreMediaIODefault(String(value));
        dialog.pending = next;
        // Picking a file or a device is the moment to show it, not OK. `refreshPreview` is a
        // no-op when nothing it cares about moved, so this costs nothing on the other keys.
        if (dialog.previewKeys.indexOf(key) >= 0)
            dialog.refreshPreview();
    }

    /// Back to what a brand-new source of this type would be. The name is left alone: nobody
    /// pressing Defaults on a camera's settings means "and call it Camera again".
    function restoreDefaults() {
        const next = {};
        for (const f of dialog.schema) {
            if (f.kind !== "note")
                next[f.key] = f.value;
        }
        dialog.pending = next;
    }

    function accept() {
        // A click on OK does not move keyboard focus, so a field still being typed into never
        // fires its own commit: the URL you just typed stays in the TextInput and `pending`
        // keeps the value it had when the dialog opened. Taking focus first makes every
        // half-typed field finish into `pending` before it is read.
        dialog.forceActiveFocus();
        Document.applySourceSettings(dialog.sourceId, dialog.pendingName, dialog.pending);
        dialog.close();
    }

    Keys.onEscapePressed: dialog.close()

    // The workspace behind is inert while this is up, and clicking away closes it.
    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        onClicked: dialog.close()
        onWheel: (wheel) => { wheel.accepted = true; }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.window
        opacity: 0.55
    }

    Rectangle {
        id: frame

        objectName: "sourceSettingsFrame"
        x: (parent.width - width) / 2
        y: (parent.height - height) / 2
        DialogGeometry { minimumWidth: 480; minimumHeight: 400 }
        width: Math.min(parent.width - 48, 760)
        // Tall enough for the fields it actually has, up to what the window will give it. The
        // old fixed 660 cut the last rows off below the fold of a dialog that does not scroll by
        // dragging and showed no scrollbar, so a setting that was present read as missing --
        // which is exactly how the text anchor rows were reported as not existing.
        // Sized from the fields alone, never from `preview`: the preview's own height is a
        // fraction of this one, so including it is a binding loop that QML breaks by keeping a
        // stale value -- measured, that made the dialog *shorter* than the fixed height it
        // replaced. The preview is 30% of the frame, hence dividing by 0.7 rather than adding
        // it, and 110 covers the title and button bars.
        height: Math.min(parent.height - 48,
                         Math.max(400, (fields.implicitHeight + 110) / 0.7))
        color: Theme.c.panelBackground
        border.width: 1
        border.color: Theme.c.accent
        radius: 3

        MouseArea {
            anchors.fill: parent
            onClicked: {}
        }

        // ---- the title ----------------------------------------------------------------
        Item {
            id: titleBar

            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 1
            height: 34

            Text {
                anchors.left: parent.left
                anchors.leftMargin: 13
                anchors.right: typeBadge.left
                anchors.rightMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                text: dialog.known ? qsTr("Settings — %1").arg(dialog.pendingName) : ""
                font.pixelSize: 13
                font.weight: Font.DemiBold
                color: Theme.c.text
                elide: Text.ElideRight
            }

            Row {
                id: typeBadge

                anchors.right: parent.right
                anchors.rightMargin: 13
                anchors.verticalCenter: parent.verticalCenter
                spacing: 6

                // ADR-0025: safe to hold a safety net, said where the operator is already
                // looking at what this source is.
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    visible: dialog.known && dialog.details.selfContained
                    text: "⛨"
                    font.pixelSize: 11
                    color: Theme.c.good
                    opacity: 0.8
                }

                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: dialog.known ? dialog.details.typeTitle : ""
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                }
            }
        }

        // ---- the preview ---------------------------------------------------------------
        Rectangle {
            id: preview

            objectName: "sourceSettingsPreview"

            // Every other preview surface tells the renderer how big a picture it wants; this
            // one never did, so the hidden canvas it asks for was composited at whatever edge
            // the rest of the shell happened to want -- and with no other preview on screen,
            // at a single pixel. The card then drew "waiting for a picture" indefinitely.
            readonly property int previewEdge:
                Math.ceil(Math.max(width, height) * Screen.devicePixelRatio)
            onPreviewEdgeChanged:
                Preview.requestSize(preview,
                                    dialog.visible && dialog.renderPreview ? previewEdge : 0)
            Component.onCompleted:
                Preview.requestSize(preview,
                                    dialog.visible && dialog.renderPreview ? previewEdge : 0)
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: titleBar.bottom
            anchors.leftMargin: 12
            anchors.rightMargin: 12
            height: Math.round(Math.min(frame.height * 0.3, (frame.width - 24) * 9 / 16))
            color: Theme.c.window
            border.width: 1
            border.color: Theme.c.border
            radius: 2
            clip: true

            // Tracks what is being chosen rather than what is stored. A colour is the colour.
            // An image is the file. Both are on screen before OK, and neither is committed by
            // being shown.
            //
            // The colour is letterboxed to the card's own size rather than filling the box, so
            // that the width and height below are visibly the thing they say they are. The image
            // is letterboxed the same way, so a wide file stays a wide file in this card.
            Rectangle {
                readonly property real aspect: {
                    const w = Number(dialog.pending["width"]);
                    const h = Number(dialog.pending["height"]);
                    return (w > 0 && h > 0) ? w / h : 16 / 9;
                }

                anchors.centerIn: parent
                visible: dialog.typeId === "source.color"
                width: Math.min(parent.width - 2, (parent.height - 2) * aspect)
                height: Math.min(parent.height - 2, (parent.width - 2) / aspect)
                color: {
                    const hex = dialog.pending["color"];
                    return /^#[0-9a-fA-F]{6}$/.test(hex === undefined ? "" : String(hex))
                         ? String(hex) : "transparent";
                }
            }

            Image {
                id: still

                objectName: "sourceSettingsImage"
                anchors.fill: parent
                anchors.margins: 1
                visible: dialog.typeId === "source.image" && still.status === Image.Ready
                fillMode: Image.PreserveAspectFit
                asynchronous: true
                cache: false
                mipmap: true
                source: dialog.typeId === "source.image"
                        ? dialog.localFileUrl(dialog.pendingFile) : ""
            }

            // The live picture, for the types whose pixels only the renderer has. Same card and
            // the same letterboxing as the colour and image previews, so one rule covers all.
            Image {
                id: live
                objectName: "sourceSettingsLive"

                anchors.fill: parent
                anchors.margins: 1
                visible: dialog.renderPreview && live.status === Image.Ready
                fillMode: Image.PreserveAspectFit
                // The provider hands back an image it already holds; an asynchronous reload
                // would only add a frame of blank between updates.
                asynchronous: false
                cache: false
                source: {
                    // Read generation before hasFrame so the first arriving frame updates this binding.
                    const url = "image://program/" + dialog.previewKey + "/" + Preview.generation;
                    return dialog.previewKey !== "" && Preview.hasFrame(dialog.previewKey) ? url : "";
                }
            }

            // What the card says before the first frame: a camera still opening, or one that
            // cannot open at all.
            Text {
                anchors.centerIn: parent
                visible: dialog.renderPreview && !live.visible
                text: dialog.previewKey === "" ? qsTr("no preview") : qsTr("waiting for a picture")
                font.pixelSize: 10
                color: Theme.c.textMuted
            }

            // A screen keeps its written description for when the monitor is unplugged or was
            // never found, which a blank picture would not explain.
            Column {
                readonly property var screen: dialog.typeId === "source.screen"
                    ? Document.screenDetails(String(dialog.pending["output"] === undefined
                                                    ? "" : dialog.pending["output"]))
                    : ({})
                readonly property bool known: screen && screen.name !== undefined

                anchors.centerIn: parent
                visible: dialog.typeId === "source.screen" && !live.visible
                spacing: 3

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: parent.known ? parent.screen.name : qsTr("no screen found")
                    font.pixelSize: 15
                    color: Theme.c.text
                }

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    visible: parent.known
                    text: parent.known
                          ? parent.screen.width + " \u00d7 " + parent.screen.height +
                            "  \u00b7  " + parent.screen.hz.toFixed(2) + " Hz"
                          : ""
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                }

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    visible: parent.known && parent.screen.description !== ""
                    text: parent.known ? parent.screen.description : ""
                    font.pixelSize: 10
                    color: Theme.c.textMuted
                    opacity: 0.7
                }
            }

            Column {
                anchors.centerIn: parent
                visible: dialog.typeId !== "source.color" && dialog.typeId !== "source.screen" &&
                         !still.visible
                spacing: 4

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: dialog.known ? dialog.details.icon : ""
                    font.pixelSize: 26
                    color: Theme.c.textMuted
                    opacity: 0.75
                }

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: dialog.typeId === "source.image" && dialog.pendingFile !== ""
                          ? (still.status === Image.Error
                             ? qsTr("could not read that image")
                             : qsTr("reading the image"))
                          : ["source.v4l2", "source.text", "source.media", "source.slideshow", "source.playlist", "source.browser", "source.graphic", "source.blackmagic"].includes(dialog.typeId)
                            ? qsTr("Source appears in Program after applying these settings")
                            : qsTr("no pipeline attached")
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                    opacity: 0.7
                }
            }
        }

        // ---- the fields ----------------------------------------------------------------
        Flickable {
            id: scroll

            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: preview.bottom
            anchors.bottom: bottomBar.top
            anchors.leftMargin: 12
            anchors.rightMargin: 12
            anchors.topMargin: 10
            anchors.bottomMargin: 8
            contentHeight: fields.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            // Shown whenever the fields do not fit, so "there is more below" is visible rather
            // than something the operator has to guess at by scrolling.
            Controls.ScrollBar.vertical: Controls.ScrollBar { policy: Controls.ScrollBar.AsNeeded }
            // Nothing here scrolls by being dragged (ADR-0039). The wheel has to come back,
            // because Flickable drops it along with the drag.
            interactive: false

            NoDragScroll {}

            Column {
                id: fields

                width: scroll.width
                spacing: 4

                Text {
                    width: parent.width
                    visible: dialog.typeId === "source.v4l2"
                    text: qsTr("Capture FPS is independent of canvas FPS. Settings apply on OK. Check requested, negotiated and received FPS in Broadcast Statistics.")
                    color: Theme.c.textMuted
                    font.pixelSize: 10
                    wrapMode: Text.WordWrap
                }

                // The source's own name, which is a different thing from the source node's: one
                // camera can sit in six scenes under six labels, and this is the camera.
                TextLine {
                    objectName: "sourceNameField"
                    width: parent.width
                    label: qsTr("Name")
                    labelWidth: 150
                    labelAlign: Text.AlignRight
                    value: dialog.pendingName
                    commitOnEdit: true
                    onCommitted: newValue => dialog.pendingName = newValue
                }

                Text {
                    width: parent.width
                    text: dialog.known
                        ? (dialog.details.useCount === 1
                            ? qsTr("Used in one place. Changing it changes it there.")
                            : qsTr("Used in %1 places. Changing it changes all of them.")
                                  .arg(dialog.details.useCount))
                        : ""
                    visible: dialog.known && dialog.details.useCount > 0
                    leftPadding: 154
                    bottomPadding: 6
                    font.pixelSize: 10
                    color: dialog.known && dialog.details.useCount > 1
                         ? Theme.c.warning : Theme.c.textMuted
                    wrapMode: Text.WordWrap
                }

                Repeater {
                    model: dialog.schema

                    delegate: SettingRow {
                        id: settingRow

                        required property var modelData

                        objectName: "sourceSettingRow"
                        width: fields.width
                        field: {
                            if (dialog.typeId === "source.v4l2" && settingRow.modelData.key === "videoFormat") {
                                const formats = Document.videoFormatChoices(String(dialog.pending.device || ""));
                                return Object.assign({}, settingRow.modelData, formats);
                            }
                            return settingRow.modelData;
                        }
                        labelWidth: 150
                        currentValue: dialog.pending[settingRow.modelData.key]
                        // A font row edits the family and its style, which are two settings. The
                        // style's key is the family's with "Style" appended -- "font" and
                        // "fontStyle" -- so one row knows both without a second spec.
                        styleValue: dialog.pending[settingRow.modelData.key + "Style"]
                        onCommitted: newValue =>
                            dialog.setValue(settingRow.modelData.key, newValue)
                        onStyleCommitted: newValue =>
                            dialog.setValue(settingRow.modelData.key + "Style", newValue)
                        onBrowseRequested: {
                            const key = settingRow.modelData.key;
                            const current = dialog.pending[key];
                            const path = FileDialog.pick(qsTr("Choose a file"),
                                                         typeof current === "string" ? current : "",
                                                         dialog.typeId === "source.image" && key === "file");
                            if (path !== "")
                                dialog.setValue(key, path);
                            else if (FileDialog.lastError() !== "")
                                NoticeLog.add(FileDialog.lastError());
                        }
                    }
                }

                // Where the type sits on the canvas, on the page the type is set on rather than
                // only in Properties. These are the node's, not the source's -- so unlike every
                // field above they are applied immediately, to all the places this source is
                // used, which is what the header promises. OK and Cancel govern the settings;
                // these say so themselves rather than pretending to be pending edits.
                Column {
                    width: fields.width
                    visible: dialog.typeId === "source.text"
                    spacing: 2

                    ChoiceField {
                        width: parent.width
                        objectName: "sourceAnchorH"
                        label: qsTr("Anchor H")
                        labelWidth: 150
                        // Right-aligned like every SettingRow caption above, so these sit in the
                        // same column rather than reading as a different kind of field.
                        labelAlign: Text.AlignRight
                        choices: ["0", "0.5", "1"]
                        choiceLabels: ({"0": qsTr("Left"), "0.5": qsTr("Centre"), "1": qsTr("Right")})
                        value: dialog.known ? String(dialog.details.anchorX) : "0"
                        onCommitted: newValue => dialog.setAnchor(
                            Number(newValue), dialog.known ? dialog.details.anchorY : 0)
                    }

                    ChoiceField {
                        width: parent.width
                        objectName: "sourceAnchorV"
                        label: qsTr("Anchor V")
                        labelWidth: 150
                        // Right-aligned like every SettingRow caption above, so these sit in the
                        // same column rather than reading as a different kind of field.
                        labelAlign: Text.AlignRight
                        choices: ["0", "0.5", "1"]
                        choiceLabels: ({"0": qsTr("Top"), "0.5": qsTr("Middle"), "1": qsTr("Bottom")})
                        value: dialog.known ? String(dialog.details.anchorY) : "0"
                        onCommitted: newValue => dialog.setAnchor(
                            dialog.known ? dialog.details.anchorX : 0, Number(newValue))
                    }

                    Text {
                        x: 154
                        width: Math.max(40, parent.width - x)
                        wrapMode: Text.WordWrap
                        text: dialog.known && dialog.details.anchorMixed
                            ? qsTr("Which corner or edge of the text its position marks. The places this text is used do not agree right now; choosing here sets all of them.")
                            : qsTr("Which corner or edge of the text its position marks. Right pins the text's right edge, so it grows leftwards. Applied as soon as you choose it, to every place this text is used.")
                        font.pixelSize: 10
                        color: dialog.known && dialog.details.anchorMixed
                            ? Theme.c.warning : Theme.c.textMuted
                        topPadding: 2
                        bottomPadding: 6
                    }
                }

                // A type this build has no field table for -- a project written by a later
                // build. Said plainly, because an empty panel looks like a broken one.
                Text {
                    width: parent.width
                    visible: dialog.schema.length === 0
                    topPadding: 24
                    horizontalAlignment: Text.AlignHCenter
                    text: qsTr("This build has no settings for a %1 source.")
                              .arg(dialog.known ? dialog.details.typeTitle : "")
                    font.pixelSize: 11
                    color: Theme.c.textMuted
                }
            }
        }

        // ---- the bottom bar -------------------------------------------------------------
        Rectangle {
            id: bottomBar

            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.margins: 1
            height: 44
            color: Theme.c.panelHeader

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                height: 1
                color: Theme.c.border
            }

            DialogButton {
                objectName: "sourceDefaultsButton"
                anchors.left: parent.left
                anchors.leftMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("Defaults")
                onClicked: dialog.restoreDefaults()
            }

            Row {
                anchors.right: parent.right
                anchors.rightMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                spacing: 8

                DialogButton {
                    objectName: "sourceSettingsOkButton"
                    text: qsTr("OK")
                    primary: true
                    onClicked: dialog.accept()
                }

                DialogButton {
                    objectName: "sourceSettingsCancelButton"
                    text: qsTr("Cancel")
                    onClicked: dialog.close()
                }
            }
        }
    }
}
