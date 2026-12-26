// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lcapture/video.hpp>
#include <algorithm>
#include <chrono>
#include <deque>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace munkicast::capture {

/// Bounded input jitter buffer. Caller supplies locking; sampling never waits or copies pixels.
/// Monotonic driver timestamps supply frame intervals, independently of USB delivery jitter.
/// Missing/invalid timestamps fall back to sequence and the negotiated period.
class VideoBuffer {
  public:
    using Clock = std::chrono::steady_clock;
    struct Sample {
        std::shared_ptr<const VideoFrame> frame;
        std::uint64_t sequence = 0;
        Clock::time_point time{};
    };

    explicit VideoBuffer(std::chrono::nanoseconds period, std::size_t delay_frames = 2,
                         std::size_t max_queue = 4)
        : period_(period), delay_frames_(std::max<std::size_t>(1, delay_frames)),
          max_queue_(std::max<std::size_t>(delay_frames_ + 2, max_queue)) {
        if (period <= period.zero() || period > std::chrono::seconds(10))
            throw std::invalid_argument("Invalid buffered video period");
    }
    [[nodiscard]] auto delay() const { return period_ * static_cast<std::int64_t>(delay_frames_); }
    [[nodiscard]] std::size_t max_queue() const { return max_queue_; }

    /// Recommended delay frames for a negotiated capture rate: ~33 ms jitter absorption
    /// (2 frames at 60 fps, 4 frames at 120 fps, 5 frames at 144 fps).
    [[nodiscard]] static std::size_t recommended_delay_frames(double fps) {
        if (!(fps > 75.0))
            return 2;
        return std::clamp<std::size_t>(static_cast<std::size_t>((fps + 15.0) / 30.0), 2, 8);
    }

    /// Recommended queue capacity: holds delay + stride headroom + jitter margin so high-rate
    /// inputs (e.g. 120 Hz -> 60 Hz) never evict the target frame before sampling.
    [[nodiscard]] static std::size_t recommended_max_queue(std::size_t delay_frames) {
        return std::max<std::size_t>(4, delay_frames * 2 + 4);
    }

    void clear() {
        queue_.clear();
        current_ = {};
        captured_at_ = {};
        valid_captured_at_ = {};
        valid_driver_ = 0;
        sampled_at_ = {};
        anchored_ = false;
    }

    void push(std::shared_ptr<const VideoFrame> frame, std::uint64_t sequence,
              Clock::time_point arrival) {
        if (!frame) { clear(); return; }
        const auto step = frame->sequence - driver_;
        if (anchored_ && step == 0) return;
        auto captured = frame->captured_at != Clock::time_point{} &&
            frame->captured_at <= arrival && arrival - frame->captured_at <= std::chrono::seconds(2)
                ? frame->captured_at : Clock::time_point{};
        if (anchored_ && step <= 256 && valid_captured_at_ != Clock::time_point{} &&
            captured <= valid_captured_at_)
            captured = {};
        // Reset after a driver restart, large discontinuity or stalled/reclocked input.
        if (!anchored_ || step > 256) {
            clear();
            time_ = arrival;
            valid_time_ = time_;
        } else {
            // A nominal "60 fps" device can actually run at 61.3 Hz. Advancing by the
            // advertised period would repeatedly flush/refill this queue as its clocks drift.
            // Use driver intervals while retaining the initial arrival phase and fixed delay.
            // Preserve the last valid hardware timestamp across an isolated invalid timestamp
            // so one bad frame does not introduce nominal-period drift.
            if (valid_captured_at_ != Clock::time_point{} && captured > valid_captured_at_) {
                time_ = valid_time_ + (captured - valid_captured_at_);
            } else {
                time_ += period_ * step;
            }
            const auto max_lead = std::max(delay(), period_ * 4);
            const auto max_lag = period_ * static_cast<std::int64_t>(max_queue_ + 4);
            if (time_ > arrival + max_lead || arrival - time_ > max_lag) {
                clear();
                time_ = arrival;
                valid_time_ = time_;
            }
        }
        anchored_ = true;
        captured_at_ = captured;
        if (captured != Clock::time_point{}) {
            valid_captured_at_ = captured;
            valid_time_ = time_;
            valid_driver_ = frame->sequence;
        }
        driver_ = frame->sequence;
        queue_.push_back({std::move(frame), sequence, time_});
        while (queue_.size() > max_queue_) queue_.pop_front();
    }

    [[nodiscard]] bool ready(Clock::time_point at) const {
        for (const auto& entry : queue_)
            if (entry.time <= at - delay() && entry.sequence != current_.sequence) return true;
        return false;
    }

    /// Non-mutating read for secondary clocks (e.g. a projector running at a different rate
    /// than the active recording), so it cannot disturb the recording's phase lock.
    [[nodiscard]] Sample peek(Clock::time_point at) const {
        const auto target = at - delay();
        Sample best = current_;
        for (const auto& entry : queue_) {
            if (entry.time <= target)
                best = entry;
            else
                break;
        }
        if (!best.frame && !queue_.empty())
            best = queue_.front();
        return best;
    }

    Sample sample(Clock::time_point at) {
        if (current_.frame && at <= sampled_at_) return current_;
        const auto elapsed = at - sampled_at_;
        sampled_at_ = at;
        while (current_.frame && !queue_.empty() && queue_.front().sequence <= current_.sequence)
            queue_.pop_front();
        // Integer-rate sampling must keep its phase: 120 -> 60 should choose every
        // second input, rather than alternate one/three when driver timestamps jitter.
        // Matching rates are the one-step case. Real drift still crosses this bounded
        // hysteresis band and resamples; genuine gaps/stalls use timestamps.
        const auto target = at - delay();
        const auto tolerance = (period_ * 3) / 8;
        const auto steps = (elapsed + period_ / 2) / period_;
        const auto max_steps = static_cast<std::int64_t>(max_queue_);
        if (current_.frame && steps >= 1 && steps <= max_steps &&
            elapsed >= period_ * steps - tolerance && elapsed <= period_ * steps + tolerance) {
            const auto driver = current_.frame->sequence + static_cast<std::uint32_t>(steps);
            const auto next = std::ranges::find_if(queue_, [&](const auto& entry) {
                return entry.frame->sequence == driver;
            });
            if (next != queue_.end() && next->time >= target - period_ - tolerance &&
                next->time <= target + tolerance) {
                current_ = std::move(*next);
                queue_.erase(queue_.begin(), std::next(next));
                return current_;
            }
        }
        while (!queue_.empty() && queue_.front().time <= target) {
            current_ = std::move(queue_.front());
            queue_.pop_front();
        }
        // Show the first frame during initial prefill; subsequent sampling follows the clock.
        if (!current_.frame && !queue_.empty())
            current_ = queue_.front();
        return current_;
    }

  private:
    std::chrono::nanoseconds period_;
    std::size_t delay_frames_ = 2;
    std::size_t max_queue_ = 4;
    std::deque<Sample> queue_;
    Sample current_;
    Clock::time_point time_{};
    Clock::time_point captured_at_{};
    Clock::time_point valid_captured_at_{};
    Clock::time_point valid_time_{};
    Clock::time_point sampled_at_{};
    std::uint32_t driver_ = 0;
    std::uint32_t valid_driver_ = 0;
    bool anchored_ = false;
};
} // namespace munkicast::capture
