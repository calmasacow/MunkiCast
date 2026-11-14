// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "replaywebsocket.hpp"

namespace munkicast::ui {
WebsocketServer* WebsocketServer::create(QQmlEngine*, QJSEngine*) {
    return new WebsocketServer;
}

void WebsocketServer::initialize(Preview&, Document&, const std::filesystem::path&, bool,
                                 Shortcuts*) {
    error_ = QStringLiteral("OBS WebSocket is unavailable in the Windows MVP");
    emit changed();
}

bool WebsocketServer::apply(bool enabled, int port, const QString& password) {
    return applyMode(enabled, port, password, mode_);
}

bool WebsocketServer::applyMode(bool enabled, int, const QString&, const QString&) {
    if (enabled)
        error_ = QStringLiteral("OBS WebSocket is unavailable in the Windows MVP");
    emit changed();
    return !enabled;
}
} // namespace munkicast::ui
