// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Stream keys in the login keychain. macOS ties each one to the program that saved it.

#include "credentials_macos.hpp"

#include <Security/Security.h>
#undef nil

#include <memory>
#include <type_traits>

namespace munkicast::ui {
namespace {

struct Release {
    void operator()(CFTypeRef held) const { CFRelease(held); }
};
template <typename Ref> using Held = std::unique_ptr<std::remove_pointer_t<Ref>, Release>;

using Dictionary = Held<CFMutableDictionaryRef>;

Dictionary dictionary() {
    return Dictionary{CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks)};
}

Dictionary item(const QString& ref) {
    auto query = dictionary();
    const Held<CFStringRef> account{ref.toCFString()};
    CFDictionarySetValue(query.get(), kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(query.get(), kSecAttrService, CFSTR("MunkiCast stream key"));
    CFDictionarySetValue(query.get(), kSecAttrAccount, account.get());
    return query;
}

bool usable(const QString& ref) {
    return !ref.isEmpty() && ref.size() <= 512 && !ref.contains(QChar::Null);
}

QString reason(OSStatus status) {
    const Held<CFStringRef> text{SecCopyErrorMessageString(status, nullptr)};
    return text ? QString::fromCFString(text.get()) : QString::number(status);
}

} // namespace

bool store_stream_key(const QString& ref, const QByteArray& secret, QString& error) {
    if (!usable(ref) || secret.isEmpty() || secret.contains('\0')) {
        error = QStringLiteral("Invalid stream key or stream key reference.");
        return false;
    }
    const auto query = item(ref);
    const Held<CFDataRef> data{CFDataCreate(
        nullptr, reinterpret_cast<const UInt8*>(secret.constData()), secret.size())};
    const auto change = dictionary();
    CFDictionarySetValue(change.get(), kSecValueData, data.get());
    auto status = SecItemUpdate(query.get(), change.get());
    if (status == errSecItemNotFound) {
        CFDictionarySetValue(query.get(), kSecValueData, data.get());
        status = SecItemAdd(query.get(), nullptr);
    }
    if (status != errSecSuccess)
        error = QStringLiteral("The keychain could not save the stream key: %1").arg(reason(status));
    return status == errSecSuccess;
}

QByteArray read_stream_key(const QString& ref, QString& error) {
    if (!usable(ref)) {
        error = QStringLiteral("Invalid stream key reference.");
        return {};
    }
    const auto query = item(ref);
    CFDictionarySetValue(query.get(), kSecReturnData, kCFBooleanTrue);
    CFTypeRef found = nullptr;
    const auto status = SecItemCopyMatching(query.get(), &found);
    if (status != errSecSuccess) {
        error = status == errSecItemNotFound
                    ? QStringLiteral("This Mac's keychain has no key for this destination. Enter it again.")
                    : QStringLiteral("The keychain could not read the stream key: %1").arg(reason(status));
        return {};
    }
    const Held<CFDataRef> data{static_cast<CFDataRef>(found)};
    return QByteArray::fromCFData(data.get());
}

} // namespace munkicast::ui
