// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The media pool as the Media page has it: the same one, with room for it.
MediaPool {
    panelId: "media-table"
    roomForMore: true
}
