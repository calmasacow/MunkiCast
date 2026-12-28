// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lipc/channel.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <format>

#include <poll.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#ifdef __APPLE__
#include <sys/event.h>
#endif

namespace lipc {
namespace {

std::string why(const char* what) {
    return std::format("{}: {}", what, std::strerror(errno));
}

/// Space for the control message carrying the descriptors. A fixed size, large enough for
/// `kMaxFds`: sizing it from anything the peer said would let the peer decide how much this
/// process allocates.
constexpr std::size_t kControlBytes = CMSG_SPACE(sizeof(int) * Channel::kMaxFds);

/// Close descriptors the kernel has already installed.
///
/// Called on every path that abandons a received message. By the time `recvmsg` returns, the
/// descriptors exist in this process whether or not the message is wanted -- so "reject the
/// message" has to mean "and close what arrived with it", or a peer sending malformed messages
/// in a loop exhausts the descriptor table.
void close_installed(msghdr& msg) {
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
            continue;
        const std::size_t payload = c->cmsg_len - CMSG_LEN(0);
        const std::size_t count = payload / sizeof(int);
        std::array<int, Channel::kMaxFds> fds{};
        const std::size_t take = std::min(count, fds.size());
        std::memcpy(fds.data(), CMSG_DATA(c), take * sizeof(int));
        for (std::size_t i = 0; i < take; ++i)
            Fd{fds[i]}.close();
    }
}

} // namespace

std::expected<std::pair<Channel, Channel>, std::string> Channel::pair() {
    int fds[2] = {-1, -1};
    // SOCK_NONBLOCK here rather than a later fcntl: a channel that is briefly blocking is a
    // channel that can briefly hang the render loop.
#ifdef __APPLE__
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
#else
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, fds) != 0)
#endif
        return std::unexpected(why("socketpair"));
    std::pair<Channel, Channel> ends{Channel{Fd{fds[0]}}, Channel{Fd{fds[1]}}};
#ifdef __APPLE__
    for (const int fd : fds) {
        const int yes = 1;
        const int buffer = 256 * 1024;
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 ||
            ::fcntl(fd, F_SETFL, O_NONBLOCK) != 0 ||
            ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)) != 0 ||
            ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer)) != 0)
            return std::unexpected(why("configure socketpair"));
    }
#endif
    return ends;
}

std::expected<void, std::string> Channel::send(std::span<const std::byte> payload,
                                               std::span<const int> fds) {
    if (!socket_.valid())
        return std::unexpected(std::string{"the channel is closed"});
    // A zero-length message is refused, and this is not arbitrary. On Linux an AF_UNIX
    // SOCK_SEQPACKET socket delivers a genuine empty packet as `recvmsg` returning 0 with
    // msg_flags 0 -- which is byte-for-byte what it reports when the peer has closed. Measured,
    // not assumed: MSG_EOR is not set in either case. So the two cannot be told apart, and the
    // choice is between a transport that sometimes reads a keepalive as the renderer dying and
    // one where every message carries at least one byte. Any real protocol has a message-kind
    // byte anyway, so this costs nothing and removes the ambiguity entirely.
    if (payload.empty())
        return std::unexpected(std::string{
            "an empty message cannot be sent: it is indistinguishable from the peer closing"});
    if (payload.size() > kMaxPayload)
        return std::unexpected(std::format(
            "a {}-byte message is larger than the {}-byte limit", payload.size(), kMaxPayload));
    if (fds.size() > kMaxFds)
        return std::unexpected(
            std::format("{} descriptors is more than the {} a message may carry", fds.size(),
                        kMaxFds));
    for (const int fd : fds) {
        if (fd < 0)
            return std::unexpected(std::string{"a closed descriptor cannot be sent"});
    }

    iovec iov{};
    iov.iov_base = const_cast<void*>(static_cast<const void*>(payload.data()));
    iov.iov_len = payload.size();

    alignas(cmsghdr) std::array<unsigned char, kControlBytes> control{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
#ifdef __APPLE__
    auto length = htonl(static_cast<std::uint32_t>(payload.size()));
    std::array<iovec, 2> framed{{{&length, sizeof(length)}, iov}};
    msg.msg_iov = framed.data();
    msg.msg_iovlen = framed.size();
#endif
    if (!fds.empty()) {
        msg.msg_control = control.data();
        msg.msg_controllen = static_cast<decltype(msg.msg_controllen)>(CMSG_SPACE(sizeof(int) * fds.size()));
        cmsghdr* c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = static_cast<decltype(c->cmsg_len)>(CMSG_LEN(sizeof(int) * fds.size()));
        std::memcpy(CMSG_DATA(c), fds.data(), sizeof(int) * fds.size());
    }

    ssize_t sent = 0;
    do {
#ifdef __APPLE__
        sent = ::sendmsg(socket_.get(), &msg, 0);
#else
        sent = ::sendmsg(socket_.get(), &msg, MSG_NOSIGNAL);
#endif
    } while (sent < 0 && errno == EINTR);

    if (sent < 0)
        return std::unexpected(why("sendmsg"));
    // On a sequenced-packet socket a short send cannot happen: the message is delivered whole or
    // not at all. Checking anyway, because silently losing the tail of a message is the failure
    // this socket type was chosen to make impossible, and an assertion in the right place is
    // cheaper than finding out during a show.
    const std::size_t expected = payload.size()
#ifdef __APPLE__
        + sizeof(length)
#endif
        ;
    if (static_cast<std::size_t>(sent) != expected) {
        // A partial stream write cannot be retried as a new message. Fail the channel so the
        // receiver discards the incomplete frame and the caller can report/restart its peer.
        ::shutdown(socket_.get(), SHUT_RDWR);
        return std::unexpected(std::format("sendmsg delivered {} of {} bytes", sent, expected));
    }
    return {};
}

std::expected<Message, Empty> Channel::receive() {
    if (!socket_.valid())
        return std::unexpected(Empty::PeerGone);

    const auto peer_gone = [this]() -> std::expected<Message, Empty> {
#ifdef __APPLE__
        incoming_ = {};
        received_ = 0;
        ::shutdown(socket_.get(), SHUT_RDWR);
#endif
        return std::unexpected(Empty::PeerGone);
    };
    for (;;) {
#ifdef __APPLE__
        auto& out = incoming_;
#else
        Message out;
        out.payload.resize(kMaxPayload);
#endif

        iovec iov{};
        iov.iov_base = out.payload.data();
        iov.iov_len = out.payload.size();
#ifdef __APPLE__
        const bool header = out.payload.empty();
        iov.iov_base = header ? header_.data() + received_ : out.payload.data() + received_;
        iov.iov_len = (header ? header_.size() : out.payload.size()) - received_;
#endif

        alignas(cmsghdr) std::array<unsigned char, kControlBytes> control{};
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control.data();
        msg.msg_controllen = control.size();

        ssize_t got = 0;
        do {
            // MSG_CMSG_CLOEXEC is the important flag here. Without it a received descriptor survives
            // an exec, so spawning a worker would hand it every frame buffer this process had been
            // sent -- descriptors nobody asked for and nobody closes.
#ifdef __APPLE__
            got = ::recvmsg(socket_.get(), &msg, 0);
#else
            got = ::recvmsg(socket_.get(), &msg, MSG_CMSG_CLOEXEC);
#endif
        } while (got < 0 && errno == EINTR);

        if (got < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return std::unexpected(Empty::WouldBlock);
            // Anything else on a socketpair means the peer is gone or the socket is unusable;
            // either way nothing more will arrive on it.
            return peer_gone();
        }
        // Zero bytes is the peer closing. It is also what a genuine empty packet looks like, with
        // identical msg_flags -- which is why `send()` refuses to produce one. See the note there.
        if (got == 0) {
            close_installed(msg);
            return peer_gone();
        }

        // A truncated message is not a message. Both of these mean the peer sent more than this
        // build is prepared to receive, and in both cases the descriptors have already been
        // installed, so they are closed before the message is dropped.
        if ((msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0) {
            close_installed(msg);
            return peer_gone();
        }

#ifndef __APPLE__
        out.payload.resize(static_cast<std::size_t>(got));
#endif
        for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
                continue;
            const std::size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            std::array<int, kMaxFds> fds{};
            const std::size_t take = std::min(count, fds.size());
            std::memcpy(fds.data(), CMSG_DATA(c), take * sizeof(int));
            for (std::size_t i = 0; i < take; ++i) {
                out.fds.emplace_back(fds[i]);
            }
        }
#ifdef __APPLE__
        for (const auto& fd : out.fds) {
            if (::fcntl(fd.get(), F_SETFD, FD_CLOEXEC) != 0) {
                return peer_gone();
            }
        }
        if (out.fds.size() > kMaxFds) {
            return peer_gone();
        }
        received_ += static_cast<std::size_t>(got);
        if (header && received_ == header_.size()) {
            std::uint32_t length = 0;
            std::memcpy(&length, header_.data(), sizeof(length));
            length = ntohl(length);
            if (length == 0 || length > kMaxPayload) {
                return peer_gone();
            }
            out.payload.resize(length);
            received_ = 0;
        } else if (!header && received_ == out.payload.size()) {
            auto complete = std::move(out);
            incoming_ = {};
            received_ = 0;
            return complete;
        }
#else
        return out;
#endif
    }
}

std::expected<bool, std::string> Channel::wait(int timeout_ms) const {
    if (!socket_.valid())
        return std::unexpected(std::string{"the channel is closed"});
    pollfd p{};
    p.fd = socket_.get();
    p.events = POLLIN;
    int n = 0;
    do {
        n = ::poll(&p, 1, timeout_ms);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return std::unexpected(why("poll"));
    // POLLHUP counts as readable: the peer closing is news, and `receive()` is what turns it
    // into `PeerGone`. A caller that only woke on POLLIN would never learn the renderer died.
    return n > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
}

std::expected<bool, std::string> Channel::wait_ns(std::chrono::nanoseconds timeout) const {
    if (!socket_.valid())
        return std::unexpected(std::string{"the channel is closed"});
    timespec ts{};
    timespec* tsp = nullptr;
    if (timeout >= std::chrono::nanoseconds::zero()) {
        const auto secs = std::chrono::duration_cast<std::chrono::seconds>(timeout);
        const auto nsecs = timeout - secs;
        ts.tv_sec = static_cast<time_t>(secs.count());
        ts.tv_nsec = static_cast<long>(nsecs.count());
        tsp = &ts;
    }
    int n = 0;
#ifdef __APPLE__
    // No ppoll() here. kevent() takes the same timespec, and the peer hanging up wakes it too.
    const Fd queue{::kqueue()};
    if (!queue.valid())
        return std::unexpected(why("kqueue"));
    struct kevent watch{};
    struct kevent event{};
    EV_SET(&watch, socket_.get(), EVFILT_READ, EV_ADD, 0, 0, nullptr);
    do {
        n = ::kevent(queue.get(), &watch, 1, &event, 1, tsp);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return std::unexpected(why("kevent"));
    return n > 0 && (event.flags & EV_ERROR) == 0;
#else
    pollfd p{};
    p.fd = socket_.get();
    p.events = POLLIN;
    do {
        n = ::ppoll(&p, 1, tsp, nullptr);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return std::unexpected(why("ppoll"));
    return n > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
#endif
}

} // namespace lipc
