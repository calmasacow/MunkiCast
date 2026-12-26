// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_sources.hpp"
#include "lcapture/desktop_win32.hpp"
#include "lcapture/graphics_win32.hpp"
#include "lcomp/countdown.hpp"
#include "lcomp/preview.hpp"
#include "projectors_win32.hpp"
#include "recorder.hpp"
#include "scene_transitions.hpp"
#include "source_worker.hpp"

#include <QCoreApplication>
#include <charconv>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <lrhi/composite.hpp>
#include <map>
#include <mfapi.h>
#include <set>

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const auto log_path = qEnvironmentVariable("MUNKICAST_RENDER_LOG").toStdWString();
    FILE* diagnostics = nullptr;
    if (!log_path.empty() && ::_wfreopen_s(&diagnostics, log_path.c_str(), L"ab", stderr) != 0)
        return 2;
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
            bool cursor = false, native_failed = false;
            std::unique_ptr<munkicast::capture::GraphicsCapture> native;
            std::unique_ptr<munkicast::capture::DesktopCapture> device;
            std::chrono::steady_clock::time_point retry;
        };

        std::map<std::string, Capture> captures;
        AudioSources audio;

        struct Worker {
            ldoc::Source source;
            bool raw = false;
            std::mutex mu;
            std::shared_ptr<const lcomp::PreviewFrame> frame;
            std::unique_ptr<SourceWorker> process;
        };

        std::map<ldoc::Id, std::unique_ptr<Worker>> workers;
        std::set<std::string> touched;
        std::set<ldoc::Id> touched_workers;
        bool raw_capture = false;
        ID3D11Device* capture_device = nullptr;
        const auto worker_session = [&](const ldoc::Source& source) -> Worker& {
            auto& worker = workers[source.id];
            if (worker && (worker->source.settings != source.settings ||
                           worker->source.type != source.type || worker->raw != raw_capture))
                worker.reset();
            if (!worker) {
                worker = std::make_unique<Worker>();
                worker->source = source;
                worker->raw = raw_capture;
                auto worker_source = source;
                worker_source.settings["worker.rawYuv"] = raw_capture;
                auto* state = worker.get();
                worker->process = std::make_unique<SourceWorker>(
                    worker_source,
                    [state](auto frame) {
                        std::lock_guard lock(state->mu);
                        state->frame = std::move(frame);
                    },
                    [&, id = source.id](auto pcm) { audio.ingest(id, pcm); },
                    !lcomp::timer_flag(source.settings, "transitionStinger"));
            }
            return *worker;
        };
        SceneTransitions transitions;
        const lcomp::FrameSource frames =
            [&](const ldoc::Source& source) -> lcomp::CapturedPicture {
            if (capture_device &&
                (source.type == "source.screen" || source.type == "source.window" ||
                 source.type == "source.game")) {
                const auto key = source.id.to_string();
                touched.insert(key);
                auto& capture = captures[key];
                const bool window = source.type != "source.screen";
                const auto identity =
                    lcomp::timer_text(source.settings, window ? "window" : "output");
                const auto output = source.type + ":" + identity;
                const bool cursor = lcomp::timer_flag(source.settings, "showCursor");
                if (!lcomp::timer_flag(source.settings, "captureConsent")) {
                    capture.native.reset();
                    capture.device.reset();
                    capture.error = "Capture requires consent in source settings";
                    return {};
                }
                if (capture.output != output || capture.cursor != cursor) {
                    capture.native.reset();
                    capture.device.reset();
                    capture.output = output;
                    capture.cursor = cursor;
                    capture.native_failed = false;
                }
                if (!capture.native && !capture.native_failed) {
                    auto opened = munkicast::capture::GraphicsCapture::open(
                        capture_device, identity, window, cursor);
                    if (opened)
                        capture.native = std::move(*opened);
                    else {
                        capture.native_failed = true;
                        std::fprintf(stderr,
                                     "Native GPU capture unavailable: %s; using capture fallback\n",
                                     opened.error().c_str());
                    }
                }
                if (capture.native) {
                    auto frame = capture.native->frame(capture.error);
                    if (frame) {
                        lcomp::CapturedPicture picture;
                        picture.width = static_cast<int>(frame->allocation->description.Width);
                        picture.height = static_cast<int>(frame->allocation->description.Height);
                        picture.device_image = frame.get();
                        picture.owner = std::move(frame);
                        picture.bgra = true;
                        return picture;
                    }
                    if (capture.error.empty())
                        return {};
                    std::fprintf(stderr, "Native GPU capture stopped: %s; using capture fallback\n",
                                 capture.error.c_str());
                    capture.native.reset();
                    capture.native_failed = true;
                }
            }
            if (source.type != "source.screen") {
                if (source.type == "source.audio-input" || source.type == "source.audio-output")
                    return {};
                touched_workers.insert(source.id);
                auto& session = worker_session(source);
                auto* worker = &session;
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
                picture.yuv = worker->frame->yuv;
                picture.yuv_matrix = worker->frame->yuv_matrix;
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
            const bool cursor = lcomp::timer_flag(source.settings, "showCursor");
            const auto capture_key = capture_device ? source.type + ":" + output : output;
            if (capture_key != capture.output || cursor != capture.cursor) {
                capture.device.reset();
                capture.output = capture_key;
                capture.cursor = cursor;
                capture.retry = {};
            }
            if (!capture.device) {
                if (std::chrono::steady_clock::now() < capture.retry)
                    return {};
                capture.retry = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                auto opened = munkicast::capture::DesktopCapture::open(output, cursor);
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
        const char* backend = std::getenv("MUNKICAST_RENDER_BACKEND");
        const bool require_gpu = backend && std::string_view(backend) == "gpu";
        const bool cpu = (backend && std::string_view(backend) == "cpu") ||
                         (!require_gpu && qEnvironmentVariable("QT_QPA_PLATFORM") == "offscreen");
        munkicast::rhi::VkCtxPtr device;
        std::unique_ptr<munkicast::rhi::GpuCompositor> gpu;
        if (!cpu) {
            std::string error;
            const char* selected = std::getenv("MUNKICAST_RENDER_DEVICE");
            device = munkicast::rhi::vk_init(selected ? selected : "", error);
            if (device)
                gpu = munkicast::rhi::GpuCompositor::create(*device, error);
            if (!gpu && require_gpu)
                throw std::runtime_error(error);
            std::fprintf(stderr, "Windows compositor: %s\n",
                         gpu ? munkicast::rhi::vk_device_name(*device).c_str() : error.c_str());
        }
        raw_capture = bool(gpu);
        capture_device = gpu ? munkicast::rhi::vk_d3d11_device(*device) : nullptr;
        WindowsProjectors displays(device.get());
        bool output_running = false;
        std::set<std::pair<int, int>> warm_outputs;
        bool recording_nv12 = false;
        bool recording_d3d11 = false;
        // Alternate readback ownership with the encode task; no extra full-frame copy.
        std::array<std::shared_ptr<std::vector<std::uint8_t>>, 2> recording_pixels;
        const lcomp::CanvasRenderer render_canvas = [&](const auto& project, const auto& canvas,
                                                        std::uint32_t edge, lcomp::Picture* output,
                                                        bool display_output, auto) {
            // This compositor spells "no preview wanted" as a one-pixel edge.
            if (edge == lcomp::kNoPreviewEdge)
                edge = 1;
            const auto plan_started = std::chrono::steady_clock::now();
            auto plan = lcomp::plan_canvas(transitions.project(project), canvas, frames);
            if (std::getenv("MUNKICAST_GPU_TIMING"))
                std::fprintf(stderr, "Scene plan: %.3f ms, %zu operations\n",
                             std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - plan_started)
                                 .count(),
                             plan.ops.size());
            if (gpu) {
                if (!output_running && warm_outputs.emplace(plan.width, plan.height).second)
                    gpu->prepare_native_output(plan.width, plan.height);
                std::shared_ptr<std::vector<std::uint8_t>> pixels;
                if (output) {
                    output->owner.reset();
                    output->borrowed = nullptr;
                    for (auto& slot : recording_pixels) {
                        if (!slot)
                            slot = std::make_shared<std::vector<std::uint8_t>>();
                        if (slot.use_count() == 1) {
                            pixels = slot;
                            output->pixels.swap(*pixels);
                            break;
                        }
                    }
                }
                std::string error;
                lcomp::Picture display;
                // Projector windows and swapchains belong to a separate device/thread.
                auto picture = gpu->render(plan, edge, error, output, {}, false, recording_nv12,
                                           recording_d3d11, project.canvases.size() == 1,
                                           display_output ? &display : nullptr);
                if (picture) {
                    if (pixels) {
                        output->pixels.swap(*pixels);
                        output->borrowed = pixels->data();
                        output->owner = std::move(pixels);
                    }
                    if (display.windows_frame)
                        displays.publish(canvas, std::move(display.windows_frame));
                    if (std::getenv("MUNKICAST_GPU_TIMING"))
                        std::fprintf(stderr, "Render CPU: %.3f ms\n",
                                     std::chrono::duration<double, std::milli>(
                                         std::chrono::steady_clock::now() - plan_started)
                                         .count());
                    return std::move(*picture);
                }
                (void)displays.control("{\"closeAll\":true}", project);
                if (require_gpu)
                    throw std::runtime_error(error);
                std::fprintf(stderr, "GPU composition failed; CPU fallback: %s\n", error.c_str());
                gpu.reset();
                raw_capture = false;
                capture_device = nullptr;
                captures.clear();
                workers.clear();
                plan = lcomp::plan_canvas(transitions.project(project), canvas, frames);
            }
            auto picture = lcomp::execute_cpu(plan);
            if (output)
                *output = picture;
            return lcomp::preview_size(std::move(picture), edge);
        };
        Recorder recorder(audio);
        recorder.d3d11_device = [&] {
            return gpu ? munkicast::rhi::vk_d3d11_device(*device, true) : nullptr;
        };
        std::mutex encode_mutex;
        std::condition_variable_any encode_ready;
        std::packaged_task<std::optional<lcomp::RecordState>()> encode_job;
        std::jthread encode_thread([&](std::stop_token stop) {
            const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            for (;;) {
                std::packaged_task<std::optional<lcomp::RecordState>()> job;
                {
                    std::unique_lock lock(encode_mutex);
                    encode_ready.wait(lock, stop, [&] { return encode_job.valid(); });
                    if (!encode_job.valid())
                        break;
                    job = std::move(encode_job);
                }
                job();
            }
            if (SUCCEEDED(initialized))
                CoUninitialize();
        });
        // One in-flight encode overlaps the next Vulkan composition. Only the encode task
        // touches Recorder until joined; controls always drain it before changing outputs.
        std::future<std::optional<lcomp::RecordState>> encoding;
        ldoc::Id recording_canvas = ldoc::Id::nil();
        lcomp::RecordHooks recording;
        recording.control = [&](const auto& r, const auto& p) {
            auto pending = encoding.valid() ? encoding.get() : std::nullopt;
            auto state = recorder.control(r, p);
            if (pending) {
                if (!pending->error.empty())
                    state.error = pending->error + (state.error.empty() ? "" : " " + state.error);
                if (!pending->clip_path.empty())
                    state.clip_path = pending->clip_path;
            }
            output_running = recorder.running();
            recording_canvas = recorder.running() ? recorder.canvas() : ldoc::Id::nil();
            recording_nv12 = recorder.takes_host_nv12();
            recording_d3d11 = recorder.takes_device_frames();
            if (r.start && state.running)
                std::fprintf(stderr, "Windows recording input: %s\n",
                             gpu && recording_d3d11  ? "native D3D11 GPU surface"
                             : gpu && recording_nv12 ? "GPU-converted NV12"
                                                     : "RGBA");
            return state;
        };
        recording.wants = [&](const auto& id) { return recording_canvas == id; };
        recording.frame = [&](const auto& id, const auto& p,
                              auto time) -> std::optional<lcomp::RecordState> {
            auto state = encoding.valid() ? encoding.get() : std::nullopt;
            if (state && !state->running) {
                recording_canvas = ldoc::Id::nil();
                return state;
            }
            {
                std::lock_guard lock(encode_mutex);
                encode_job = std::packaged_task<std::optional<lcomp::RecordState>()>(
                    [&, id, picture = p, time] { return recorder.frame(id, picture, time); });
                encoding = encode_job.get_future();
            }
            encode_ready.notify_one();
            return state;
        };
        lcomp::ProjectorHooks projectors;
        projectors.control = [&](const auto& request, const auto& project) {
            return displays.control(request, project);
        };
        projectors.pump = [&](const auto& project) { return displays.pump(project); };
        projectors.wants = [&](const auto& canvas) { return displays.wants(canvas); };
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
            {}, render_canvas,
            [&](const auto& project) {
                std::erase_if(workers,
                              [&](const auto& item) { return !project.source(item.first); });
                for (const auto& source : project.sources)
                    if (source.type == "source.media" &&
                        lcomp::timer_flag(source.settings, "transitionStinger"))
                        (void)worker_session(source);
                const auto& effective = transitions.prepare(
                    project,
                    [&](const auto& source) {
                        auto& worker = worker_session(source);
                        std::lock_guard lock(worker.mu);
                        if (!worker.frame)
                            return false;
                        worker.process->restart();
                        return true;
                    },
                    [&](const auto& p, const auto& scene_id) {
                        const auto warm = [&](auto&& self, const ldoc::Id& id, int depth) -> void {
                            if (depth > 8)
                                return;
                            const auto* scene = p.scene(id);
                            if (!scene)
                                return;
                            const auto walk = [&](auto&& walk_nodes,
                                                  const std::vector<ldoc::Node>& nodes) -> void {
                                for (const auto& node : nodes) {
                                    if (!node.visible)
                                        continue;
                                    if (const auto* children = node.children())
                                        walk_nodes(walk_nodes, *children);
                                    else if (const auto* pre =
                                                 std::get_if<ldoc::PrecompData>(&node.data))
                                        self(self, pre->scene, depth + 1);
                                    else if (const auto* data =
                                                 std::get_if<ldoc::SourceData>(&node.data);
                                             data && data->source)
                                        if (const auto* source = p.source(*data->source);
                                            source && (source->type == "source.media" ||
                                                       source->type == "source.playlist")) {
                                            worker_session(*source).process->set_active(true);
                                            touched_workers.insert(source->id);
                                        }
                                }
                            };
                            walk(walk, scene->roots);
                        };
                        warm(warm, scene_id, 0);
                    });
                return audio.meters(effective);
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
            },
            projectors);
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
