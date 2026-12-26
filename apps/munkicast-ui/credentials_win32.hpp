// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QString>
// clang-format off
#include <windows.h>
#include <wincred.h>
// clang-format on

namespace munkicast::ui {
inline QString stream_key_target(const QString& ref) {
    return QStringLiteral("MunkiCast/stream-key/") + ref;
}

inline bool store_stream_key(const QString& ref, const QByteArray& secret, QString& error) {
    if (ref.isEmpty() || ref.size() > 512 || ref.contains(QChar::Null) || secret.isEmpty() ||
        secret.size() > CRED_MAX_CREDENTIAL_BLOB_SIZE || secret.contains('\0')) {
        error = QStringLiteral(
            "Invalid stream key reference or key exceeds the Windows credential limit.");
        return false;
    }
    auto target = stream_key_target(ref).toStdWString();
    CREDENTIALW entry{};
    entry.Type = CRED_TYPE_GENERIC;
    entry.TargetName = target.data();
    entry.CredentialBlobSize = static_cast<DWORD>(secret.size());
    entry.CredentialBlob = reinterpret_cast<BYTE*>(const_cast<char*>(secret.constData()));
    entry.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (!CredWriteW(&entry, 0)) {
        error = QStringLiteral("Windows Credential Manager could not save the stream key (%1).")
                    .arg(GetLastError());
        return false;
    }
    return true;
}

inline QByteArray read_stream_key(const QString& ref, QString& error) {
    if (ref.isEmpty() || ref.size() > 512 || ref.contains(QChar::Null)) {
        error = QStringLiteral("Invalid stream key reference.");
        return {};
    }
    const auto target = stream_key_target(ref).toStdWString();
    PCREDENTIALW entry = nullptr;
    if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &entry)) {
        error = QStringLiteral("Windows Credential Manager could not read the stream key (%1).")
                    .arg(GetLastError());
        return {};
    }
    QByteArray secret;
    if (entry->CredentialBlob && entry->CredentialBlobSize <= CRED_MAX_CREDENTIAL_BLOB_SIZE)
        secret = QByteArray(reinterpret_cast<const char*>(entry->CredentialBlob),
                            entry->CredentialBlobSize);
    if (entry->CredentialBlob)
        SecureZeroMemory(entry->CredentialBlob, entry->CredentialBlobSize);
    CredFree(entry);
    if (secret.isEmpty())
        error = QStringLiteral("The saved stream key is empty or invalid.");
    return secret;
}
} // namespace munkicast::ui
