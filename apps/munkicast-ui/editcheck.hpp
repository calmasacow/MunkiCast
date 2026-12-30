// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
class QQmlEngine;
class QQuickWindow;
class QString;

namespace munkicast::ui {

/// Work the Edit page the way an editor does, with a mouse and a keyboard, in a scratch project.
/// Captures go into `shots` if it is not empty. Returns how many things were wrong.
[[nodiscard]] int check_edit_page(QQmlEngine& engine, QQuickWindow& window, const QString& shots);

/// The same for the Media page.
int check_media_page(QQmlEngine& engine, QQuickWindow& window, const QString& shots);
int check_profiles(QQmlEngine& engine, QQuickWindow& window, const QString& shots);

} // namespace munkicast::ui
