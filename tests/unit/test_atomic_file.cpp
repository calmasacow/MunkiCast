// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcore/atomic_file.hpp"
#include "lcore/ulid.hpp"
#include "ltest.hpp"

#include <atomic>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <aclapi.h>
#include <sddl.h>
#include <windows.h>
#endif

namespace {
struct Directory {
    std::filesystem::path path;

    explicit Directory(const std::filesystem::path& root = std::filesystem::temp_directory_path())
        : path(root / ("munkicast-atomic-" + lc::Ulid::generate().to_string())) {
        std::filesystem::create_directory(path);
    }

    ~Directory() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};
} // namespace

LTEST_CASE(create_replace_binary_empty_and_unicode_paths) {
    Directory dir;
    const auto path = dir.path / std::filesystem::path{u"nested/\u65e5\u672c project.json"};
    REQUIRE(lc::write_atomic(path, "old").has_value());
    REQUIRE(lc::read_file(path).has_value());
    CHECK_EQ(*lc::read_file(path), "old");
    const std::string data{"a\0b\r\n", 5};
    REQUIRE(lc::write_atomic(path, data).has_value());
    CHECK_EQ(*lc::read_file(path), data);
    REQUIRE(lc::write_atomic(path, "").has_value());
    CHECK_EQ(*lc::read_file(path), "");
    CHECK_EQ(std::distance(std::filesystem::directory_iterator{path.parent_path()},
                           std::filesystem::directory_iterator{}),
             1);
}

LTEST_CASE(failed_replacement_leaves_destination_and_no_temporary) {
    Directory dir;
    const auto target = dir.path / "destination";
    std::filesystem::create_directory(target);
    REQUIRE(lc::write_atomic(target / "keep", "original").has_value());
    CHECK(!lc::write_atomic(target, "replacement").has_value());
    CHECK_EQ(*lc::read_file(target / "keep"), "original");
    CHECK_EQ(std::distance(std::filesystem::directory_iterator{dir.path},
                           std::filesystem::directory_iterator{}),
             1);
    CHECK(!lc::read_file(dir.path / "missing").has_value());
    CHECK(!lc::write_atomic(target / "keep" / "child", "data").has_value());
}

LTEST_CASE(concurrent_readers_never_observe_a_partial_replacement) {
    Directory dir;
    const auto target = dir.path / "shared";
    const std::string first(131072, 'a');
    const std::string second(65536, 'b');
    REQUIRE(lc::write_atomic(target, first).has_value());
    std::atomic<bool> done = false;
    std::atomic<bool> complete = true;
    std::jthread reader{[&] {
        while (!done.load()) {
            const auto data = lc::read_file(target);
            if (!data || (*data != first && *data != second))
                complete = false;
        }
    }};
    std::string write_error;
    for (int i = 0; i < 100; ++i) {
        const auto result = lc::write_atomic(target, i % 2 == 0 ? second : first);
        if (!result) {
            write_error = result.error();
            break;
        }
    }
    done = true;
    reader.join();
    CHECK_MSG(write_error.empty(), "{}", write_error);
    CHECK(complete.load());
}

#ifdef _WIN32
LTEST_CASE(replacement_preserves_a_restricted_destination_dacl) {
    Directory dir;
    const auto target = dir.path / "restricted";
    REQUIRE(lc::write_atomic(target, "original").has_value());
    PSECURITY_DESCRIPTOR restricted = nullptr;
    REQUIRE(::ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &restricted, nullptr));
    const bool set =
        ::SetFileSecurityW(target.c_str(),
                           DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                           restricted) != 0;
    ::LocalFree(restricted);
    REQUIRE(set);
    auto permissions = [&] {
        PSECURITY_DESCRIPTOR security = nullptr;
        PACL dacl = nullptr;
        REQUIRE(::GetNamedSecurityInfoW(target.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                        nullptr, nullptr, &dacl, nullptr,
                                        &security) == ERROR_SUCCESS);
        SECURITY_DESCRIPTOR_CONTROL control = 0;
        DWORD revision = 0;
        REQUIRE(::GetSecurityDescriptorControl(security, &control, &revision));
        REQUIRE(dacl != nullptr);
        const auto* bytes = reinterpret_cast<const unsigned char*>(dacl);
        const auto result = std::pair{(control & SE_DACL_PROTECTED) != 0,
                                      std::vector<unsigned char>{bytes, bytes + dacl->AclSize}};
        ::LocalFree(security);
        return result;
    };
    const auto before = permissions();
    REQUIRE(lc::write_atomic(target, "replacement").has_value());
    CHECK_EQ(permissions(), before);
    CHECK_EQ(*lc::read_file(target), "replacement");
}

LTEST_CASE(embedded_nul_cannot_truncate_a_destination_path) {
    Directory dir;
    const auto target = dir.path / "keep";
    REQUIRE(lc::write_atomic(target, "original").has_value());
    auto invalid = target.native();
    invalid.append(L"\0suffix", 7);
    CHECK(!lc::write_atomic(invalid, "replacement").has_value());
    CHECK(!lc::read_file(invalid).has_value());
    CHECK_EQ(*lc::read_file(target), "original");
}

LTEST_CASE(sharing_violation_preserves_the_old_file) {
    Directory dir;
    const auto target = dir.path / "locked";
    REQUIRE(lc::write_atomic(target, "original").has_value());
    const HANDLE reader = ::CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(reader != INVALID_HANDLE_VALUE);
    const auto result = lc::write_atomic(target, "replacement");
    ::CloseHandle(reader);
    CHECK(!result.has_value());
    CHECK_EQ(*lc::read_file(target), "original");
    CHECK_EQ(std::distance(std::filesystem::directory_iterator{dir.path},
                           std::filesystem::directory_iterator{}),
             1);
}

LTEST_CASE(replacement_on_the_build_filesystem_preserves_a_locked_destination) {
    Directory dir(std::filesystem::current_path());
    const auto target = dir.path / "project.json";
    REQUIRE(lc::write_atomic(target, "original").has_value());
    const HANDLE reader = ::CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(reader != INVALID_HANDLE_VALUE);
    const auto locked = lc::write_atomic(target, "replacement");
    ::CloseHandle(reader);
    CHECK(!locked.has_value());
    CHECK_EQ(*lc::read_file(target), "original");
    REQUIRE(lc::write_atomic(target, "replacement").has_value());
    CHECK_EQ(*lc::read_file(target), "replacement");
    CHECK_EQ(std::distance(std::filesystem::directory_iterator{dir.path},
                           std::filesystem::directory_iterator{}),
             1);
}
#endif

int main() {
    return ltest::run_all("atomic_file");
}
