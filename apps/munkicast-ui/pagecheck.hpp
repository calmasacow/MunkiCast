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
class Workspace;

/// Something in the Preferences window, by its object name. It is found through the picture, not
/// the object tree, because the page a category shows is made when it is turned to.
QQuickItem* preference_item(QQuickWindow* window, const char* name);

/// The `--check` of what each page's menus hold, which panels it takes, and Preferences.
void check_pages(QQuickWindow* window, Workspace& workspace, Document& document,
                 Preferences& preferences, const QString& shots, const std::function<void()>& settle,
                 const std::function<void(bool, const char*)>& report);
} // namespace munkicast::ui
