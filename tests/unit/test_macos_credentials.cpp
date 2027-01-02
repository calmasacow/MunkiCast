// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ltest.hpp"

#include "credentials_macos.hpp"

#include <Security/Security.h>
#undef nil
#include <lcore/ulid.hpp>

#include <cstdio>

using namespace munkicast::ui;

LTEST_CASE(a_stream_key_is_saved_replaced_and_read_back) {
    const auto ref = QStringLiteral("munkicast-test-") + QString::fromStdString(lc::Ulid::generate().to_string());
    struct Cleanup {
        QString ref;
        ~Cleanup() {
            const auto account = ref.toCFString();
            const void* keys[] = {kSecClass, kSecAttrService, kSecAttrAccount};
            const void* values[] = {kSecClassGenericPassword, CFSTR("MunkiCast stream key"), account};
            const auto query = CFDictionaryCreate(nullptr, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
            SecItemDelete(query);
            CFRelease(query);
            CFRelease(account);
        }
    } cleanup{ref};

    QString error;
    REQUIRE_MSG(store_stream_key(ref, "first-secret", error), "{}", error.toStdString());
    CHECK(read_stream_key(ref, error) == "first-secret");
    CHECK(store_stream_key(ref, "second-secret", error));
    CHECK(read_stream_key(ref, error) == "second-secret");
    CHECK(!store_stream_key(ref, QByteArray("bad\0key", 7), error));
    CHECK(!store_stream_key({}, "secret", error));
    CHECK(read_stream_key(ref, error) == "second-secret");
    error.clear();
    CHECK(read_stream_key(ref + "-missing", error).isEmpty());
    CHECK(!error.isEmpty());
}

int main() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    // A build machine has nobody to answer a question from the keychain, and may have it locked.
    SecKeychainSetUserInteractionAllowed(false);
    SecKeychainStatus status = 0;
    if (SecKeychainGetStatus(nullptr, &status) != errSecSuccess || !(status & kSecUnlockStateStatus)) {
        std::puts("skipped: the login keychain is locked");
        return 77;
    }
#pragma clang diagnostic pop
    return ltest::run_all("macos_credentials");
}
