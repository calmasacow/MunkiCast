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
#include <algorithm>
#include <charconv>
#include <dshow.h>
#include <filesystem>
#include <windows.h>
#include <wrl/client.h>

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
            if (!::IsWindowVisible(window) || ::GetWindowTextLengthW(window) == 0 ||
                (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW))
                return TRUE;
            wchar_t title[1024]{};
            ::GetWindowTextW(window, title, 1024);
            auto& windows = *reinterpret_cast<std::vector<WlWindowInfo>*>(context);
            DWORD process = 0;
            GetWindowThreadProcessId(window, &process);
            windows.push_back({std::to_string(reinterpret_cast<std::uintptr_t>(window)) + ":" +
                                   std::to_string(process),
                               QString::fromWCharArray(title).toStdString(),
                               std::to_string(process)});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&result));
    return result;
}

bool window_size(const std::string& id, int& width, int& height, std::string& error) {
    std::uintptr_t value = 0;
    const auto end = id.find(':');
    const auto identity = std::string_view(id).substr(0, end);
    const auto parsed = std::from_chars(identity.data(), identity.data() + identity.size(), value);
    RECT size{};
    if (parsed.ec != std::errc{} || parsed.ptr != identity.data() + identity.size() ||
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
                if (std::ranges::none_of(result,
                                         [&](const auto& entry) { return entry.code == name; }))
                    result.push_back({name, name});
            }
    return result;
}

std::vector<AudioDevice> list_audio_devices(std::string& error) {
    error.clear();
    std::vector<AudioDevice> result;
    const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        Microsoft::WRL::ComPtr<ICreateDevEnum> enumerator;
        Microsoft::WRL::ComPtr<IEnumMoniker> list;
        if (SUCCEEDED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&enumerator))) &&
            enumerator->CreateClassEnumerator(CLSID_AudioInputDeviceCategory, &list, 0) == S_OK) {
            Microsoft::WRL::ComPtr<IMoniker> moniker;
            while (list->Next(1, &moniker, nullptr) == S_OK) {
                Microsoft::WRL::ComPtr<IPropertyBag> properties;
                if (SUCCEEDED(
                        moniker->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&properties)))) {
                    VARIANT path{}, name{};
                    if (SUCCEEDED(properties->Read(L"DevicePath", &path, nullptr)) &&
                        SUCCEEDED(properties->Read(L"FriendlyName", &name, nullptr)) &&
                        path.vt == VT_BSTR && name.vt == VT_BSTR) {
                        const auto id = QString::fromWCharArray(path.bstrVal).toStdString();
                        const auto separator = id.find("#{");
                        result.push_back({"dshow:" + id,
                                          QString::fromWCharArray(name.bstrVal).toStdString(),
                                          false, id.substr(0, separator)});
                    }
                    VariantClear(&path);
                    VariantClear(&name);
                }
                moniker.Reset();
            }
        }
    }
    if (SUCCEEDED(initialized))
        CoUninitialize();
    for (const auto& device : QMediaDevices::audioInputs())
        result.push_back(
            {device.id().toStdString(), device.description().toStdString(), false, {}});
    for (const auto& device : QMediaDevices::audioOutputs())
        result.push_back({device.id().toStdString(),
                          device.description().toStdString() + " (loopback)",
                          true,
                          {}});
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

std::string video_audio_device(const std::string& video, std::string& error) {
    error.clear();
    const auto separator = video.find("#{");
    if (separator == std::string::npos) {
        error = "Invalid video hardware identity";
        return {};
    }
    const auto hardware = video.substr(0, separator);
    std::string name;
    for (const auto& camera : QMediaDevices::videoInputs())
        if (camera.id().toStdString() == video)
            name = camera.description().toStdString();
    std::string match;
    for (const auto& device : list_audio_devices(error)) {
        if (device.monitor || device.hardware_path != hardware ||
            (device.name != name && device.name != name + " Audio"))
            continue;
        if (!match.empty()) {
            error = "Several audio inputs match this card; select one explicitly";
            return {};
        }
        match = device.id;
    }
    if (match.empty())
        error = "No matching capture-card audio input; select one explicitly";
    return match;
}

} // namespace munkicast::capture
