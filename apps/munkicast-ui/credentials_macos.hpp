// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QString>

namespace munkicast::ui {

/// The self-check stands a script in for the keychain, so that it never touches the real one.
inline bool g_key_helper = false;

/// Both can wait on macOS asking for permission or a password: never on the interface thread.
bool store_stream_key(const QString& ref, const QByteArray& secret, QString& error);
QByteArray read_stream_key(const QString& ref, QString& error);

} // namespace munkicast::ui
