// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The box round a clip in the Timeline viewer: dragged to move it, by its corners and sides
/// to size it, and by the handle over it to turn it. In crop mode the sides crop instead.
Item {
    id: overlay

    /// Where the timeline's picture is, in this item, and how big a timeline pixel is there.
    required property rect picture
    required property real factor
    required property var clip
    property string mode: "transform"

    readonly property var v: overlay.clip.video || ({})
    function val(name) { return overlay.v[name] ? overlay.v[name].value : 0; }

    readonly property real anchorX: overlay.val("anchor_x")
    readonly property real anchorY: overlay.val("anchor_y")
    readonly property real zoomX: overlay.val("zoom_x")
    readonly property real zoomY: overlay.val("zoom_y")
    /// The point the clip turns and grows about.
    readonly property point pivot: Qt.point(
        overlay.picture.x + overlay.picture.width / 2
            + (overlay.val("pos_x") + overlay.anchorX) * overlay.factor,
        overlay.picture.y + overlay.picture.height / 2
            - (overlay.val("pos_y") + overlay.anchorY) * overlay.factor)

    Item {
        id: frame

        objectName: "transformBox"
        width: overlay.clip.frameWidth * overlay.zoomX * overlay.factor
        height: overlay.clip.frameHeight * overlay.zoomY * overlay.factor
        x: overlay.pivot.x - pin.x
        y: overlay.pivot.y - pin.y
        readonly property point pin: Qt.point(
            width / 2 + overlay.anchorX * overlay.zoomX * overlay.factor,
            height / 2 - overlay.anchorY * overlay.zoomY * overlay.factor)
        transform: Rotation {
            origin.x: frame.pin.x
            origin.y: frame.pin.y
            angle: -overlay.val("rotation")
        }

        readonly property real sx: overlay.zoomX * overlay.factor
        readonly property real sy: overlay.zoomY * overlay.factor
        readonly property bool cropping: overlay.mode === "crop"

        Rectangle {
            anchors.fill: parent
            color: "transparent"
            border.width: 1
            border.color: frame.cropping ? "#7a7a80" : "#e8e8ea"
        }
        Rectangle {
            id: cropped
            visible: frame.cropping
            x: overlay.val("crop_left") * frame.sx
            y: overlay.val("crop_top") * frame.sy
            width: Math.max(1, frame.width - x - overlay.val("crop_right") * frame.sx)
            height: Math.max(1, frame.height - y - overlay.val("crop_bottom") * frame.sy)
            color: "transparent"
            border.width: 1
            border.color: "#e8e8ea"
        }

        MouseArea {
            id: body

            property point from
            property real x0: 0
            property real y0: 0

            anchors.fill: parent
            enabled: !frame.cropping
            cursorShape: Qt.SizeAllCursor
            preventStealing: true
            onPressed: event => {
                body.from = body.mapToItem(overlay, event.x, event.y);
                body.x0 = overlay.val("pos_x");
                body.y0 = overlay.val("pos_y");
            }
            onPositionChanged: event => {
                if (!body.pressed)
                    return;
                const at = body.mapToItem(overlay, event.x, event.y);
                let dx = (at.x - body.from.x) / overlay.factor;
                let dy = (at.y - body.from.y) / overlay.factor;
                // Shift keeps it to one direction, the one it has gone furthest in.
                if (event.modifiers & Qt.ShiftModifier) {
                    if (Math.abs(dx) > Math.abs(dy)) dy = 0; else dx = 0;
                }
                Edit.setParams({pos_x: body.x0 + dx, pos_y: body.y0 - dy});
            }
            onReleased: Edit.endGesture()
        }

        component Grip: Rectangle {
            id: grip

            /// -1, 0 or 1: which way from the middle this one is.
            property int gx: 0
            property int gy: 0
            readonly property Item box: frame.cropping ? cropped : frame

            objectName: "transformGrip" + grip.gx + grip.gy
            visible: !frame.cropping || (grip.gx === 0) !== (grip.gy === 0)
            x: (frame.cropping ? cropped.x : 0) + grip.box.width * (grip.gx + 1) / 2 - 4
            y: (frame.cropping ? cropped.y : 0) + grip.box.height * (grip.gy + 1) / 2 - 4
            width: 8
            height: 8
            color: "#f4f4f6"
            border.width: 1
            border.color: "#303034"

            MouseArea {
                id: hold

                property real zx: 1
                property real zy: 1
                property real reach: 1
                property point began
                property real crop0: 0

                anchors.fill: parent
                anchors.margins: -5
                preventStealing: true
                cursorShape: grip.gx === 0 ? Qt.SizeVerCursor
                           : grip.gy === 0 ? Qt.SizeHorCursor
                           : grip.gx === grip.gy ? Qt.SizeFDiagCursor : Qt.SizeBDiagCursor

                /// How far the pointer is from the pivot along the clip's own axes.
                function along(event) {
                    const p = hold.mapToItem(overlay, event.x, event.y);
                    const a = overlay.val("rotation") * Math.PI / 180;
                    const dx = p.x - overlay.pivot.x;
                    const dy = p.y - overlay.pivot.y;
                    return Qt.point(dx * Math.cos(a) - dy * Math.sin(a),
                                    dx * Math.sin(a) + dy * Math.cos(a));
                }
                readonly property string cropName: grip.gx < 0 ? "crop_left"
                    : grip.gx > 0 ? "crop_right" : grip.gy < 0 ? "crop_top" : "crop_bottom"

                onPressed: event => {
                    hold.began = hold.along(event);
                    hold.zx = overlay.zoomX;
                    hold.zy = overlay.zoomY;
                    hold.reach = Math.hypot(hold.began.x, hold.began.y);
                    if (frame.cropping)
                        hold.crop0 = overlay.val(hold.cropName);
                }
                onPositionChanged: event => {
                    if (!hold.pressed)
                        return;
                    const now = hold.along(event);
                    if (frame.cropping) {
                        const by = grip.gx !== 0 ? (now.x - hold.began.x) / frame.sx * -grip.gx
                                                 : (now.y - hold.began.y) / frame.sy * -grip.gy;
                        Edit.setParam(hold.cropName, Math.max(0, hold.crop0 + by));
                    } else if (grip.gx !== 0 && grip.gy !== 0) {
                        const k = Math.hypot(now.x, now.y) / Math.max(1, hold.reach);
                        Edit.setParams({zoom_x: hold.zx * k, zoom_y: hold.zy * k});
                    } else if (grip.gx !== 0) {
                        Edit.setParam("zoom_x", hold.zx * Math.max(0, now.x / hold.began.x));
                    } else {
                        Edit.setParam("zoom_y", hold.zy * Math.max(0, now.y / hold.began.y));
                    }
                }
                onReleased: Edit.endGesture()
            }
        }
        Grip { gx: -1; gy: -1 }
        Grip { gx: 0; gy: -1 }
        Grip { gx: 1; gy: -1 }
        Grip { gx: -1; gy: 0 }
        Grip { gx: 1; gy: 0 }
        Grip { gx: -1; gy: 1 }
        Grip { gx: 0; gy: 1 }
        Grip { gx: 1; gy: 1 }

        // The pivot, and the handle that turns the clip about it.
        Rectangle {
            visible: !frame.cropping
            x: frame.pin.x - 4
            y: frame.pin.y - 4
            width: 8
            height: 8
            radius: 4
            color: "transparent"
            border.width: 1
            border.color: "#f4f4f6"
        }
        Rectangle {
            visible: !frame.cropping
            x: frame.pin.x - 0.5
            y: turner.y + 8
            width: 1
            height: Math.max(0, frame.pin.y - 4 - y)
            color: "#a0a0a4"
        }
        Rectangle {
            id: turner

            objectName: "transformTurn"
            visible: !frame.cropping
            x: frame.pin.x - 4
            y: frame.pin.y - Math.min(56, Math.max(24, frame.height * 0.3)) - 4
            width: 8
            height: 8
            radius: 4
            color: "#f4f4f6"
            border.width: 1
            border.color: "#303034"

            MouseArea {
                id: turn

                property real angle0: 0
                property real held: 0

                anchors.fill: parent
                anchors.margins: -6
                preventStealing: true
                cursorShape: Qt.PointingHandCursor
                function bearing(event) {
                    const p = turn.mapToItem(overlay, event.x, event.y);
                    return Math.atan2(overlay.pivot.y - p.y, p.x - overlay.pivot.x) * 180 / Math.PI;
                }
                onPressed: event => {
                    turn.held = turn.bearing(event);
                    turn.angle0 = overlay.val("rotation");
                }
                onPositionChanged: event => {
                    if (!turn.pressed)
                        return;
                    let by = turn.bearing(event) - turn.held;
                    by = ((by + 540) % 360) - 180;
                    let to = turn.angle0 + by;
                    if (event.modifiers & Qt.ShiftModifier)
                        to = Math.round(to / 15) * 15;
                    Edit.setParam("rotation", to);
                }
                onReleased: Edit.endGesture()
            }
        }
    }
}
