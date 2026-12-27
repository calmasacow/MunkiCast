// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import MunkiCast

/// The Media page's viewer: the Edit page's Source viewer, on the same clip with the same marks,
/// so that what is marked here is ready to be cut in there.
EditSourcePanel {
    panelId: "media-player"
}
