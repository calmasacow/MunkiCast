// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lipc/resource.hpp"

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>

namespace lipc {
std::expected<Resource, std::string> make_shared_memory(const char* name, std::size_t size) {
    return make_memfd(name, size);
}

std::expected<void*, std::string> map_memory(const Resource& resource, std::size_t size,
                                             bool writable, bool populate) {
    struct stat info{};
    if (::fstat(resource.get(), &info) != 0 || info.st_size < 0 ||
        static_cast<std::uint64_t>(info.st_size) < size)
        return std::unexpected("shared buffer is shorter than claimed");
#ifdef __APPLE__
    (void)populate;
    const int flags = MAP_SHARED;
#else
    const int flags = MAP_SHARED | (populate ? MAP_POPULATE : 0);
#endif
    void* view =
        ::mmap(nullptr, size, PROT_READ | (writable ? PROT_WRITE : 0), flags, resource.get(), 0);
    if (view == MAP_FAILED)
        return std::unexpected(std::error_code(errno, std::generic_category()).message());
    return view;
}

void unmap_memory(void* view, std::size_t size) {
    if (view)
        ::munmap(view, size);
}

std::expected<void, std::string> seal_memory(Resource& resource) {
#ifdef __APPLE__
    (void)resource; // Darwin has no write seals; receivers copy instead of borrowing.
#else
    if (::fcntl(resource.get(), F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SEAL) != 0)
        return std::unexpected(std::error_code(errno, std::generic_category()).message());
#endif
    return {};
}

bool memory_is_immutable(const Resource& resource) {
#ifdef __APPLE__
    (void)resource;
    return false;
#else
    const int seals = ::fcntl(resource.get(), F_GET_SEALS);
    constexpr int flags = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW;
    return seals >= 0 && (seals & flags) == flags;
#endif
}
} // namespace lipc
