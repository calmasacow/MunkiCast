// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <lcapture/audio.hpp>
#include <lcapture/video.hpp>
#include <lcapture/wlcap.hpp>

namespace munkicast::capture {
namespace {
constexpr auto unavailable = "Camera and audio devices are unavailable in this macOS build.";
}
std::vector<VideoDevice> list_video_devices() { return {}; }
std::vector<VideoFormat> list_video_formats(const std::string&) { return {}; }
struct VideoCapture::State {};
VideoCapture::VideoCapture(std::unique_ptr<State> state) : state_(std::move(state)) {}
VideoCapture::~VideoCapture() = default;
std::unique_ptr<VideoCapture> VideoCapture::open(const std::string&, const std::string&,
    const std::string&, const std::string&, std::string& error, const VideoOptions&) {
    error = unavailable;
    return {};
}
void VideoCapture::start(Callback) {}
void VideoCapture::stop() {}
double VideoCapture::negotiated_fps() const { return 0; }
bool VideoCapture::signal_changed() { return false; }
std::vector<AudioDevice> list_audio_devices(std::string& error) { error = unavailable; return {}; }
std::vector<AudioDevice> list_audio_sinks(std::string& error) { error = unavailable; return {}; }
std::string video_audio_device(const std::string&, std::string& error) { error = unavailable; return {}; }
struct AudioCapture::State {};
AudioCapture::AudioCapture(std::unique_ptr<State> state) : state_(std::move(state)) {}
AudioCapture::~AudioCapture() = default;
std::unique_ptr<AudioCapture> AudioCapture::open(const std::string&, bool, Callback,
    std::string& error, bool) { error = unavailable; return {}; }
struct AudioMonitor::State {};
AudioMonitor::AudioMonitor(std::unique_ptr<State> state) : state_(std::move(state)) {}
AudioMonitor::~AudioMonitor() = default;
std::unique_ptr<AudioMonitor> AudioMonitor::open(std::string& error, const std::string&) {
    error = unavailable;
    return {};
}
void AudioMonitor::write(std::span<const float>) {}
struct AudioSink::State {};
AudioSink::AudioSink(std::unique_ptr<State> state) : state_(std::move(state)) {}
AudioSink::~AudioSink() = default;
std::unique_ptr<AudioSink> AudioSink::open(const std::string&, std::string& error) {
    error = unavailable;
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
