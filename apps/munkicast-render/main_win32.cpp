// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_sources.hpp"
#include "lcapture/desktop_win32.hpp"
#include "lcomp/countdown.hpp"
#include "lcomp/preview.hpp"
#include "lencode/native_recorder.hpp"
#include "source_worker.hpp"

#include <QCoreApplication>
#include <charconv>
#include <cstdio>
#include <map>
#include <mfapi.h>
#include <set>

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc != 2 || !std::string_view(argv[1]).starts_with("--channel-handle="))
        return 2;
    const auto spec = std::string_view(argv[1]).substr(17);
    std::uintptr_t value = 0;
    const auto parsed = std::from_chars(spec.data(), spec.data() + spec.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != spec.data() + spec.size() || !value)
        return 2;
    const auto handle = reinterpret_cast<HANDLE>(value);
    if (!SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0))
        return 2;
    const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com))
        return 3;
    const auto media = MFStartup(MF_VERSION);
    if (FAILED(media)) {
        CoUninitialize();
        return 3;
    }
    int result = 0;
    try {
        lipc::Channel channel{lipc::Resource{handle}};

        struct Capture {
            std::string output, error;
            std::unique_ptr<munkicast::capture::DesktopCapture> device;
            std::chrono::steady_clock::time_point retry;
        };

        std::map<std::string, Capture> captures;
        AudioSources audio;

        struct Worker {
            ldoc::Source source;
            std::mutex mu;
            std::shared_ptr<const lcomp::PreviewFrame> frame;
            std::unique_ptr<SourceWorker> process;
        };

        std::map<ldoc::Id, std::unique_ptr<Worker>> workers;
        std::set<std::string> touched;
        std::set<ldoc::Id> touched_workers;
        const lcomp::FrameSource frames =
            [&](const ldoc::Source& source) -> lcomp::CapturedPicture {
            if (source.type != "source.screen") {
                if (source.type == "source.audio-input" || source.type == "source.audio-output")
                    return {};
                touched_workers.insert(source.id);
                auto& worker = workers[source.id];
                if (worker && (worker->source.settings != source.settings ||
                               worker->source.type != source.type))
                    worker.reset();
                if (!worker) {
                    worker = std::make_unique<Worker>();
                    worker->source = source;
                    auto* state = worker.get();
                    worker->process = std::make_unique<SourceWorker>(
                        source,
                        [state](auto frame) {
                            std::lock_guard lock(state->mu);
                            state->frame = std::move(frame);
                        },
                        [&, id = source.id](auto pcm) { audio.ingest(id, pcm); });
                }
                worker->process->set_active(true);
                std::lock_guard lock(worker->mu);
                if (!worker->frame)
                    return {};
                lcomp::CapturedPicture picture;
                picture.width = worker->frame->width;
                picture.height = worker->frame->height;
                picture.pixels = worker->frame->bytes().data();
                picture.size = worker->frame->bytes().size();
                picture.owner = worker->frame;
                picture.bgra = false;
                return picture;
            }
            const auto key = source.id.to_string();
            touched.insert(key);
            auto& capture = captures[key];
            const auto output = lcomp::timer_text(source.settings, "output");
            if (!lcomp::timer_flag(source.settings, "captureConsent")) {
                capture.device.reset();
                capture.error = "Screen capture requires consent in source settings";
                return {};
            }
            if (lcomp::timer_flag(source.settings, "showCursor")) {
                capture.device.reset();
                capture.error = "Cursor composition is unavailable in the Windows MVP";
                return {};
            }
            if (output != capture.output) {
                capture.device.reset();
                capture.output = output;
                capture.retry = {};
            }
            if (!capture.device) {
                if (std::chrono::steady_clock::now() < capture.retry)
                    return {};
                capture.retry = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                auto opened = munkicast::capture::DesktopCapture::open(output);
                if (!opened) {
                    capture.error = opened.error();
                    return {};
                }
                capture.device = std::move(*opened);
            }
            auto frame = capture.device->frame(capture.error);
            if (!frame) {
                if (!capture.error.empty())
                    capture.device.reset();
                return {};
            }
            lcomp::CapturedPicture picture;
            picture.width = frame->width;
            picture.height = frame->height;
            picture.pixels = frame->pixels.data();
            picture.size = frame->pixels.size();
            picture.owner = std::move(frame);
            return picture;
        };
        lencode::NativeRecorder recorder([&](const auto& bus) { audio.tap(bus); },
                                         [&] { return audio.drain_tap(); });
        lcomp::RecordHooks recording;
        recording.control = [&](const auto& r, const auto& p) { return recorder.control(r, p); };
        recording.wants = [&](const auto& id) { return recorder.wants(id); };
        recording.frame = [&](const auto& id, const auto& p, auto time) {
            return recorder.frame(id, p, time);
        };
        const auto served = lcomp::serve_preview(
            std::move(channel), frames,
            [&] {
                std::erase_if(captures,
                              [&](const auto& item) { return !touched.contains(item.first); });
                touched.clear();
                std::erase_if(workers, [&](const auto& item) {
                    if (touched_workers.contains(item.first))
                        return false;
                    const auto& source = item.second->source;
                    const bool shutdown = lcomp::timer_flag(
                        source.settings, source.type == "source.v4l2"      ? "deactivateWhenHidden"
                                         : source.type == "source.browser" ? "shutdownWhenHidden"
                                                                           : "closeWhenInactive");
                    if (!shutdown)
                        item.second->process->set_active(false);
                    return shutdown;
                });
                touched_workers.clear();
            },
            {}, {},
            [&](const auto& project) {
                std::erase_if(workers,
                              [&](const auto& item) { return !project.source(item.first); });
                return audio.meters(project);
            },
            {}, recording,
            [&] {
                std::vector<lcomp::CaptureState> states;
                for (const auto& [key, capture] : captures)
                    if (auto id = ldoc::Id::parse(key))
                        states.push_back({*id, 0, 0, capture.error});
                const auto audio_states = audio.capture_states();
                for (const auto& [id, worker] : workers) {
                    auto state = worker->process->status();
                    for (const auto& input : audio_states)
                        if (input.source == id)
                            state.error += (state.error.empty() ? "" : "; ") + input.error;
                    states.push_back(std::move(state));
                }
                for (const auto& state : audio_states)
                    if (!workers.contains(state.source))
                        states.push_back(state);
                return states;
            });
        if (!served) {
            std::fprintf(stderr, "renderer: %s\n", served.error().c_str());
            result = 1;
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "renderer: %s\n", error.what());
        result = 1;
    } catch (...) {
        result = 1;
    }
    MFShutdown();
    CoUninitialize();
    return result;
}
