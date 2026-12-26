// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The Inspector: everything there is to set about the clip that is picked, or the one under
/// the playhead when none is.
Item {
    id: panel

    readonly property var clip: Edit.inspector
    readonly property var video: panel.clip.video || ({})
    readonly property var audio: panel.clip.audio || ({})
    readonly property var set: panel.clip.settings || ({})
    readonly property var into: panel.clip.transition || ({})
    readonly property string generator: panel.clip.generator || ""
    readonly property bool any: !!panel.clip.id || !!panel.into.kind

    property string page: "video"

    /// The effects, changed only when they have changed: the inspector is told about every
    /// frame that plays, and these would be built again for each.
    property var videoFx: []
    property var audioFx: []
    onClipChanged: {
        const v = panel.clip.videoEffects || [];
        const a = panel.clip.audioEffects || [];
        if (JSON.stringify(v) !== JSON.stringify(panel.videoFx))
            panel.videoFx = v;
        if (JSON.stringify(a) !== JSON.stringify(panel.audioFx))
            panel.audioFx = a;
    }

    function val(name) {
        const v = panel.video[name] || panel.audio[name];
        return v ? v.value : 0;
    }
    function setting(name, otherwise) {
        const v = panel.set[name];
        return v === undefined || v === null ? otherwise : v;
    }
    function done() { Edit.endGesture(); }
    function has(which) {
        switch (which) {
        case "video": return !!panel.clip.hasVideo;
        case "audio": return !!panel.clip.hasAudio;
        case "effects": return !!panel.clip.id;
        case "transition": return !!panel.into.kind;
        default: return !!panel.clip.id;
        }
    }
    readonly property string shown: panel.has(panel.page) ? panel.page
        : ["video", "audio", "transition", "file"].find(p => panel.has(p)) || ""

    Connections {
        target: Edit
        // Picking a transition is asking about it.
        function onSelectionChanged() {
            if (Edit.inspector.transitionPicked)
                panel.page = "transition";
            else if (panel.page === "transition")
                panel.page = "video";
        }
        function onInspectorRequested() {
            Workspace.openPanel("edit-properties");
            Workspace.activate("edit-properties");
        }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.c.panelBackground
    }
    MouseArea {
        anchors.fill: parent
        onPressed: event => {
            Workspace.focusPanel("edit-properties");
            panel.forceActiveFocus();
            event.accepted = false;
        }
    }

    EditMenus { id: menus; home: panel }

    Text {
        anchors.centerIn: parent
        visible: !panel.any
        text: qsTr("Nothing to inspect")
        font.pixelSize: 11
        color: Theme.c.textMuted
    }

    // ---- what is being looked at, and the pages about it ----
    Text {
        id: heading
        objectName: "inspectorTitle"
        anchors { left: parent.left; right: parent.right; top: parent.top
                  leftMargin: 10; rightMargin: 10; topMargin: 6 }
        visible: panel.any
        text: panel.clip.count > 1 ? qsTr("Multiple clips (%1)").arg(panel.clip.count)
            : qsTr("Timeline - %1").arg(panel.clip.name || panel.into.title || "")
        font.pixelSize: 11
        font.weight: Font.DemiBold
        color: Theme.c.text
        elide: Text.ElideMiddle
    }
    Row {
        id: pages
        anchors { left: parent.left; right: parent.right; top: heading.bottom; topMargin: 6 }
        height: 38
        visible: panel.any

        Repeater {
            model: [
                {id: "video", name: qsTr("Video"), icon: "pool"},
                {id: "audio", name: qsTr("Audio"), icon: "note"},
                {id: "effects", name: qsTr("Effects"), icon: "effects"},
                {id: "transition", name: qsTr("Transition"), icon: "transition"},
                {id: "file", name: qsTr("File"), icon: "index"}
            ]
            delegate: Item {
                id: tab
                required property var modelData
                readonly property bool current: panel.shown === tab.modelData.id
                objectName: "inspector-" + tab.modelData.id
                width: pages.width / 5
                height: pages.height
                enabled: panel.has(tab.modelData.id)
                opacity: tab.enabled ? 1 : 0.35

                EditIcon {
                    anchors { horizontalCenter: parent.horizontalCenter; top: parent.top; topMargin: 3 }
                    name: tab.modelData.icon
                    size: 14
                    color: tab.current ? Theme.c.text : Theme.c.textMuted
                }
                Text {
                    anchors { horizontalCenter: parent.horizontalCenter; bottom: parent.bottom
                              bottomMargin: 4 }
                    text: tab.modelData.name
                    font.pixelSize: 10
                    color: tab.current ? Theme.c.text : Theme.c.textMuted
                }
                Rectangle {
                    anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
                    height: 2
                    visible: tab.current
                    color: Theme.c.accent
                }
                MouseArea {
                    anchors.fill: parent
                    onClicked: panel.page = tab.modelData.id
                }
            }
        }
    }

    Flickable {
        id: scroll

        anchors { left: parent.left; right: parent.right; top: pages.bottom; bottom: parent.bottom }
        visible: panel.any
        clip: true
        contentHeight: body.height + 20
        boundsBehavior: Flickable.StopAtBounds

        NoDragScroll {}

        Column {
            id: body
            width: scroll.width

            Loader {
                width: parent.width
                active: panel.shown !== ""
                sourceComponent: panel.shown === "video" ? videoPage
                               : panel.shown === "audio" ? audioPage
                               : panel.shown === "effects" ? effectsPage
                               : panel.shown === "transition" ? transitionPage : filePage
            }
        }
    }

    component Pair: EditRow {
        id: pair
        property real x1: 0
        property real y1: 0
        property int decimals: 3
        property real pace: 0.01
        property bool linked: false
        property bool canLink: false
        signal moved(real x, real y)
        signal released
        signal linkToggled

        values: panel.video

        Text {
            id: xName
            height: 20
            verticalAlignment: Text.AlignVCenter
            text: "X"; font.pixelSize: 11; color: Theme.c.textMuted
        }
        EditNumber {
            id: xBox
            objectName: "number-" + pair.names[0]
            anchors { left: xName.right; leftMargin: 5 }
            y: 1
            width: Math.max(34, (pair.room.width - 2 * xName.width - 32) / 2)
            value: pair.x1; decimals: pair.decimals; pace: pair.pace
            onMoved: v => pair.moved(v, pair.linked && pair.x1 !== 0 ? pair.y1 * v / pair.x1
                                        : pair.linked ? v : pair.y1)
            onReleased: pair.released()
        }
        EditIcon {
            anchors { left: xBox.right; leftMargin: 4 }
            y: 4
            visible: pair.canLink
            name: "link"; size: 12
            color: pair.linked ? Theme.c.text : Qt.alpha(Theme.c.textMuted, 0.6)
            MouseArea { anchors.fill: parent; anchors.margins: -3; onClicked: pair.linkToggled() }
        }
        Text {
            anchors { right: yBox.left; rightMargin: 5 }
            height: 20
            verticalAlignment: Text.AlignVCenter
            text: "Y"; font.pixelSize: 11; color: Theme.c.textMuted
        }
        EditNumber {
            id: yBox
            objectName: "number-" + pair.names[1]
            anchors.right: parent.right
            y: 1
            width: xBox.width
            value: pair.y1; decimals: pair.decimals; pace: pair.pace
            onMoved: v => pair.moved(pair.linked && pair.y1 !== 0 ? pair.x1 * v / pair.y1
                                     : pair.linked ? v : pair.x1, v)
            onReleased: pair.released()
        }
    }
    component VideoSlide: EditSlideRow {
        id: slide
        values: panel.video
        value: panel.val(slide.names[0])
        onMoved: v => Edit.setParam(slide.names[0], v)
        onReleased: panel.done()
    }
    /// A slider for one of a title's or a generator's own settings.
    component OwnSlide: EditSlideRow {
        id: own
        required property string key
        property real standard: 0
        home: own.standard
        value: Number(panel.setting(own.key, own.standard))
        canReset: true
        changed: panel.set[own.key] !== undefined && panel.set[own.key] !== own.standard
        onResetAsked: Edit.setSetting(own.key, own.standard)
        onMoved: v => Edit.setSetting(own.key, v)
        onReleased: panel.done()
    }
    component OwnColour: EditRow {
        id: ink
        required property string key
        property string standard: "#ffffff"
        readonly property string value: panel.setting(ink.key, ink.standard)
        canReset: true
        changed: ink.value !== ink.standard
        onResetAsked: Edit.setSetting(ink.key, ink.standard)
        Rectangle {
            width: parent.width; height: 18; y: 1; radius: 2
            color: ink.value
            border.width: 1; border.color: Theme.c.border
            MouseArea {
                anchors.fill: parent
                onClicked: {
                    const chosen = ColourDialog.pick(ink.value);
                    if (chosen !== "")
                        Edit.setSetting(ink.key, chosen);
                }
            }
        }
    }
    component Toggle: Rectangle {
        id: knob
        property string icon: ""
        property string letter: ""
        property bool on: false
        property string tip: ""
        signal clicked
        width: 24; height: 18; radius: 2
        color: knob.on ? Theme.c.panelHeaderActive : Theme.c.window
        EditIcon { anchors.centerIn: parent; visible: knob.icon !== ""; name: knob.icon || "plus"
                   size: 12; color: knob.on ? Theme.c.text : Theme.c.textMuted }
        Text { anchors.centerIn: parent; visible: knob.letter !== ""; text: knob.letter
               font.pixelSize: 11; font.bold: true
               color: knob.on ? Theme.c.text : Theme.c.textMuted }
        MouseArea { id: over; anchors.fill: parent; hoverEnabled: true; onClicked: knob.clicked() }
        ToolTipText { text: knob.tip; visible: over.containsMouse && knob.tip !== ""; hoverArea: over }
    }

    component Applied: EditSection {
        id: fx
        required property var effect
        title: fx.effect.name || ""
        canSwitch: true
        canReset: false
        on: fx.effect.enabled === true
        onSwitched: Edit.toggleClipEffect(fx.effect.id)

        Row {
            x: 10
            spacing: 2
            EditButton { icon: "up"; iconSize: 12; tip: qsTr("Earlier")
                         onClicked: Edit.moveClipEffect(fx.effect.id, -1) }
            EditButton { icon: "down"; iconSize: 12; tip: qsTr("Later")
                         onClicked: Edit.moveClipEffect(fx.effect.id, 1) }
            EditButton { objectName: "removeEffect"; icon: "trash"; iconSize: 12
                         tip: qsTr("Remove")
                         onClicked: Edit.removeClipEffect(fx.effect.id) }
        }
        Repeater {
            model: fx.effect.type ? Document.clipEffectFields(fx.effect.type, fx.effect.params) : []
            delegate: FilterSetting {
                required property var modelData
                width: fx.width
                field: modelData
                onCommitted: value => Edit.setClipEffectParam(fx.effect.id, modelData.key, value)
            }
        }
    }
    component Fact: Item {
        id: fact
        property string label
        property string value
        width: parent ? parent.width : 0
        height: 20
        visible: fact.value !== ""
        Text {
            anchors { left: parent.left; leftMargin: 8; verticalCenter: parent.verticalCenter }
            width: 92; horizontalAlignment: Text.AlignRight
            text: fact.label; font.pixelSize: 11; color: Theme.c.textMuted
        }
        Text {
            anchors { left: parent.left; leftMargin: 110; right: parent.right; rightMargin: 10
                      verticalCenter: parent.verticalCenter }
            text: fact.value; font.pixelSize: 11; color: Theme.c.text; elide: Text.ElideMiddle
        }
    }

    // ---- video ---------------------------------------------------------------------------
    Component {
        id: videoPage

        Column {
            width: parent ? parent.width : 0

            // What a title says comes first: it is what a title is for.
            Loader {
                width: parent.width
                active: panel.generator === "text"
                visible: active
                sourceComponent: titleSettings
            }
            Loader {
                width: parent.width
                active: panel.generator === "solid" || panel.generator === "gradient"
                visible: active
                sourceComponent: colourSettings
            }

            EditSection {
                title: qsTr("Composite")
                names: ["opacity"]
                values: panel.video
                canSwitch: true
                on: !panel.clip.bypassComposite
                onSwitched: on => Edit.setBypass("composite", !on)

                EditRow {
                    label: qsTr("Composite Mode")
                    canReset: true
                    changed: panel.clip.blend !== "normal"
                    onResetAsked: Edit.setBlend("normal")
                    EditDrop {
                        objectName: "compositeMode"
                        width: parent.width; y: 0
                        boxed: true
                        text: panel.titled(panel.clip.blend || "normal")
                        onPressed: menus.show(this, 0, height, Edit.blendModes().map(m => ({
                            text: panel.titled(m), checked: panel.clip.blend === m,
                            action: () => Edit.setBlend(m)})))
                    }
                }
                VideoSlide {
                    label: qsTr("Opacity"); names: ["opacity"]; from: 0; to: 100; home: 100
                }
            }

            EditSection {
                title: qsTr("Transform")
                visible: panel.generator !== "adjustment"
                names: ["zoom_x", "zoom_y", "pos_x", "pos_y", "rotation", "anchor_x", "anchor_y"]
                values: panel.video
                canSwitch: true
                on: !panel.clip.bypassTransform
                onSwitched: on => Edit.setBypass("transform", !on)

                Pair {
                    label: qsTr("Zoom"); names: ["zoom_x", "zoom_y"]
                    x1: panel.val("zoom_x"); y1: panel.val("zoom_y"); pace: 0.005
                    canLink: true
                    linked: panel.zoomLinked
                    onLinkToggled: panel.zoomLinked = !panel.zoomLinked
                    onMoved: (x, y) => Edit.setParams({zoom_x: x, zoom_y: y})
                    onReleased: panel.done()
                }
                Pair {
                    label: qsTr("Position"); names: ["pos_x", "pos_y"]
                    x1: panel.val("pos_x"); y1: panel.val("pos_y"); pace: 1
                    onMoved: (x, y) => Edit.setParams({pos_x: x, pos_y: y})
                    onReleased: panel.done()
                }
                VideoSlide {
                    label: qsTr("Rotation Angle"); names: ["rotation"]
                    from: -180; to: 180; origin: 0; home: 0; decimals: 3
                    minimum: -3600; maximum: 3600; pace: 0.5
                }
                Pair {
                    label: qsTr("Anchor Point"); names: ["anchor_x", "anchor_y"]
                    x1: panel.val("anchor_x"); y1: panel.val("anchor_y"); pace: 1
                    onMoved: (x, y) => Edit.setParams({anchor_x: x, anchor_y: y})
                    onReleased: panel.done()
                }
                EditRow {
                    label: qsTr("Flip")
                    canReset: true
                    changed: !!panel.clip.flipX || !!panel.clip.flipY
                    onResetAsked: Edit.setFlip(false, false)
                    Row {
                        spacing: 6; y: 1
                        Toggle {
                            objectName: "flipX"
                            icon: "flip-h"; on: !!panel.clip.flipX; tip: qsTr("Left to right")
                            onClicked: Edit.setFlip(!panel.clip.flipX, !!panel.clip.flipY)
                        }
                        Toggle {
                            icon: "flip-v"; on: !!panel.clip.flipY; tip: qsTr("Upside down")
                            onClicked: Edit.setFlip(!!panel.clip.flipX, !panel.clip.flipY)
                        }
                    }
                }
            }

            EditSection {
                id: cropping
                title: qsTr("Cropping")
                visible: panel.generator !== "adjustment"
                names: ["crop_left", "crop_right", "crop_top", "crop_bottom", "crop_soft"]
                values: panel.video
                canSwitch: true
                on: !panel.clip.bypassCrop
                onSwitched: on => Edit.setBypass("crop", !on)
                readonly property real wide: panel.clip.frameWidth || 1920
                readonly property real tall: panel.clip.frameHeight || 1080

                VideoSlide { label: qsTr("Crop Left"); names: ["crop_left"]; to: cropping.wide }
                VideoSlide { label: qsTr("Crop Right"); names: ["crop_right"]; to: cropping.wide }
                VideoSlide { label: qsTr("Crop Top"); names: ["crop_top"]; to: cropping.tall }
                VideoSlide { label: qsTr("Crop Bottom"); names: ["crop_bottom"]; to: cropping.tall }
                VideoSlide { label: qsTr("Softness"); names: ["crop_soft"]; to: 200; maximum: 500 }
            }

            Loader {
                width: parent.width
                active: panel.generator === "" || panel.generator === "timeline"
                visible: active
                sourceComponent: speedSettings
            }
        }
    }
    property bool zoomLinked: true
    function titled(id) {
        return id.split("-").map(w => w.charAt(0).toUpperCase() + w.slice(1)).join(" ");
    }

    Component {
        id: speedSettings

        EditSection {
            title: qsTr("Speed Change")
            canReset: true
            onResetAsked: Edit.resetSpeed()

            readonly property real speed: panel.clip.speed === undefined ? 100 : panel.clip.speed

            EditRow {
                label: qsTr("Direction")
                Row {
                    spacing: 6; y: 1
                    Toggle {
                        icon: "play"; tip: qsTr("Forwards"); on: (panel.clip.speed || 0) > 0
                        onClicked: Edit.changeSpeed(Math.abs(panel.clip.speed) || 100, false, false)
                    }
                    Toggle {
                        objectName: "speedReverse"
                        icon: "reverse"; tip: qsTr("Backwards"); on: (panel.clip.speed || 0) < 0
                        onClicked: Edit.changeSpeed(Math.abs(panel.clip.speed) || 100, false, true)
                    }
                    Toggle {
                        icon: "stop"; tip: qsTr("Hold this frame"); on: panel.clip.speed === 0
                        onClicked: Edit.perform("freeze")
                    }
                }
            }
            EditSlideRow {
                label: qsTr("Speed %")
                from: 10; to: 400; home: 100; origin: 100
                minimum: 1; maximum: 10000; pace: 1
                value: typed >= 0 ? typed : Math.abs(panel.clip.speed || 0)
                // Made when let go: changing a clip's length on every pixel of a drag would
                // move everything after it back and forth as it went.
                property real typed: -1
                enabled: panel.clip.speed !== 0
                onMoved: v => typed = v
                onReleased: {
                    if (typed >= 0)
                        Edit.changeSpeed(typed, panel.rippleSpeed, panel.clip.speed < 0);
                    typed = -1;
                }
            }
            EditRow {
                label: qsTr("Ripple Sequence")
                Toggle {
                    y: 1
                    icon: "ripple-overwrite"; on: panel.rippleSpeed
                    tip: qsTr("Move what comes after to fit the clip's new length")
                    onClicked: panel.rippleSpeed = !panel.rippleSpeed
                }
            }
            // A stretch each, from its point to the next one.
            Repeater {
                model: (panel.clip.speedPoints || []).length

                delegate: EditRow {
                    id: point
                    required property int index
                    readonly property var at: (panel.clip.speedPoints || [])[point.index] || ({})
                    label: point.at.code || ""

                    EditNumber {
                        objectName: "speedPoint"
                        y: 1
                        width: 70
                        decimals: 0; suffix: "%"; pace: 1; minimum: -10000; maximum: 10000
                        value: point.at.speed || 0
                        onMoved: v => Edit.setSpeedPoint(point.at.frame, v)
                        onReleased: panel.done()
                    }
                    EditButton {
                        objectName: "removeSpeedPoint"
                        visible: point.index > 0
                        x: 76
                        icon: "trash"; iconSize: 12; tip: qsTr("Remove the speed point")
                        onClicked: Edit.removeSpeedPoint(point.at.frame)
                    }
                }
            }
            EditRow {
                label: qsTr("Speed Point")
                Toggle {
                    objectName: "addSpeedPoint"
                    y: 1
                    icon: "plus"; tip: qsTr("Give the clip another speed from the playhead on")
                    onClicked: Edit.addSpeedPoint()
                }
            }
        }
    }
    property bool rippleSpeed: false

    Component {
        id: colourSettings

        EditSection {
            title: panel.generator === "solid" ? qsTr("Solid Color") : qsTr("Colors")
            canReset: false

            OwnColour { label: qsTr("Color"); key: "color"; standard: "#000000" }
            OwnColour { visible: panel.generator === "gradient"; label: qsTr("Top Right")
                        key: "color2"; standard: "#ffffff" }
            OwnColour { visible: panel.generator === "gradient"; label: qsTr("Bottom Left")
                        key: "color3"; standard: "#000000" }
            OwnColour { visible: panel.generator === "gradient"; label: qsTr("Bottom Right")
                        key: "color4"; standard: "#ffffff" }
        }
    }

    Component {
        id: titleSettings

        Column {
            width: parent ? parent.width : 0

            EditSection {
                title: qsTr("Rich Text")
                canReset: false

                Rectangle {
                    x: 10
                    width: parent.width - 20
                    height: 84
                    radius: 2
                    color: Theme.c.window
                    border.width: text.activeFocus ? 1 : 0
                    border.color: Theme.c.accent
                    clip: true

                    TextEdit {
                        id: text
                        objectName: "titleText"
                        anchors { fill: parent; margins: 6 }
                        color: Theme.c.text
                        font.pixelSize: 12
                        wrapMode: TextEdit.Wrap
                        selectByMouse: true
                        selectionColor: Theme.c.accent
                        property string clipId: ""
                        function read() {
                            // Not while it is being typed in, or the cursor would jump.
                            const other = text.clipId !== panel.clip.id;
                            if (text.activeFocus && !other)
                                return;
                            text.clipId = panel.clip.id || "";
                            text.text = panel.setting("text", "");
                        }
                        Component.onCompleted: text.read()
                        onTextChanged: if (text.activeFocus && text.clipId === panel.clip.id)
                                           Edit.setSetting("text", text.text)
                        onActiveFocusChanged: if (!text.activeFocus) panel.done()
                        Keys.onEscapePressed: panel.forceActiveFocus()
                        Connections {
                            target: panel
                            function onClipChanged() { text.read(); }
                        }
                    }
                }
                EditRow {
                    label: qsTr("Font Family")
                    EditDrop {
                        width: parent.width; boxed: true
                        text: panel.setting("font", "Inter")
                        onPressed: fonts.open = !fonts.open
                    }
                }
                Rectangle {
                    id: fonts
                    property bool open: false
                    x: 10
                    visible: open
                    width: parent.width - 20
                    height: open ? 150 : 0
                    color: Theme.c.window
                    ListView {
                        anchors.fill: parent
                        clip: true
                        model: fonts.open ? Qt.fontFamilies() : []
                        boundsBehavior: Flickable.StopAtBounds
                        delegate: Text {
                            id: face
                            required property string modelData
                            width: ListView.view.width
                            height: 22
                            leftPadding: 8
                            verticalAlignment: Text.AlignVCenter
                            text: face.modelData
                            font.family: face.modelData
                            font.pixelSize: 12
                            color: Theme.c.text
                            elide: Text.ElideRight
                            MouseArea {
                                anchors.fill: parent
                                onClicked: {
                                    Edit.setSetting("font", face.modelData);
                                    fonts.open = false;
                                }
                            }
                        }
                    }
                }
                EditRow {
                    label: qsTr("Font Style")
                    Row {
                        spacing: 6; y: 1
                        Toggle { letter: "B"; on: !!panel.setting("bold", false)
                                 onClicked: Edit.setSetting("bold", !panel.setting("bold", false)) }
                        Toggle { letter: "I"; on: !!panel.setting("italic", false)
                                 onClicked: Edit.setSetting("italic", !panel.setting("italic", false)) }
                        Toggle { letter: "U"; on: !!panel.setting("underline", false)
                                 onClicked: Edit.setSetting("underline", !panel.setting("underline", false)) }
                    }
                }
                OwnColour { label: qsTr("Color"); key: "color" }
                OwnSlide { label: qsTr("Size"); key: "size"; standard: 96; from: 8; to: 400
                           decimals: 0; maximum: 2000 }
                OwnSlide { label: qsTr("Tracking"); key: "tracking"; from: -20; to: 60; origin: 0
                           decimals: 1; minimum: -100; maximum: 500 }
                OwnSlide { label: qsTr("Line Spacing"); key: "leading"; standard: 1; from: 0.5; to: 3 }
                EditRow {
                    label: qsTr("Alignment")
                    Row {
                        spacing: 6; y: 1
                        Repeater {
                            model: [["left", "L"], ["center", "C"], ["right", "R"]]
                            delegate: Toggle {
                                required property var modelData
                                letter: modelData[1]
                                on: panel.setting("align", "center") === modelData[0]
                                onClicked: Edit.setSetting("align", modelData[0])
                            }
                        }
                    }
                }
                OwnSlide { label: qsTr("Position X"); key: "x"; standard: 0.5; origin: 0.5; decimals: 3
                           minimum: -1; maximum: 2 }
                OwnSlide { label: qsTr("Position Y"); key: "y"; standard: 0.5; origin: 0.5; decimals: 3
                           minimum: -1; maximum: 2 }
            }
            EditSection {
                title: qsTr("Drop Shadow")
                canReset: false
                open: Number(panel.setting("shadow", 0)) > 0
                OwnSlide { label: qsTr("Opacity"); key: "shadow" }
                OwnColour { label: qsTr("Color"); key: "shadow_color"; standard: "#000000" }
                OwnSlide { label: qsTr("Offset"); key: "shadow_offset"; standard: 4; to: 60 }
                OwnSlide { label: qsTr("Blur"); key: "shadow_blur"; standard: 8; to: 80 }
            }
            EditSection {
                title: qsTr("Stroke")
                canReset: false
                open: Number(panel.setting("stroke", 0)) > 0
                OwnSlide { label: qsTr("Size"); key: "stroke"; to: 40 }
                OwnColour { label: qsTr("Color"); key: "stroke_color"; standard: "#000000" }
            }
            EditSection {
                title: qsTr("Background")
                canReset: false
                open: Number(panel.setting("background", 0)) > 0
                OwnSlide { label: qsTr("Opacity"); key: "background" }
                OwnColour { label: qsTr("Color"); key: "background_color"; standard: "#000000" }
                OwnSlide { label: qsTr("Corner Radius"); key: "corner"; to: 100; decimals: 0 }
            }
        }
    }

    // ---- audio ---------------------------------------------------------------------------
    Component {
        id: audioPage

        Column {
            width: parent ? parent.width : 0

            EditSection {
                title: qsTr("Volume")
                names: ["volume"]
                values: panel.audio
                canSwitch: true
                on: !panel.clip.bypassAudio
                onSwitched: on => Edit.setBypass("audio", !on)
                EditSlideRow {
                    label: qsTr("Volume"); names: ["volume"]; values: panel.audio
                    from: -60; to: 30; origin: 0; home: 0
                    minimum: -100; pace: 0.1
                    value: panel.val("volume")
                    onMoved: v => Edit.setParam("volume", v)
                    onReleased: panel.done()
                }
            }
            EditSection {
                title: qsTr("Pan")
                names: ["pan"]
                values: panel.audio
                EditSlideRow {
                    label: qsTr("Pan"); names: ["pan"]; values: panel.audio
                    from: -100; to: 100; origin: 0; home: 0; pace: 0.5
                    value: panel.val("pan")
                    onMoved: v => Edit.setParam("pan", v)
                    onReleased: panel.done()
                }
            }
            Loader {
                width: parent.width
                active: panel.generator === "" || panel.generator === "timeline"
                visible: active
                sourceComponent: speedSettings
            }
        }
    }

    // ---- effects -------------------------------------------------------------------------
    Component {
        id: effectsPage

        Column {
            id: list
            width: parent ? parent.width : 0

            Repeater {
                model: panel.videoFx
                delegate: Applied { required property var modelData; effect: modelData }
            }
            Repeater {
                model: panel.audioFx
                delegate: Applied { required property var modelData; effect: modelData }
            }
            Text {
                visible: panel.videoFx.length + panel.audioFx.length === 0
                width: list.width
                topPadding: 24
                leftPadding: 20; rightPadding: 20
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                text: qsTr("No effects on this clip. Drag one here from the Effects Library, or "
                           + "double-click it there.")
                font.pixelSize: 11
                color: Theme.c.textMuted
            }
        }
    }

    // ---- transition ----------------------------------------------------------------------
    Component {
        id: transitionPage

        EditSection {
            title: panel.into.title || ""
            canReset: false

            EditRow {
                label: qsTr("Transition Type")
                EditDrop {
                    objectName: "transitionKind"
                    width: parent.width; boxed: true
                    text: panel.into.title || ""
                    onPressed: menus.show(this, 0, height, Edit.library()
                        .filter(e => e.kind === "transition").map(e => ({
                            text: e.title, checked: panel.into.kind === e.type,
                            action: () => Edit.setTransitionKind(e.type)})))
                }
            }
            EditRow {
                label: qsTr("Duration")
                EditNumber {
                    id: secs
                    objectName: "transitionSeconds"
                    y: 1; width: (parent.width - 8) / 2
                    value: panel.into.seconds || 0; decimals: 2; minimum: 0.01; maximum: 60
                    suffix: qsTr(" sec")
                    onMoved: v => Edit.setTransitionLength(Math.round(v * Edit.fps))
                    onReleased: panel.done()
                }
                EditNumber {
                    y: 1; width: secs.width; anchors.right: parent.right
                    value: panel.into.frames || 0; decimals: 0; minimum: 1; maximum: 10000; pace: 0.25
                    suffix: qsTr(" frames")
                    onMoved: v => Edit.setTransitionLength(Math.round(v))
                    onReleased: panel.done()
                }
            }
            EditRow {
                label: qsTr("Alignment")
                EditDrop {
                    width: parent.width; boxed: true
                    readonly property var names: ({"end": qsTr("End On Edit"),
                        "centre": qsTr("Center On Edit"), "start": qsTr("Start On Edit")})
                    text: names[panel.into.align] || ""
                    onPressed: menus.show(this, 0, height, ["end", "centre", "start"].map(a => ({
                        text: names[a], checked: panel.into.align === a,
                        action: () => Edit.setTransitionAlign(a)})))
                }
            }
        }
    }

    // ---- file ----------------------------------------------------------------------------
    Component {
        id: filePage

        Column {
            width: parent ? parent.width : 0
            readonly property var file: panel.clip.file || ({})

            EditSection {
                title: qsTr("Clip Details")
                canReset: false
                Fact { label: qsTr("Name"); value: panel.clip.name || "" }
                Fact { label: qsTr("Start"); value: panel.clip.start || "" }
                Fact { label: qsTr("End"); value: panel.clip.end || "" }
                Fact { label: qsTr("Duration"); value: panel.clip.length || "" }
                Fact { label: qsTr("Source Start"); value: panel.generator === "" ? panel.clip.sourceIn || "" : "" }
                Fact { label: qsTr("Video Codec"); value: file.codec || "" }
                Fact { label: qsTr("Resolution"); value: file.size && file.size.width > 0 ? file.size.width + " × " + file.size.height : "" }
                Fact { label: qsTr("Audio Codec"); value: file.audioCodec || "" }
                Fact { label: qsTr("File"); value: panel.clip.source || "" }
            }
            EditSection {
                title: qsTr("Metadata")
                canReset: false
                EditRow {
                    label: qsTr("Clip Color")
                    EditDrop {
                        width: parent.width; boxed: true
                        text: qsTr("Choose")
                        onPressed: menus.show(this, 0, height, [{text: qsTr("Clear Color"),
                            action: () => Edit.setClipColor(0)}].concat(
                                menus.palette(menus.clipColors, 0, c => Edit.setClipColor(c))))
                    }
                }
                EditRow {
                    label: qsTr("Enabled")
                    Toggle {
                        y: 1; letter: panel.clip.enabled ? "✓" : ""; on: !!panel.clip.enabled
                        onClicked: Edit.perform("enable")
                    }
                }
            }
        }
    }
}
