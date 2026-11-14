// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <chrono>
#include <cstring>
#include <lipc/channel.hpp>
#include <stop_token>

namespace lcomp::vst {
inline bool transfer(lipc::Channel& channel, void* data, std::size_t size, bool sending,
                     int timeout, std::stop_token stop = {}) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
    auto* cursor = static_cast<std::byte*>(data);
    while (size && !stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
        const auto chunk = std::min(size, lipc::Channel::kMaxPayload);
        if (sending) {
            if (!channel.send({cursor, chunk}))
                return false;
        } else {
            auto packet = channel.receive();
            if (!packet) {
                if (packet.error() != lipc::Empty::WouldBlock)
                    return false;
                if (!channel.wait(10))
                    return false;
                continue;
            }
            if (!packet->fds.empty() || packet->payload.size() != chunk)
                return false;
            std::memcpy(cursor, packet->payload.data(), chunk);
        }
        cursor += chunk;
        size -= chunk;
    }
    return size == 0;
}
} // namespace lcomp::vst
