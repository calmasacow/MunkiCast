// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lipc/resource.hpp"

#include <cstdint>
#include <format>
#include <windows.h>

namespace lipc {
namespace {
std::string why(const char* operation) {
    return std::format("{}: Win32 {}", operation, ::GetLastError());
}
} // namespace

bool Resource::valid() const {
    return handle_ && handle_ != INVALID_HANDLE_VALUE;
}

void Resource::close() {
    if (valid())
        ::CloseHandle(release());
}

std::expected<Resource, std::string> Resource::duplicate() const {
    HANDLE result = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), get(), ::GetCurrentProcess(), &result, 0, FALSE,
                           DUPLICATE_SAME_ACCESS))
        return std::unexpected(why("duplicate resource"));
    return Resource{result};
}

std::expected<Resource, std::string> make_shared_memory(const char*, std::size_t size) {
    if (size == 0 || size > 512ull * 1024 * 1024)
        return std::unexpected("shared memory size outside 1..512 MiB");
    const auto value = static_cast<std::uint64_t>(size);
    Resource result{::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                         static_cast<DWORD>(value >> 32), static_cast<DWORD>(value),
                                         nullptr)};
    if (!result.valid())
        return std::unexpected(why("create file mapping"));
    return result;
}

std::expected<void*, std::string> map_memory(const Resource& resource, std::size_t size,
                                             bool writable, bool populate) {
    if (size == 0 || size > 512ull * 1024 * 1024)
        return std::unexpected("invalid mapping length");
    void* view =
        ::MapViewOfFile(resource.get(), writable ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, size);
    if (!view)
        return std::unexpected(why("map file mapping"));
    if (populate) {
        // Resolve shared-frame page faults on the receiving worker, before publishing the
        // immutable lease to the render thread (the Windows equivalent of MAP_POPULATE).
        SYSTEM_INFO info{};
        ::GetSystemInfo(&info);
        const auto* pages = static_cast<const volatile unsigned char*>(view);
        for (std::size_t offset = 0; offset < size; offset += info.dwPageSize)
            (void)pages[offset];
    }
    return view;
}

void unmap_memory(void* view, std::size_t) {
    if (view)
        ::UnmapViewOfFile(view);
}

std::expected<void, std::string> seal_memory(Resource& resource) {
    HANDLE readonly = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), resource.get(), ::GetCurrentProcess(), &readonly,
                           FILE_MAP_READ, FALSE, 0))
        return std::unexpected(why("seal file mapping"));
    resource = Resource{readonly};
    return {};
}

bool memory_is_immutable(const Resource& resource) {
    void* view = ::MapViewOfFile(resource.get(), FILE_MAP_WRITE, 0, 0, 1);
    if (view) {
        ::UnmapViewOfFile(view);
        return false;
    }
    return ::GetLastError() == ERROR_ACCESS_DENIED;
}
} // namespace lipc
