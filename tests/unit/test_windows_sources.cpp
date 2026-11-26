// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../apps/munkicast-render/source_worker.hpp"
#include "../../apps/munkicast-source/frame_win32.hpp"
#include "lcapture/audio.hpp"
#include "lcapture/desktop_win32.hpp"
#include "lcapture/screen.hpp"
#include "ltest.hpp"

#include <QAudioDevice>
#include <QCamera>
#include <QCameraDevice>
#include <QCameraFormat>
#include <QCoreApplication>
#include <QDir>
#include <QImage>
#include <QMediaCaptureSession>
#include <QMediaDevices>
#include <QVideoFrameFormat>
#include <QVideoSink>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <windows.h>

#include <tlhelp32.h>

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

namespace {
void check_worker_recovery(const ldoc::Source& source, int width, int height,
                           int minimum_frames = 30) {
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t frames = 0, faults = 0;
    bool correct_size = true;
    SourceWorker worker(source, [&](auto frame) {
        std::lock_guard lock(mutex);
        if (frame) {
            ++frames;
            correct_size &= frame->width == width && frame->height == height;
        } else {
            ++faults;
        }
        changed.notify_all();
    });
    for (int cycle = 0; cycle < 3; ++cycle) {
        std::unique_lock lock(mutex);
        const auto target = frames + minimum_frames;
        REQUIRE_MSG(
            changed.wait_for(lock, std::chrono::seconds(25), [&] { return frames >= target; }),
            "Capture failed before restart {}: {}", cycle, worker.status().error);
        REQUIRE(correct_size);
        const auto previous_faults = faults;
        lock.unlock();

        // Terminate only this test's direct source-worker child, with its exact sibling path.
        lipc::Resource snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
        REQUIRE(snapshot.valid());
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof entry;
        lipc::Resource child;
        const auto expected = QCoreApplication::applicationDirPath() + "/munkicast-source.exe";
        for (BOOL found = Process32FirstW(snapshot.get(), &entry); found;
             found = Process32NextW(snapshot.get(), &entry)) {
            if (entry.th32ParentProcessID != GetCurrentProcessId() ||
                _wcsicmp(entry.szExeFile, L"munkicast-source.exe") != 0)
                continue;
            lipc::Resource candidate{
                OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                            FALSE, entry.th32ProcessID)};
            std::array<wchar_t, 32768> path{};
            DWORD size = static_cast<DWORD>(path.size());
            if (candidate.valid() &&
                QueryFullProcessImageNameW(candidate.get(), 0, path.data(), &size) &&
                QDir::fromNativeSeparators(QString::fromWCharArray(path.data(), size))
                        .compare(expected, Qt::CaseInsensitive) == 0) {
                child = std::move(candidate);
                break;
            }
        }
        REQUIRE(child.valid());
        REQUIRE(TerminateProcess(child.get(), 77));
        REQUIRE(WaitForSingleObject(child.get(), 5000) == WAIT_OBJECT_0);
        lock.lock();
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(5),
                                 [&] { return faults > previous_faults; }));
        const auto recovered = frames + minimum_frames;
        REQUIRE_MSG(
            changed.wait_for(lock, std::chrono::seconds(25), [&] { return frames >= recovered; }),
            "Capture failed to recover after restart {}: {}", cycle, worker.status().error);
        REQUIRE(correct_size);
        const auto status = worker.status();
        REQUIRE_MSG(status.error.empty(), "{}", status.error);
        std::printf("Source recovery %d/3: %dx%d frames=%zu negotiated=%.3f\n", cycle + 1, width,
                    height, frames, status.negotiated / 1000.0);
    }
}
} // namespace

LTEST_CASE(windows_source_supervisor_recovers_after_worker_termination) {
    auto source = make_source("source.slideshow");
    source.settings["files"] = std::string(MUNKICAST_IMAGE_FIXTURES) + "/two.png\n" +
                               MUNKICAST_IMAGE_FIXTURES + "/red.jpg";
    source.settings["intervalMs"] = std::int64_t{100};
    check_worker_recovery(source, 64, 32, 2);
}

LTEST_CASE(windows_capture_rejects_malformed_modes_without_using_auto) {
    for (const auto& [field, value] : {std::pair{"resolution", "garbage"},
                                       {"resolution", "0x1080"},
                                       {"frameRate", "garbage"},
                                       {"frameRate", "nan"},
                                       {"frameRate", "0"}}) {
        auto source = make_source("source.v4l2");
        source.settings[field] = std::string(value);
        std::mutex mutex;
        std::condition_variable changed;
        bool got_frame = false;
        SourceWorker worker(source, [&](auto frame) {
            std::lock_guard lock(mutex);
            got_frame |= bool(frame);
            changed.notify_all();
        });
        std::unique_lock lock(mutex);
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(10),
                                 [&] { return !worker.status().error.empty(); }));
        CHECK(!got_frame);
        CHECK_MSG(worker.status().error.starts_with("Invalid requested capture"), "{}",
                  worker.status().error);
    }
}

LTEST_CASE(windows_native_yuv_conversion_obeys_range_and_stride) {
    CaptureConversion conversion;
    CHECK(conversion.image(QVideoFrame{}).isNull());
    for (auto range : {QVideoFrameFormat::ColorRange_Full, QVideoFrameFormat::ColorRange_Video}) {
        QVideoFrameFormat format(QSize(66, 34), QVideoFrameFormat::Format_NV12);
        format.setColorSpace(QVideoFrameFormat::ColorSpace_BT709);
        format.setColorRange(range);
        QVideoFrame frame(format);
        REQUIRE(frame.map(QVideoFrame::WriteOnly));
        for (int y = 0; y < 34; ++y) {
            auto* row = frame.bits(0) + y * frame.bytesPerLine(0);
            std::memset(row, range == QVideoFrameFormat::ColorRange_Full ? 0 : 16, 33);
            std::memset(row + 33, range == QVideoFrameFormat::ColorRange_Full ? 255 : 235, 33);
        }
        for (int y = 0; y < 17; ++y)
            std::memset(frame.bits(1) + y * frame.bytesPerLine(1), 128, 66);
        frame.unmap();
        const auto packed = CaptureConversion::packed(frame);
        REQUIRE(packed);
        CHECK(packed->width == 66 && packed->height == 34 && packed->stride == 66);
        CHECK(packed->yuv == 3);
        CHECK(packed->yuv_matrix == (range == QVideoFrameFormat::ColorRange_Full ? 3 : 1));
        CHECK(packed->read_from()[33 * 66] ==
              (range == QVideoFrameFormat::ColorRange_Full ? 0 : 16));
        CHECK(packed->read_from()[66 * 34] == 128);
        const auto image = conversion.image(frame);
        REQUIRE(image.size() == QSize(66, 34));
        CHECK(image.pixelColor(1, 33).red() <= 2);
        CHECK(image.pixelColor(64, 33).red() >= 253);
        CHECK(image.pixelColor(64, 33).alpha() == 255);
    }
}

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

LTEST_CASE(windows_webm_retains_alpha_plane_through_worker_transport) {
    for (const auto* file : {"alpha.webm", "alpha-portrait.webm", "alpha-60.webm"}) {
        auto source = make_source("source.media");
        source.settings["localFile"] = std::string(MUNKICAST_IMAGE_FIXTURES) + "/" + file;
        const auto result = capture(source, 2);
        REQUIRE_MSG(!result.frames.empty(), "{}: {}", file, result.status.error);
        bool transparent = false, translucent = false;
        for (const auto& frame : result.frames)
            for (std::size_t i = 3; i < frame.size(); i += 4) {
                transparent |= frame[i] < 32;
                translucent |= frame[i] > 100 && frame[i] < 160;
            }
        CHECK_MSG(transparent && translucent, "{} lost alpha range", file);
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
    if (QMediaDevices::audioOutputs().isEmpty()) {
        CHECK_MSG(result.status.error.find("requires an active Windows audio output") !=
                      std::string::npos,
                  "Missing playback endpoint must be reported: {}", result.status.error);
        std::printf("Browser audio: no playback endpoint; visible error verified, video works\n");
        return;
    }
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
    if (argc == 2 && std::string_view(argv[1]) == "--capture-audio") {
        std::string error;
        std::string video;
        for (const auto& camera : QMediaDevices::videoInputs())
            if (camera.description().contains("4K60", Qt::CaseInsensitive))
                video = camera.id().toStdString();
        const auto paired = munkicast::capture::video_audio_device(video, error);
        std::printf("Capture-card audio endpoint=%s error=%s\n", paired.c_str(), error.c_str());
        if (paired.empty())
            return 1;
        std::mutex mutex;
        std::condition_variable ready;
        std::size_t samples = 0, nonzero = 0, blocks = 0;
        float peak = 0;
        double squares = 0;
        auto capture = munkicast::capture::AudioCapture::open(
            paired, false,
            [&](auto pcm) {
                std::lock_guard lock(mutex);
                ++blocks;
                samples += pcm.size();
                for (const auto value : pcm) {
                    nonzero += value != 0;
                    peak = std::max(peak, std::abs(value));
                    squares += double(value) * value;
                }
                ready.notify_one();
            },
            error, true);
        if (!capture) {
            std::printf("Capture-card audio failed: %s\n", error.c_str());
            return 1;
        }
        std::unique_lock lock(mutex);
        ready.wait_for(lock, std::chrono::seconds(10), [&] { return samples >= 48000 * 2 * 8; });
        std::printf("Capture-card audio blocks=%zu samples=%zu nonzero=%zu peak=%.8f rms=%.8f\n",
                    blocks, samples, nonzero, double(peak),
                    std::sqrt(squares / std::max<std::size_t>(1, samples)));
        return samples >= 48000 * 2 * 8 && peak > 0.00001f ? 0 : 1;
    }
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
    if (argc == 2 && std::string_view(argv[1]) == "--cursor-check") {
        const auto dpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        POINT original{};
        GetCursorPos(&original);
        const wchar_t* title = L"MunkiCast cursor fixture";
        WNDCLASSW cls{};
        cls.lpfnWndProc = DefWindowProcW;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = title;
        cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        cls.hbrBackground = CreateSolidBrush(RGB(220, 30, 40));
        if (!RegisterClassW(&cls))
            return 1;
        const auto window = CreateWindowExW(0, title, title, WS_POPUP, 40, 40, 300, 200, nullptr,
                                            nullptr, cls.hInstance, nullptr);
        ShowWindow(window, SW_SHOW);
        SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetCursorPos(100, 100);
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        UpdateWindow(window);
        ::Sleep(150);
        int changed = 0;
        std::string error;
        for (const auto& screen : munkicast::capture::list_screens(error)) {
            const auto sample = [&](bool show_cursor) {
                auto capture = munkicast::capture::DesktopCapture::open(screen.name, show_cursor);
                std::shared_ptr<const munkicast::capture::VideoFrame> frame;
                if (!capture) {
                    error = capture.error();
                    return frame;
                }
                for (int attempt = 0; attempt < 50 && !frame; ++attempt) {
                    frame = (*capture)->frame(error);
                    ::Sleep(10);
                }
                return frame;
            };
            const auto a = sample(false), b = sample(true);
            if (!a || !b || a->width < 160 || a->height < 160 || a->width != b->width ||
                a->height != b->height)
                continue;
            for (int y = 100; y < 150; ++y)
                for (int x = 100; x < 150; ++x) {
                    const auto index = (std::size_t(y) * a->width + x) * 4;
                    changed +=
                        std::memcmp(a->pixels.data() + index, b->pixels.data() + index, 3) != 0;
                }
            if (changed)
                break;
        }
        SetCursorPos(original.x, original.y);
        DestroyWindow(window);
        DeleteObject(cls.hbrBackground);
        UnregisterClassW(title, cls.hInstance);
        SetThreadDpiAwarenessContext(dpi);
        std::printf("Desktop cursor: changed_pixels=%d error=%s\n", changed, error.c_str());
        return changed >= 10 ? 0 : 1;
    }
    if (argc == 2 && (std::string_view(argv[1]) == "--conversion-benchmark" ||
                      std::string_view(argv[1]) == "--camera-benchmark" ||
                      std::string_view(argv[1]) == "--packed-benchmark")) {
        const bool convert = std::string_view(argv[1]) == "--conversion-benchmark";
        const bool packed = std::string_view(argv[1]) == "--packed-benchmark";
        for (const auto& device : QMediaDevices::videoInputs()) {
            if (!device.description().contains("4K60", Qt::CaseInsensitive))
                continue;
            QCamera camera(device);
            if (device.videoFormats().empty())
                return 1;
            const auto formats = device.videoFormats();
            const auto mode = std::ranges::find_if(formats, [](const auto& format) {
                return format.resolution() == QSize(1920, 1080) && format.maxFrameRate() >= 59.99;
            });
            if (mode == formats.end())
                return 1;
            camera.setCameraFormat(*mode);
            QMediaCaptureSession session;
            QVideoSink sink;
            session.setCamera(&camera);
            session.setVideoSink(&sink);
            CaptureConversion conversion;
            int frames = 0;
            double total_ms = 0;
            auto started = std::chrono::steady_clock::now();
            auto first = started;
            QObject::connect(&sink, &QVideoSink::videoFrameChanged, &app,
                             [&](const QVideoFrame& frame) {
                                 const auto before = std::chrono::steady_clock::now();
                                 if (!frames)
                                     first = before;
                                 if (packed && !CaptureConversion::packed(frame))
                                     return;
                                 if (convert && conversion.image(frame).isNull())
                                     return;
                                 total_ms += std::chrono::duration<double, std::milli>(
                                                 std::chrono::steady_clock::now() - before)
                                                 .count();
                                 ++frames;
                             });
            camera.start();
            while (frames < 180 &&
                   std::chrono::steady_clock::now() - started < std::chrono::seconds(15)) {
                QCoreApplication::processEvents();
                ::Sleep(1);
            }
            camera.stop();
            const auto elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - first).count();
            std::printf("Native camera mode=%d: frames=%d fps=%.3f conversion_ms=%.3f\n",
                        packed    ? 2
                        : convert ? 1
                                  : 0,
                        frames, frames / elapsed, total_ms / std::max(1, frames));
            return frames >= 120 ? 0 : 1;
        }
        return 1;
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
    if (argc == 2 && std::string_view(argv[1]) == "--capture-reconnect") {
        ltest::registry().clear();
        ltest::registry().push_back(
            {"elgato_worker_recovery", [] {
                 auto source = make_source("source.v4l2");
                 for (const auto& camera : QMediaDevices::videoInputs())
                     if (camera.description().contains("4K60", Qt::CaseInsensitive))
                         source.settings["device"] = camera.id().toStdString();
                 REQUIRE(source.settings.contains("device"));
                 source.settings["resolution"] = std::string("1920x1080");
                 source.settings["frameRate"] = std::string("Auto");
                 check_worker_recovery(source, 1920, 1080);
             }});
        return ltest::run_all("windows_capture_reconnect");
    }
    if (argc == 2 && std::string_view(argv[1]) == "--capture-card") {
        for (const auto& camera : QMediaDevices::videoInputs()) {
            if (!camera.description().contains("4K60", Qt::CaseInsensitive))
                continue;
            auto source = make_source("source.v4l2");
            source.settings["device"] = camera.id().toStdString();
            source.settings["resolution"] = std::string("1920x1080");
            source.settings["frameRate"] = std::string("Auto");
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
            const auto result = capture(source, 1, false, 180);
            std::printf("Elgato video: %dx%d frames=%zu negotiated=%.3f received=%.3f error=%s\n",
                        result.width, result.height, result.delivered,
                        result.status.negotiated / 1000.0, result.status.received / 1000.0,
                        result.status.error.c_str());
            if (result.frames.empty() || result.delivered < 180 || result.width != 1920 ||
                result.height != 1080 || result.status.negotiated < 59000 ||
                !result.status.error.empty())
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
