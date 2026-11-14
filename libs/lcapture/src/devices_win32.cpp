// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcapture/audio.hpp"
#include "lcapture/screen.hpp"
#include "lcapture/video.hpp"

#include <QAudioDevice>
#include <QCameraDevice>
#include <QCameraFormat>
#include <QMediaDevices>
#include <QVideoFrameFormat>
#include <charconv>
#include <filesystem>
#include <windows.h>

namespace munkicast::capture {
std::vector<WlOutputInfo> list_screens(std::string& error) {
    error.clear();
    std::vector<WlOutputInfo> result;
    for (DWORD index = 0;; ++index) {
        DISPLAY_DEVICEW display{};
        display.cb = sizeof display;
        if (!::EnumDisplayDevicesW(nullptr, index, &display, 0))
            break;
        if (!(display.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP))
            continue;
        DEVMODEW mode{};
        mode.dmSize = sizeof mode;
        if (!::EnumDisplaySettingsW(display.DeviceName, ENUM_CURRENT_SETTINGS, &mode))
            continue;
        result.push_back({std::filesystem::path(display.DeviceName).string(),
                          QString::fromWCharArray(display.DeviceString).toStdString(),
                          static_cast<int>(mode.dmPelsWidth), static_cast<int>(mode.dmPelsHeight),
                          static_cast<int>(mode.dmDisplayFrequency * 1000)});
    }
    if (result.empty())
        error = "No attached Windows displays";
    return result;
}

std::vector<WlWindowInfo> list_windows(std::string& error) {
    error.clear();
    std::vector<WlWindowInfo> result;
    ::EnumWindows(
        [](HWND window, LPARAM context) -> BOOL {
            if (!::IsWindowVisible(window) || ::GetWindowTextLengthW(window) == 0)
                return TRUE;
            wchar_t title[1024]{};
            ::GetWindowTextW(window, title, 1024);
            auto& windows = *reinterpret_cast<std::vector<WlWindowInfo>*>(context);
            windows.push_back({std::to_string(reinterpret_cast<std::uintptr_t>(window)),
                               QString::fromWCharArray(title).toStdString(),
                               {}});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&result));
    return result;
}

bool window_size(const std::string& id, int& width, int& height, std::string& error) {
    std::uintptr_t value = 0;
    const auto parsed = std::from_chars(id.data(), id.data() + id.size(), value);
    RECT size{};
    if (parsed.ec != std::errc{} || parsed.ptr != id.data() + id.size() ||
        !::GetClientRect(reinterpret_cast<HWND>(value), &size)) {
        error = "Window unavailable";
        return false;
    }
    width = size.right - size.left;
    height = size.bottom - size.top;
    return true;
}

std::vector<VideoDevice> list_video_devices() {
    std::vector<VideoDevice> result;
    for (const auto& camera : QMediaDevices::videoInputs()) {
        const auto mode = camera.videoFormats();
        const auto size = mode.empty() ? QSize{} : mode.front().resolution();
        result.push_back({camera.id().toStdString(), camera.description().toStdString(),
                          size.width(), size.height()});
    }
    return result;
}

std::vector<VideoFormat> list_video_formats(const std::string& path) {
    std::vector<VideoFormat> result;
    for (const auto& camera : QMediaDevices::videoInputs())
        if (camera.id().toStdString() == path)
            for (const auto& format : camera.videoFormats()) {
                const auto name =
                    QVideoFrameFormat::pixelFormatToString(format.pixelFormat()).toStdString();
                result.push_back({name, name});
            }
    return result;
}

std::vector<AudioDevice> list_audio_devices(std::string& error) {
    error.clear();
    std::vector<AudioDevice> result;
    for (const auto& device : QMediaDevices::audioInputs())
        result.push_back(
            {device.id().toStdString(), device.description().toStdString(), false, {}});
    return result;
}

std::vector<AudioDevice> list_audio_sinks(std::string& error) {
    error.clear();
    std::vector<AudioDevice> result;
    for (const auto& device : QMediaDevices::audioOutputs())
        result.push_back(
            {device.id().toStdString(), device.description().toStdString(), false, {}});
    return result;
}

std::string video_audio_device(const std::string&, std::string& error) {
    error = "Automatic camera/audio pairing is unavailable on Windows";
    return {};
}
} // namespace munkicast::capture
