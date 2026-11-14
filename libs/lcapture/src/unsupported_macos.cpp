// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <lcapture/audio.hpp>
#include <lcapture/wlcap.hpp>

namespace munkicast::capture {
std::vector<AudioDevice> list_audio_sinks(std::string& error) {
    error = "Audio monitoring is unavailable in this macOS build.";
    return {};
}
struct AudioMonitor::State {};
AudioMonitor::AudioMonitor(std::unique_ptr<State> state) : state_(std::move(state)) {}
AudioMonitor::~AudioMonitor() = default;
std::unique_ptr<AudioMonitor> AudioMonitor::open(std::string& error, const std::string&) {
    error = "Audio monitoring is unavailable in this macOS build.";
    return {};
}
void AudioMonitor::write(std::span<const float>) {}
struct AudioSink::State {};
AudioSink::AudioSink(std::unique_ptr<State> state) : state_(std::move(state)) {}
AudioSink::~AudioSink() = default;
std::unique_ptr<AudioSink> AudioSink::open(const std::string&, std::string& error) {
    error = "Audio monitoring is unavailable in this macOS build.";
    return {};
}
std::vector<WlWindowInfo> list_windows(std::string& error) {
    error = "Window capture is unavailable in this macOS build.";
    return {};
}
bool window_size(const std::string&, int&, int&, std::string& error) {
    error = "Window capture is unavailable in this macOS build.";
    return false;
}
} // namespace munkicast::capture
