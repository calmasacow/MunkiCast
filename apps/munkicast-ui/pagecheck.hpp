// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <functional>

class QQuickItem;
class QQuickWindow;

namespace munkicast::ui {
class Document;
class Preferences;
class Preview;
class Workspace;

/// Something in the Preferences window, by its object name. It is found through the picture, not
/// the object tree, because the page a category shows is made when it is turned to.
QQuickItem* preference_item(QQuickWindow* window, const char* name);

/// The `--check` of what each page's menus hold, which panels it takes, and Preferences.
void check_pages(QQuickWindow* window, Workspace& workspace, Document& document,
                 Preferences& preferences, const QString& shots, const std::function<void()>& settle,
                 const std::function<void(bool, const char*)>& report);

/// The New Canvas dialog: what it asks, and that only its box connects anything.
void check_new_canvas(QQuickWindow* window, Workspace& workspace, Document& document,
                      const QString& shots, const std::function<void(int)>& pump,
                      const std::function<void(bool, const char*)>& report);

/// The `--check` of the Encoder Flow page's recorders: a second one, for a second canvas, both
/// written at once; and what is said when a project's encoder is not on this computer.
void check_recorders(QQuickWindow* window, Workspace& workspace, Document& document,
                     Preview& preview, const QString& shots, const std::function<void(int)>& pump,
                     const std::function<void(bool, const char*)>& report);

#ifdef __APPLE__
/// The `--check --check-menus` of the menu bar at the top of the screen, on the cocoa platform.
void check_native_menus(QQuickWindow* window, Workspace& workspace, Document& document,
                        const std::function<void(bool, const char*)>& report);
#endif
} // namespace munkicast::ui
