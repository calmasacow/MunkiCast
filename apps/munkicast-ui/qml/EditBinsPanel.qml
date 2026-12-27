// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The media pool as the Edit page has it, with the project's timelines under it.
MediaPool {
    panelId: "edit-bins"
    withTimelines: true
}
