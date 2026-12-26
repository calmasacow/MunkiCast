// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lipc/resource.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace lipc {

/// A message and the descriptors that travelled with it.
struct Message {
    std::vector<std::byte> payload;
    std::vector<Resource> fds;
};

/// Why a receive produced nothing.
enum class Empty : std::uint8_t {
    /// Nothing is waiting. The peer is still there; poll and come back.
    WouldBlock,
    /// The peer closed its end. Nothing more will ever arrive.
    PeerGone,
};

/// One end of a connected pair of sockets, carrying whole messages and file descriptors.
///
/// Linux uses `SOCK_SEQPACKET`; Darwin uses a bounded length prefix over `SOCK_STREAM`.
/// The transport owns framing so callers receive whole messages. A bare stream would require
/// finding message boundaries in a byte soup, and a framing bug there is the kind that only
/// appears under load -- which, for this program, means only during a show. Sequenced packets
/// make the boundary the kernel's problem: one `send` is one `receive`, or an error.
///
/// Not `SOCK_DGRAM` either: a datagram socket cannot tell the difference between a quiet peer
/// and a dead one, and knowing that the renderer has gone is the entire point of ADR-0025's
/// safe state.
///
/// This is deliberately a transport and nothing more. It carries bytes and descriptors; what the
/// bytes mean belongs to whoever is talking, so that the protocol can change without this file
/// changing with it.
class Channel {
public:
#ifdef _WIN32
  Channel() = default;
  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;
  Channel(Channel&&) noexcept = default;
  Channel& operator=(Channel&&) noexcept = default;
  explicit Channel(Resource socket);
  bool valid() const;
  NativeResource poll_fd() const;
  void close();
  Resource take_socket();
  void set_peer_process(std::uint32_t pid);
#else
  Channel() = default;
  explicit Channel(Fd socket) : socket_(std::move(socket)) {}
#endif

  /// Two connected ends. Both are close-on-exec: a child that needs one is given it
  /// explicitly, rather than inheriting every descriptor that happened to be open.
  [[nodiscard]] static std::expected<std::pair<Channel, Channel>, std::string> pair();

#ifndef _WIN32
  [[nodiscard]] bool valid() const { return socket_.valid(); }
  /// For poll/epoll. The channel keeps ownership.
  [[nodiscard]] int poll_fd() const { return socket_.get(); }
#endif

  /// Send one message, with up to `kMaxFds` descriptors alongside it.
  ///
  /// The descriptors are *copied* into the message by the kernel; this does not take ownership
  /// of them, so a caller sending something it still uses does not have to duplicate it first.
  ///
  /// A payload larger than `kMaxPayload` is refused here rather than truncated in transit,
  /// which is what a sequenced-packet socket does to an oversized message. An *empty* payload
  /// is refused too: the kernel reports a genuine empty packet exactly as it reports the peer
  /// closing, so allowing one would make "the renderer is quiet" and "the renderer is dead"
  /// the same answer. Every message carries at least one byte, which a message-kind tag
  /// supplies for free.
  [[nodiscard]] std::expected<void, std::string> send(std::span<const std::byte> payload,
                                                      std::span<const NativeResource> fds = {});

  /// Receive one message, or say why there is none. Never blocks.
  [[nodiscard]] std::expected<Message, Empty> receive();

  /// Wait until a message is readable or `timeout_ms` passes. A negative timeout waits
  /// forever. Returns true if `receive()` is now worth calling.
  [[nodiscard]] std::expected<bool, std::string> wait(int timeout_ms) const;
#ifdef _WIN32
  /// Wait on overlapped pipe I/O and a reusable high-resolution frame deadline timer.
  [[nodiscard]] std::expected<bool, std::string>
  wait_until(std::chrono::steady_clock::time_point deadline) const;
#endif

#ifndef _WIN32
    /// Wait with nanosecond precision using ppoll(). A negative timeout waits forever.
    [[nodiscard]] std::expected<bool, std::string> wait_ns(std::chrono::nanoseconds timeout) const;

    /// Close this end. The peer's next receive reports `PeerGone`.
    void close() {
        socket_.close();
#ifdef __APPLE__
        incoming_ = {};
        received_ = 0;
#endif
    }

  /// Hand the descriptor to a child process. The channel is empty afterwards.
  [[nodiscard]] Fd take_socket() { return std::move(socket_); }
#endif

  /// As many descriptors as one message may carry. Chosen to be far more than the protocol
  /// needs -- a frame ring and its fences -- while keeping the control buffer a fixed size, so
  /// a receive never has to allocate based on what the peer claimed.
  static constexpr std::size_t kMaxFds = 16;
  /// The largest payload one message may carry. Control messages are tens of bytes; this is
  /// generous for a document command and still well under the default socket buffer, so a
  /// send that fits here does not depend on the peer having drained.
  static constexpr std::size_t kMaxPayload = 64 * 1024;

private:
#ifdef _WIN32
  struct Impl;
  std::shared_ptr<Impl> impl_;
#else
  Fd socket_;
#ifdef __APPLE__
    std::array<std::byte, 4> header_{};
    Message incoming_;
    std::size_t received_ = 0;
#endif
#endif
};

} // namespace lipc
