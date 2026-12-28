// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lcore/atomic_file.hpp"
#include "lcore/ulid.hpp"

#include <aclapi.h>
#include <algorithm>
#include <cstring>
#include <format>
#include <system_error>
#include <vector>
#include <windows.h>

namespace lc {
namespace {

class Handle {
  public:
    explicit Handle(HANDLE value) : value_(value) {}

    ~Handle() { close(); }

    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    HANDLE get() const { return value_; }

    bool valid() const { return value_ != INVALID_HANDLE_VALUE; }

    bool close() {
        if (!valid())
            return true;
        const HANDLE value = value_;
        value_ = INVALID_HANDLE_VALUE;
        return ::CloseHandle(value) != 0;
    }

  private:
    HANDLE value_;
};

std::string why(const char* operation, DWORD error = ::GetLastError()) {
    return std::format("{}: {} (Win32 {})", operation,
                       std::system_category().message(static_cast<int>(error)), error);
}

} // namespace

std::expected<void, std::string> write_atomic(const std::filesystem::path& path,
                                              std::string_view data) {
    if (path.native().find(L'\0') != std::wstring::npos)
        return std::unexpected("write: embedded NUL in path");
    std::error_code ec;
    const auto dir = path.has_parent_path() ? path.parent_path() : std::filesystem::path{L"."};
    std::filesystem::create_directories(dir, ec);
    if (ec)
        return std::unexpected(std::format("create directory: {}", ec.message()));

    auto tmp = path;
    tmp += ".tmp-" + Ulid::generate().to_string();
    Handle file{::CreateFileW(tmp.c_str(), GENERIC_WRITE | DELETE | WRITE_DAC,
                              FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (!file.valid())
        return std::unexpected(why("create temporary"));

    auto fail = [&](std::string error) {
        file.close();
        ::DeleteFileW(tmp.c_str());
        return std::unexpected(std::move(error));
    };

    // Replacement must not expose a previously restricted project through inherited defaults.
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR security = nullptr;
    const DWORD access_error =
        ::GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                                nullptr, &dacl, nullptr, &security);
    if (access_error == ERROR_SUCCESS) {
        SECURITY_DESCRIPTOR_CONTROL control = 0;
        DWORD revision = 0;
        const bool got_control = ::GetSecurityDescriptorControl(security, &control, &revision) != 0;
        const DWORD control_error = got_control ? ERROR_SUCCESS : ::GetLastError();
        const auto protection = (control & SE_DACL_PROTECTED) != 0
                                    ? PROTECTED_DACL_SECURITY_INFORMATION
                                    : UNPROTECTED_DACL_SECURITY_INFORMATION;
        const DWORD set_error = got_control
                                    ? ::SetSecurityInfo(file.get(), SE_FILE_OBJECT,
                                                        DACL_SECURITY_INFORMATION | protection,
                                                        nullptr, nullptr, dacl, nullptr)
                                    : control_error;
        ::LocalFree(security);
        if (set_error != ERROR_SUCCESS)
            return fail(why("preserve destination permissions", set_error));
    } else if (access_error != ERROR_FILE_NOT_FOUND) {
        return fail(why("read destination permissions", access_error));
    }
    while (!data.empty()) {
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(data.size(), MAXDWORD));
        DWORD written = 0;
        if (!::WriteFile(file.get(), data.data(), chunk, &written, nullptr))
            return fail(why("write temporary"));
        if (written == 0)
            return fail("write temporary: no progress");
        data.remove_prefix(written);
    }
    if (!::FlushFileBuffers(file.get()))
        return fail(why("flush temporary"));
    const auto destination = std::filesystem::absolute(path, ec);
    if (ec)
        return fail(std::format("resolve destination: {}", ec.message()));
    const auto name_bytes = destination.native().size() * sizeof(wchar_t);
    if (name_bytes > MAXDWORD - sizeof(FILE_RENAME_INFO))
        return fail("destination path too long");
    std::vector<std::byte> storage(sizeof(FILE_RENAME_INFO) + name_bytes);
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    rename->RootDirectory = nullptr;
    rename->FileNameLength = static_cast<DWORD>(name_bytes);
    std::memcpy(rename->FileName, destination.c_str(), name_bytes);
    // Keep old readers alive across replacement, including consecutive saves. MoveFileExW can
    // leave the old name delete-pending until readers close, rejecting the next replacement.
    // ponytail: Windows 10 1709+ local filesystem; qualify network filesystems separately.
    if (!::SetFileInformationByHandle(file.get(), FileRenameInfoEx, rename,
                                      static_cast<DWORD>(storage.size()))) {
        const DWORD error = ::GetLastError();
        if (error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED &&
            error != ERROR_INVALID_FUNCTION)
            return fail(why("replace destination", error));
        // exFAT has no POSIX rename. Conventional rename may refuse an open destination.
        rename->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS;
        if (!::SetFileInformationByHandle(file.get(), FileRenameInfo, rename,
                                          static_cast<DWORD>(storage.size())))
            return fail(why("replace destination"));
    }
    if (!::FlushFileBuffers(file.get()))
        return std::unexpected(why("destination replaced; flush failed"));
    if (!file.close())
        return std::unexpected(why("destination replaced; close failed"));
    return {};
}

std::expected<std::string, std::string> read_file(const std::filesystem::path& path) {
    if (path.native().find(L'\0') != std::wstring::npos)
        return std::unexpected("read: embedded NUL in path");
    Handle file{::CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (!file.valid())
        return std::unexpected(why("open"));
    std::string out;
    char buffer[65536];
    for (;;) {
        DWORD count = 0;
        if (!::ReadFile(file.get(), buffer, sizeof buffer, &count, nullptr))
            return std::unexpected(why("read"));
        if (count == 0)
            return out;
        out.append(buffer, count);
    }
}

} // namespace lc
