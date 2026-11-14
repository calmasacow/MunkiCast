// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../apps/munkicast-render/source_worker.hpp"
#include "lcapture/audio.hpp"
#include "lcapture/desktop_win32.hpp"
#include "lcapture/screen.hpp"
#include "ltest.hpp"

#include <QCameraDevice>
#include <QCameraFormat>
#include <QCoreApplication>
#include <QImage>
#include <QMediaDevices>
#include <QVideoFrameFormat>
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <windows.h>

namespace {
ldoc::Source make_source(const char* type) {
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.name = "Windows source check";
    source.type = type;
    source.settings["width"] = std::int64_t{64};
    source.settings["height"] = std::int64_t{32};
    return source;
}

struct Result {
    std::vector<std::vector<std::uint8_t>> frames;
    int width = 0, height = 0;
    std::size_t delivered = 0;
    std::size_t audio_samples = 0;
    float peak = 0;
    lcomp::CaptureState status;
};

Result capture(const ldoc::Source& source, int count = 1, bool audio = false,
               int minimum_delivered = 1) {
    Result result;
    std::mutex mutex;
    std::condition_variable changed;
    {
        SourceWorker worker(
            source,
            [&](auto frame) {
                if (!frame)
                    return;
                std::lock_guard lock(mutex);
                ++result.delivered;
                result.width = frame->width;
                result.height = frame->height;
                if (static_cast<int>(result.frames.size()) < count &&
                    (result.frames.empty() ||
                     !std::ranges::equal(result.frames.back(), frame->bytes()))) {
                    result.frames.emplace_back(frame->bytes().begin(), frame->bytes().end());
                }
                changed.notify_all();
            },
            [&](auto pcm) {
                std::lock_guard lock(mutex);
                result.audio_samples += pcm.size();
                for (float sample : pcm)
                    result.peak = std::max(result.peak, std::abs(sample));
                changed.notify_all();
            });
        std::unique_lock lock(mutex);
        changed.wait_for(lock, std::chrono::seconds(25), [&] {
            return static_cast<int>(result.delivered) >= minimum_delivered &&
                   static_cast<int>(result.frames.size()) >= count &&
                   (!audio || (result.audio_samples > 4800 && result.peak > 0.001f));
        });
        result.status = worker.status();
    }
    return result;
}
} // namespace

LTEST_CASE(windows_text_worker_draws_glyphs_and_transparency) {
    auto source = make_source("source.text");
    source.settings["text"] = std::string("Hi");
    source.settings["size"] = std::int64_t{22};
    const auto result = capture(source);
    REQUIRE_MSG(!result.frames.empty(), "{}", result.status.error);
    bool ink = false, clear = false;
    for (std::size_t i = 3; i < result.frames.front().size(); i += 4) {
        ink |= result.frames.front()[i] > 0;
        clear |= result.frames.front()[i] == 0;
    }
    CHECK(ink && clear);
}

LTEST_CASE(windows_slideshow_advances_between_real_images) {
    auto source = make_source("source.slideshow");
    source.settings["files"] = std::string(MUNKICAST_IMAGE_FIXTURES) + "/two.png\n" +
                               MUNKICAST_IMAGE_FIXTURES + "/red.jpg";
    source.settings["intervalMs"] = std::int64_t{100};
    const auto result = capture(source, 2);
    REQUIRE_MSG(result.frames.size() >= 2, "{}", result.status.error);
}

LTEST_CASE(windows_media_and_playlist_decode_changing_video) {
    for (const auto* type : {"source.media", "source.playlist"}) {
        auto source = make_source(type);
        source.settings[type == std::string_view("source.media") ? "localFile" : "files"] =
            std::string(MUNKICAST_IMAGE_FIXTURES) + "/motion.mkv";
        const auto result = capture(source, 2);
        REQUIRE_MSG(result.frames.size() >= 2, "{}: {}", type, result.status.error);
    }
}

LTEST_CASE(windows_browser_draws_page_pixels) {
    auto source = make_source("source.browser");
    source.settings["url"] = std::string("file:///") + MUNKICAST_IMAGE_FIXTURES + "/browser.html";
    source.settings["ignoreAudio"] = true;
    const auto result = capture(source);
    REQUIRE_MSG(!result.frames.empty(), "{}", result.status.error);
    const auto& frame = result.frames.front();
    CHECK(frame[0] > 200);
    CHECK(frame[1] < 50);
    CHECK(frame[2] < 50);
}

LTEST_CASE(windows_browser_process_audio_reaches_source_transport) {
    auto source = make_source("source.browser");
    source.settings["url"] =
        std::string("file:///") + MUNKICAST_IMAGE_FIXTURES + "/browser-tone.html";
    const auto result = capture(source, 1, true);
    REQUIRE_MSG(!result.frames.empty(), "{}", result.status.error);
    CHECK(result.audio_samples > 4800);
    CHECK(result.peak > 0.001f);
}

LTEST_CASE(windows_media_audio_reaches_source_transport) {
    auto source = make_source("source.media");
    source.settings["localFile"] = std::string(MUNKICAST_IMAGE_FIXTURES) + "/alpha-tone.webm";
    const auto result = capture(source, 1, true);
    REQUIRE_MSG(!result.frames.empty(), "{}", result.status.error);
    CHECK(result.audio_samples > 4800);
    CHECK(result.peak > 0.001f);
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc == 2 && std::string_view(argv[1]) == "--audio-loopback") {
        std::mutex mutex;
        std::condition_variable ready;
        float peak = 0;
        std::size_t count = 0;
        std::string error;
        auto capture = munkicast::capture::AudioCapture::open(
            "default", true,
            [&](auto samples) {
                std::lock_guard lock(mutex);
                count += samples.size();
                for (float value : samples)
                    peak = std::max(peak, std::abs(value));
                ready.notify_all();
            },
            error);
        if (!capture) {
            std::printf("Loopback failed: %s\n", error.c_str());
            return 1;
        }
        auto monitor = munkicast::capture::AudioMonitor::open(error);
        if (!monitor) {
            std::printf("Monitor failed: %s\n", error.c_str());
            return 1;
        }
        std::vector<float> samples(960);
        int phase = 0;
        for (int block = 0; block < 50; ++block) {
            for (std::size_t i = 0; i < samples.size(); i += 2) {
                samples[i] = samples[i + 1] =
                    static_cast<float>(0.02 * std::sin(phase++ * 6.283185307179586 * 440 / 48000));
            }
            monitor->write(samples);
            ::Sleep(10);
        }
        std::unique_lock lock(mutex);
        ready.wait_for(lock, std::chrono::seconds(3),
                       [&] { return count >= 4800 && peak > 0.005f; });
        std::printf("WASAPI monitor/loopback: samples=%zu peak=%.5f\n", count,
                    static_cast<double>(peak));
        return count >= 4800 && peak > 0.005f ? 0 : 1;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--window-check") {
        const wchar_t* title = L"MunkiCast isolated capture test";
        WNDCLASSW type{};
        type.lpfnWndProc = DefWindowProcW;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = title;
        type.hbrBackground = CreateSolidBrush(RGB(220, 30, 40));
        if (!RegisterClassW(&type))
            return 1;
        const auto window =
            CreateWindowExW(WS_EX_NOACTIVATE, title, title, WS_POPUP | WS_VISIBLE, 20, 20, 320, 240,
                            nullptr, nullptr, type.hInstance, nullptr);
        if (!window)
            return 1;
        UpdateWindow(window);
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        int result = 0;
        for (const char* kind : {"source.window", "source.game"}) {
            auto source = make_source(kind);
            source.settings["window"] = std::to_string(reinterpret_cast<std::uintptr_t>(window)) +
                                        ":" + std::to_string(pid);
            source.settings["captureConsent"] = true;
            const auto pixels = capture(source);
            const bool passed = !pixels.frames.empty() && pixels.width == 320 &&
                                pixels.height == 240 && pixels.frames.front()[0] > 200 &&
                                pixels.frames.front()[1] < 50 && pixels.frames.front()[2] < 50;
            std::printf("%s capture: %s %dx%d %s\n", kind, passed ? "PASS" : "FAIL", pixels.width,
                        pixels.height, pixels.status.error.c_str());
            if (!passed)
                result = 1;
        }
        std::string error;
        const auto screens = munkicast::capture::list_screens(error);
        bool desktop_passed = false;
        for (const auto& screen : screens) {
            auto desktop = munkicast::capture::DesktopCapture::open(screen.name);
            if (!desktop) {
                error = desktop.error();
                continue;
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                auto frame = (*desktop)->frame(error);
                if (!frame) {
                    ::Sleep(20);
                    continue;
                }
                std::size_t fixture_pixels = 0;
                for (std::size_t pixel = 0; pixel + 3 < frame->pixels.size(); pixel += 16)
                    fixture_pixels += frame->pixels[pixel] == 40 &&
                                      frame->pixels[pixel + 1] == 30 &&
                                      frame->pixels[pixel + 2] == 220;
                desktop_passed = fixture_pixels >= 100;
                if (desktop_passed) {
                    std::printf("Desktop capture %s: PASS %dx%d fixture_pixels=%zu\n",
                                screen.name.c_str(), frame->width, frame->height, fixture_pixels);
                    break;
                }
                ::Sleep(20);
            }
            if (desktop_passed)
                break;
        }
        if (!desktop_passed) {
            std::printf("Desktop fixture capture failed: %s\n", error.c_str());
            result = 1;
        }
        DestroyWindow(window);
        DeleteObject(type.hbrBackground);
        UnregisterClassW(title, type.hInstance);
        return result;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--list-devices") {
        for (const auto& camera : QMediaDevices::videoInputs()) {
            std::printf("VIDEO %s\nID %s\n", qPrintable(camera.description()),
                        camera.id().constData());
            for (const auto& format : camera.videoFormats())
                std::printf(
                    "  %dx%d %.3f..%.3f fps %s\n", format.resolution().width(),
                    format.resolution().height(), static_cast<double>(format.minFrameRate()),
                    static_cast<double>(format.maxFrameRate()),
                    qPrintable(QVideoFrameFormat::pixelFormatToString(format.pixelFormat())));
        }
        std::string error;
        for (const auto& device : munkicast::capture::list_audio_devices(error))
            std::printf("AUDIO %s %s\nID %s\n", device.monitor ? "OUTPUT" : "INPUT",
                        device.name.c_str(), device.id.c_str());
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--capture-card") {
        for (const auto& camera : QMediaDevices::videoInputs()) {
            if (!camera.description().contains("4K60", Qt::CaseInsensitive))
                continue;
            auto source = make_source("source.v4l2");
            source.settings["device"] = camera.id().toStdString();
            std::string error;
            const auto paired =
                munkicast::capture::video_audio_device(camera.id().toStdString(), error);
            std::printf("Elgato paired audio: %s error=%s\n", paired.c_str(), error.c_str());
            if (paired.empty())
                return 1;
            std::mutex mutex;
            std::condition_variable ready;
            std::size_t samples = 0;
            float peak = 0;
            auto audio = munkicast::capture::AudioCapture::open(
                paired, false,
                [&](auto pcm) {
                    std::lock_guard lock(mutex);
                    samples += pcm.size();
                    for (float sample : pcm)
                        peak = std::max(peak, std::abs(sample));
                    ready.notify_all();
                },
                error, true);
            if (!audio) {
                std::printf("Elgato audio failed: %s\n", error.c_str());
                return 1;
            }
            const auto result = capture(source, 1, false, 60);
            std::printf("Elgato video: %dx%d frames=%zu negotiated=%.3f received=%.3f error=%s\n",
                        result.width, result.height, result.delivered,
                        result.status.negotiated / 1000.0, result.status.received / 1000.0,
                        result.status.error.c_str());
            if (result.frames.empty() || result.delivered < 60 || !result.status.error.empty())
                return 1;
            const auto& pixels = result.frames.front();
            QImage image(pixels.data(), result.width, result.height, result.width * 4,
                         QImage::Format_RGBA8888);
            if (!image.save("build/windows-x64/elgato.png"))
                return 1;
            std::unique_lock lock(mutex);
            ready.wait_for(lock, std::chrono::seconds(8), [&] { return samples >= 48000; });
            std::printf("Elgato audio: samples=%zu peak=%.5f\n", samples,
                        static_cast<double>(peak));
            return samples >= 48000 ? 0 : 1;
        }
        std::fprintf(stderr, "Elgato capture card not found by Qt\n");
        return 1;
    }
    return ltest::run_all("windows_sources");
}
