// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lipc/fd.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace lipc {
namespace {

std::string why(const char* what) {
    return std::format("{}: {}", what, std::strerror(errno));
}

} // namespace

void Fd::close() {
    if (fd_ < 0)
        return;
    // Retrying close() on EINTR is wrong on Linux: the descriptor is already gone, and a retry
    // would close whatever number has since been handed out. Close once and drop it.
    ::close(fd_);
    fd_ = -1;
}

std::expected<Fd, std::string> Fd::duplicate() const {
    if (!valid())
        return std::unexpected(std::string{"cannot duplicate a closed descriptor"});
    const int copy = ::fcntl(fd_, F_DUPFD_CLOEXEC, 0);
    if (copy < 0)
        return std::unexpected(why("fcntl(F_DUPFD_CLOEXEC)"));
    return Fd{copy};
}

std::expected<Fd, std::string> make_memfd(const char* name, std::size_t bytes) {
    if (bytes == 0 || bytes > static_cast<std::uintmax_t>(std::numeric_limits<off_t>::max()))
        return std::unexpected(std::string{"invalid shared memory size"});
#ifdef __APPLE__
    (void)name;
    std::uint64_t nonce = 0;
    ::arc4random_buf(&nonce, sizeof(nonce));
    const auto path = std::format("/mc-{:016x}", nonce);
    const int raw = ::shm_open(path.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (raw < 0)
        return std::unexpected(why("shm_open"));
    Fd fd{raw};
    if (::shm_unlink(path.c_str()) != 0)
        return std::unexpected(why("shm_unlink"));
    if (::fcntl(fd.get(), F_SETFD, FD_CLOEXEC) != 0)
        return std::unexpected(why("fcntl(FD_CLOEXEC)"));
#else
    const int raw = ::memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (raw < 0)
        return std::unexpected(why("memfd_create"));
    Fd fd{raw};
#endif

    if (::ftruncate(fd.get(), static_cast<off_t>(bytes)) != 0)
        return std::unexpected(why("ftruncate"));

    // Seal the size. A receiver maps this and then indexes into it; if the sender could shrink
    // it afterwards, every one of those accesses would become a SIGBUS the receiver cannot
    // defend against by checking anything. F_SEAL_SHRINK and F_SEAL_GROW together mean the
    // mapping a receiver makes stays valid for as long as it holds the descriptor.
    //
    // Deliberately *not* F_SEAL_WRITE: this is shared memory meant to be written.
    // Darwin POSIX shared memory allows ftruncate only once, fixing the allocation's size.
#ifndef __APPLE__
    if (::fcntl(fd.get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) != 0)
        return std::unexpected(why("fcntl(F_ADD_SEALS)"));
#endif

    return fd;
}

} // namespace lipc
