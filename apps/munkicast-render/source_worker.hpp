// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <functional>
#include <lcomp/preview.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

// ponytail: one process per retained source; pool by decoding policy if cold startup is next.
class SourceWorker {
  public:
    using Callback = std::function<void(std::shared_ptr<const lcomp::PreviewFrame>)>;
    SourceWorker(const ldoc::Source& source, Callback callback,
                 std::function<void(std::span<const float>)> audio = {},
                 bool initial_active = true);
    ~SourceWorker();

    void set_active(bool active) { active_.store(active); }

    lcomp::CaptureState status() const {
        std::lock_guard lock(status_mu_);
        return status_;
    }

    void restart() { restart_.fetch_add(1); }

    /// The same source with different live settings (`lcomp::same_worker`). Handed to the
    /// running worker with its next request.
    void set_source(const ldoc::Source& source) {
        std::lock_guard lock(source_mu_);
        next_source_ = source;
    }

    void stop() { thread_.request_stop(); }

  private:
    std::optional<ldoc::Source> take_source() {
        std::lock_guard lock(source_mu_);
        return std::exchange(next_source_, std::nullopt);
    }

    std::mutex source_mu_;
    std::optional<ldoc::Source> next_source_;
    mutable std::mutex status_mu_;
    lcomp::CaptureState status_;
    std::atomic<bool> active_{true};
    bool priority_ = false;
    std::atomic<std::int64_t> restart_{0};
    std::jthread thread_;
};
