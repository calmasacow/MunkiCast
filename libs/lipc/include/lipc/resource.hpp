// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <expected>
#include <string>
#include <utility>

#ifdef _WIN32
namespace lipc {
using NativeResource = void*;

class Resource {
  public:
    Resource() = default;

    explicit Resource(NativeResource handle) : handle_(handle) {}

    Resource(const Resource&) = delete;
    Resource& operator=(const Resource&) = delete;

    Resource(Resource&& other) noexcept : handle_(other.release()) {}

    Resource& operator=(Resource&& other) noexcept {
        if (this != &other) {
            close();
            handle_ = other.release();
        }
        return *this;
    }

    ~Resource() { close(); }

    bool valid() const;

    NativeResource get() const { return handle_; }

    NativeResource release() { return std::exchange(handle_, nullptr); }

    void close();
    std::expected<Resource, std::string> duplicate() const;

  private:
    NativeResource handle_ = nullptr;
};
} // namespace lipc
#else
#include "lipc/fd.hpp"

namespace lipc {
using Resource = Fd;
using NativeResource = int;
} // namespace lipc
#endif

namespace lipc {
std::expected<Resource, std::string> make_shared_memory(const char* name, std::size_t size);
std::expected<void*, std::string> map_memory(const Resource& resource, std::size_t size,
                                             bool writable, bool populate = false);
void unmap_memory(void* view, std::size_t size);
std::expected<void, std::string> seal_memory(Resource& resource);
bool memory_is_immutable(const Resource& resource);
} // namespace lipc
