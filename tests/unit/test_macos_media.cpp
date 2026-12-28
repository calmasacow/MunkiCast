// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ltest.hpp"
#include <CoreVideo/CoreVideo.h>
#undef nil
#include <lcomp/preview.hpp>
#include <lcapture/screen.hpp>
#include <lcapture/video.hpp>
#include <lcapture/audio.hpp>
#include <lencode/encoder.hpp>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <cstdlib>
#include <ldoc/project_io.hpp>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <format>
#include <sys/wait.h>
#include <thread>
#include <cstring>
#include <unistd.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace {
struct Renderer {
    pid_t pid = -1;
    float peak = 0;
    std::unique_ptr<lcomp::PreviewLink> link;
    Renderer() {
        auto ends = lipc::Channel::pair();
        REQUIRE(ends.has_value());
        auto spawned = lcomp::spawn_renderer(MUNKICAST_RENDER, std::move(ends->second).take_socket());
        REQUIRE(spawned.has_value());
        pid = *spawned;
        link = std::make_unique<lcomp::PreviewLink>(std::move(ends->first));
        REQUIRE(link->take_hello(5000).has_value());
    }
    ~Renderer() {
        link->quit();
        link->close();
        for (int i = 0; i < 100; ++i) {
            int status = 0;
            if (::waitpid(pid, &status, WNOHANG) == pid) {
                CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        CHECK_MSG(false, "renderer did not exit after Quit");
    }
    lcomp::PreviewFrame commit(const ldoc::Project& project) {
        REQUIRE(link->send_project(project).has_value());
        lcomp::PreviewFrame frame;
        for (int i = 0; i < 20; ++i) {
            auto event = link->receive(2000);
            REQUIRE(event.has_value() && event->has_value());
            const auto& got = **event;
            REQUIRE(got.kind != lcomp::PreviewEvent::Kind::PeerGone);
            REQUIRE(got.kind != lcomp::PreviewEvent::Kind::Fault);
            if (got.kind == lcomp::PreviewEvent::Kind::Audio)
                for (const auto& level : got.audio) peak = std::max(peak, level.left);
            if (got.kind == lcomp::PreviewEvent::Kind::Frame) frame = got.frame;
            if (got.kind == lcomp::PreviewEvent::Kind::Ack) return frame;
        }
        REQUIRE_MSG(false, "renderer did not acknowledge the project");
        return frame;
    }
    void record(bool start, const ldoc::Id& encode, const std::filesystem::path& path) {
        REQUIRE(link->send_record({start, encode, path.string()}).has_value());
        for (int i = 0; i < 20; ++i) {
            auto event = link->receive(2000);
            REQUIRE(event.has_value() && event->has_value());
            const auto& got = **event;
            if (got.kind == lcomp::PreviewEvent::Kind::Record && got.record.control_reply) {
                REQUIRE_MSG(got.record.error.empty(), "{}", got.record.error);
                CHECK_EQ(got.record.running, start);
                return;
            }
        }
        REQUIRE_MSG(false, "renderer did not acknowledge recording control");
    }
};

ldoc::Project red_project() {
    auto project = ldoc::make_default_project("macOS smoke");
    project.canvases[0].width = project.canvases[0].height = 32;
    project.canvases[0].fps = {30, 1};
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.name = "Red";
    source.type = "source.color";
    source.settings["color"] = ldoc::Rgba::from_srgb8(255, 0, 0);
    source.settings["width"] = source.settings["height"] = std::int64_t{32};
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Red");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    project.sources = {source};
    project.scenes[0].roots = {node};
    return project;
}
}

namespace {
void record_native_project(const std::string& implementation, const std::string& codec = "h264",
                           const std::string& rate = "cbr", bool resize = false) {
    auto project = red_project();
    const int width = implementation == "videotoolbox" ? 1920 : 256;
    const int height = implementation == "videotoolbox" ? 1080 : 144;
    project.canvases[0].width = width; project.canvases[0].height = height;
    project.canvases[0].fps = {60000, 1001};
    project.sources[0].settings["width"] = static_cast<std::int64_t>(width);
    project.sources[0].settings["height"] = static_cast<std::int64_t>(height);
    ldoc::Encode encode;
    encode.id = ldoc::Id::generate();
    encode.canvas = project.canvases[0].id;
    encode.encoder.implementation = implementation;
    encode.encoder.codec = codec;
    encode.encoder.rate_control = rate;
    if (resize) {
        encode.rescale = ldoc::Vec2{1280, 720};
        encode.encoder.extra["rescale_filter"] = std::string{"bilinear"};
    }
    if (implementation == "videotoolbox") {
        // Stale software presets must not leak into a selected hardware encoder.
        encode.encoder.preset = "medium";
        const auto cfg = munkicast::encode::runtime_config(encode, {}, project.canvases[0], "");
        CHECK(!cfg.video_options.contains("preset"));
        CHECK_EQ(cfg.force_tier, codec + "_videotoolbox");
        CHECK_EQ(cfg.video_options.at("constant_bit_rate"), rate == "cbr" ? "1" : "0");
    }
    project.encodes = {encode};
    const auto root = std::filesystem::temp_directory_path() / ("munkicast-macos-" + project.id.to_string());
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } cleanup{root};
    REQUIRE(ldoc::create_project(project, root).has_value());
    auto opened = ldoc::open_project(root);
    REQUIRE(opened.has_value());
    Renderer renderer;
    const auto frame = renderer.commit(opened->project);
    REQUIRE(frame.status == lcomp::PictureStatus::Complete);
    REQUIRE(frame.pixels.size() == static_cast<std::size_t>(frame.width) *
                                      static_cast<std::size_t>(frame.height) * 4);
    CHECK(frame.pixels[0] == 255 && frame.pixels[1] == 0 && frame.pixels[2] == 0);
    const auto path = root / "recording.mkv";
    renderer.record(true, encode.id, path);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    renderer.record(false, encode.id, path);
    AVFormatContext* file = nullptr;
    REQUIRE(avformat_open_input(&file, path.c_str(), nullptr, nullptr) >= 0);
    struct File { AVFormatContext** value; ~File() { avformat_close_input(value); } } file_guard{&file};
    REQUIRE(avformat_find_stream_info(file, nullptr) >= 0);
    const int video = av_find_best_stream(file, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    REQUIRE(video >= 0);
    CHECK_EQ(file->streams[video]->codecpar->codec_id,
             codec == "hevc" ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
    CHECK_NEAR(av_q2d(file->streams[video]->avg_frame_rate), 60000.0 / 1001, 0.001);
    CHECK_EQ(file->streams[video]->codecpar->color_space, AVCOL_SPC_BT709);
    auto* decoder = avcodec_alloc_context3(nullptr);
    REQUIRE(decoder);
    struct Decoder { AVCodecContext** value; ~Decoder() { avcodec_free_context(value); } } decoder_guard{&decoder};
    REQUIRE(avcodec_parameters_to_context(decoder, file->streams[video]->codecpar) >= 0);
    REQUIRE(avcodec_open2(decoder, avcodec_find_decoder(decoder->codec_id), nullptr) >= 0);
    auto* packet = av_packet_alloc();
    auto* decoded = av_frame_alloc();
    REQUIRE(packet && decoded);
    bool have_frame = false;
    while (av_read_frame(file, packet) >= 0) {
        if (packet->stream_index == video && avcodec_send_packet(decoder, packet) >= 0 &&
            avcodec_receive_frame(decoder, decoded) >= 0) {
            have_frame = true;
            av_packet_unref(packet);
            break;
        }
        av_packet_unref(packet);
    }
    CHECK(have_frame);
    CHECK(decoded->width == (resize ? 1280 : width) && decoded->height == (resize ? 720 : height));
    if (have_frame) {
        // Rec.709 limited-range red, after RGB conversion, hardware encoding and decoding.
        CHECK(std::abs(decoded->data[0][0] - 63) < 8);
        CHECK(std::abs(decoded->data[1][0] - 102) < 8);
        CHECK(std::abs(decoded->data[2][0] - 240) < 8);
    }
    av_frame_free(&decoded);
    av_packet_free(&packet);
}
}

LTEST_CASE(the_native_renderer_opens_an_apfs_project_and_records_decodable_h264) {
    record_native_project("x264");
}

LTEST_CASE(native_hardware_encoders_record_decodable_h264_and_hevc_when_requested) {
    if (!std::getenv("MUNKICAST_TEST_VIDEOTOOLBOX")) return;
    record_native_project("videotoolbox");
    record_native_project("videotoolbox", "h264", "vbr");
    record_native_project("videotoolbox", "hevc");
    record_native_project("videotoolbox", "hevc", "vbr");
    record_native_project("videotoolbox", "h264", "cbr", true);
    record_native_project("videotoolbox", "hevc", "vbr", true);
}

LTEST_CASE(the_native_source_worker_delivers_text_through_shared_memory) {
    auto project = red_project();
    project.sources[0].type = "source.text";
    project.sources[0].settings["text"] = std::string{"Mac"};
    Renderer renderer;
    bool complete = false;
    for (int i = 0; i < 100 && !complete; ++i) {
        const auto frame = renderer.commit(project);
        complete = frame.status == lcomp::PictureStatus::Complete && !frame.pixels.empty();
        if (!complete) std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    CHECK(complete);
}
LTEST_CASE(native_media_delivers_video_and_routed_audio) {
    auto project = red_project();
    project.sources[0].type = "source.media";
    project.sources[0].settings["localFile"] = std::string{MUNKICAST_IMAGE_FIXTURES} + "/alpha-tone.webm";
    project.sources[0].settings["loop"] = true;
    std::get<ldoc::SourceData>(project.scenes[0].roots[0].data).audio.bus = project.buses[0].id;
    Renderer renderer;
    bool complete = false;
    for (int i = 0; i < 200 && (!complete || renderer.peak < 0.001f); ++i) {
        const auto frame = renderer.commit(project);
        complete = complete || frame.status == lcomp::PictureStatus::Complete;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    CHECK(complete);
    CHECK(renderer.peak > 0.001f);
}

LTEST_CASE(media_files_keep_their_colours) {
    const auto folder = std::filesystem::temp_directory_path() /
                        ("munkicast-colours-" + std::to_string(::getpid()));
    std::filesystem::create_directories(folder);
    const std::string bt709 = "scale=out_color_matrix=bt709:out_range=tv,format=";
    const std::string tags = " -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv ";
    const std::vector<std::pair<std::string, std::string>> files{
        {"h264.mp4", bt709 + "yuv420p" + tags + "-c:v libx264"},
        {"hevc.mp4", bt709 + "yuv420p10le" + tags + "-c:v libx265 -x265-params log-level=error"},
        {"prores.mov", bt709 + "yuv422p10le" + tags + "-c:v prores_ks"},
        {"small.mp4", "scale=640:360:out_color_matrix=bt601:out_range=tv,format=yuv420p "
                      "-colorspace smpte170m -color_range tv -c:v libx264"}};
    const char* was = std::getenv("MUNKICAST_RENDER_BACKEND");
    const std::string before = was ? was : "";
    for (const auto& [name, how] : files) {
        const auto path = (folder / name).string();
        if (std::system(("ffmpeg -v error -y -f lavfi -i color=0xC83C28:s=1280x720:r=30:d=1 -vf " + how +
                         " " + path).c_str()) != 0) {
            std::fprintf(stderr, "       %s could not be made here\n", name.c_str());
            continue;
        }
        for (const char* backend : {"cpu", "gpu"}) {
            if (backend == std::string_view{"gpu"} && !std::getenv("MUNKICAST_TEST_METAL")) continue;
            ::setenv("MUNKICAST_RENDER_BACKEND", backend, 1);
            for (const bool hardware : {true, false}) {
                auto project = red_project();
                auto& source = project.sources[0];
                source.type = "source.media";
                source.settings["localFile"] = path;
                source.settings["loop"] = true;
                source.settings["hardwareDecode"] = hardware;
                source.settings.erase("color");
                Renderer renderer;
                lcomp::PreviewFrame frame;
                bool right = false;
                std::string got = "nothing";
                for (int i = 0; i < 100 && !right; ++i) {
                    frame = renderer.commit(project);
                    if (const auto bytes = frame.bytes(); !bytes.empty()) {
                        const auto* p = bytes.data() + std::size_t(16) * frame.stride + 16 * 4;
                        got = std::format("{},{},{}", p[0], p[1], p[2]);
                        right = std::abs(p[0] - 200) < 8 && std::abs(p[1] - 60) < 8 && std::abs(p[2] - 40) < 8;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                }
                CHECK_MSG(right, "{} on the {}, {} decoder: {}", name, backend,
                          hardware ? "hardware" : "software", got);
            }
        }
    }
    if (was) ::setenv("MUNKICAST_RENDER_BACKEND", before.c_str(), 1);
    else ::unsetenv("MUNKICAST_RENDER_BACKEND");
    std::filesystem::remove_all(folder);
}

LTEST_CASE(screen_capture_delivers_native_pixels_when_acceptance_is_requested) {
    if (!std::getenv("MUNKICAST_TEST_SCREEN_CAPTURE")) {
        std::fprintf(stderr, "       screen capture acceptance requires MUNKICAST_TEST_SCREEN_CAPTURE=1\n");
        return;
    }
    std::string error;
    auto screens = munkicast::capture::list_screens(error);
    REQUIRE_MSG(!screens.empty(), "{}", error);
    auto capture = munkicast::capture::ScreenCapture::open(screens[0].name, true, error);
    REQUIRE_MSG(capture != nullptr, "{}", error);
    std::mutex mutex;
    std::condition_variable ready;
    bool received = false;
    capture->start([&](auto pixels) {
        std::lock_guard lock(mutex);
        received = pixels.size() == static_cast<std::size_t>(capture->width()) * capture->height() * 4;
        ready.notify_one();
    });
    {
        std::unique_lock lock(mutex);
        ready.wait_for(lock, std::chrono::seconds(10), [&] { return received; });
    }
    capture->stop();
    REQUIRE_MSG(received, "{}", capture->last_error());
}

LTEST_CASE(native_devices_reject_missing_inputs_without_falling_back) {
    std::string error;
    CHECK(!munkicast::capture::VideoCapture::open("munkicast-missing-device", "1920x1080", "60",
        "Default", error));
    CHECK(!error.empty());
    CHECK(munkicast::capture::video_audio_device("munkicast-missing-device", error).empty());
    CHECK(!error.empty());
    CHECK(!munkicast::capture::AudioCapture::open("munkicast-missing-device", false,
        [](auto) {}, error, true));
    CHECK(!error.empty());
    CHECK(munkicast::capture::list_video_formats("munkicast-missing-device").empty());
    const auto devices = munkicast::capture::list_video_devices();
    if (!devices.empty()) {
        const auto& id = devices.front().path;
        CHECK(!munkicast::capture::VideoCapture::open(id, "1920x1080junk", "60", "Default", error));
        CHECK(error == "Invalid capture resolution.");
        CHECK(!munkicast::capture::VideoCapture::open(id, "Leave unchanged", "nan", "Default", error));
        CHECK(error == "Invalid capture frame rate.");
        CHECK(!munkicast::capture::VideoCapture::open(id, "Match incoming signal", "60", "Default", error));
        CHECK(error.find("does not report HDMI input timing") != std::string::npos);
    }
}

LTEST_CASE(native_capture_card_delivers_video_audio_and_renderer_preview_when_requested) {
    using namespace munkicast::capture;
    const auto* requested = std::getenv("MUNKICAST_TEST_VIDEO_DEVICE");
    if (!requested) return;
    const auto devices = list_video_devices();
    const auto selected = std::ranges::find_if(devices, [&](const auto& device) {
        return device.path == requested || device.name == requested;
    });
    REQUIRE_MSG(selected != devices.end(), "Capture device {} was not found", requested);
    std::string error;
    const auto audio_id = video_audio_device(selected->path, error);
    REQUIRE_MSG(!audio_id.empty(), "{}", error);
    std::fprintf(stderr, "       video=%s audio=%s\n", selected->path.c_str(), audio_id.c_str());
    REQUIRE(!list_video_formats(selected->path).empty());
    auto video = VideoCapture::open(selected->path, "1920x1080", "60", "Default", error);
    const auto video_error = error;
    std::mutex mutex;
    std::condition_variable ready;
    int frames = 0;
    std::size_t audio_samples = 0;
    double peak = 0;
    bool valid = true;
    std::chrono::steady_clock::time_point first_frame{}, last_frame{};
    std::shared_ptr<const VideoFrame> retained;
    std::vector<std::uint8_t> retained_pixels;
    // Request both privacy permissions even when the first is still pending.
    auto audio = AudioCapture::open(audio_id, false, [&](auto samples) {
        std::lock_guard lock(mutex);
        audio_samples += samples.size();
        for (const auto sample : samples) {
            valid = valid && std::isfinite(sample);
            peak = std::max(peak, static_cast<double>(std::abs(sample)));
        }
        ready.notify_one();
    }, error, true);
    REQUIRE_MSG(video != nullptr, "{}", video_error);
    REQUIRE_MSG(audio != nullptr, "{}", error);
    CHECK_NEAR(video->negotiated_fps(), 60, .01);
    video->start([&](auto frame) {
        std::lock_guard lock(mutex);
        last_frame = std::chrono::steady_clock::now();
        if (frames == 0) first_frame = last_frame;
        valid = valid && frame->width == 1920 && frame->height == 1080 &&
            frame->pixels.size() == 1920 * 1080 * 4 && frame->captured_at !=
                std::chrono::steady_clock::time_point{};
        if (!retained) { retained = frame; retained_pixels = frame->pixels; }
        ++frames;
        ready.notify_one();
    });
    {
        std::unique_lock lock(mutex);
        ready.wait_for(lock, std::chrono::seconds(10), [&] {
            return frames >= 60 && audio_samples >= 48000 * 2;
        });
    }
    video->stop();
    audio.reset();
    REQUIRE_MSG(frames >= 60, "received {} frames: {}", frames, video->last_error());
    const auto received_fps = (frames - 1) / std::chrono::duration<double>(last_frame - first_frame).count();
    CHECK_MSG(received_fps >= 45, "60 fps mode delivered only {:.2f} fps", received_fps);
    REQUIRE_MSG(audio_samples >= 48000 * 2, "received {} audio samples", audio_samples);
    CHECK(valid);
    CHECK(retained && retained->pixels == retained_pixels);
    std::fprintf(stderr, "       %d frames, %zu audio samples, peak=%.4f\n", frames, audio_samples, peak);
    video.reset();
    auto project = red_project();
    project.canvases[0].width = 256; project.canvases[0].height = 144;
    project.sources[0].type = "source.v4l2";
    project.sources[0].settings = {{"device", selected->path}, {"audioDevice", audio_id},
        {"resolution", std::string{"1920x1080"}}, {"frameRate", std::string{"60"}},
        {"colourRange", std::string{"Default"}}};
    auto& node = project.scenes[0].roots[0];
    node.layout.size = {1.0, 1.0}; // The whole canvas (ADR-0070).
    std::get<ldoc::SourceData>(node.data).audio.bus = project.buses[0].id;
    Renderer renderer;
    bool complete = false;
    for (int i = 0; i < 100 && !complete; ++i) {
        const auto frame = renderer.commit(project);
        complete = frame.status == lcomp::PictureStatus::Complete && frame.width == 256 &&
            frame.height == 144 && !frame.pixels.empty();
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    CHECK(complete);
}

// Opt-in soak: MUNKICAST_TEST_VIDEO_DEVICE plus MUNKICAST_TEST_CAPTURE_SOAK=<seconds>.
// A 1080p60 capture with letterbox and colour correction records HEVC via VideoToolbox.
LTEST_CASE(native_capture_card_records_filtered_1080p60_without_render_lag_when_requested) {
    using namespace munkicast::capture;
    const auto* requested = std::getenv("MUNKICAST_TEST_VIDEO_DEVICE");
    const auto* soak = std::getenv("MUNKICAST_TEST_CAPTURE_SOAK");
    if (!requested || !soak) return;
    const int seconds = std::clamp(std::atoi(soak), 2, 36000);
    // Optional: MUNKICAST_TEST_CAPTURE_MODE=2560x1440@120, MUNKICAST_TEST_CAPTURE_BACKEND=cmio|avfoundation.
    std::string resolution = "1920x1080", rate = "60";
    if (const auto* mode = std::getenv("MUNKICAST_TEST_CAPTURE_MODE")) {
        const std::string value = mode;
        const auto at = value.find('@');
        REQUIRE_MSG(at != std::string::npos, "capture mode {} is not WxH@fps", value);
        resolution = value.substr(0, at);
        rate = value.substr(at + 1);
    }
    const auto x = resolution.find('x');
    REQUIRE(x != std::string::npos);
    const int width = std::atoi(resolution.c_str()), height = std::atoi(resolution.c_str() + x + 1);
    const double fps = std::atof(rate.c_str());
    REQUIRE(width > 0 && height > 0 && fps > 0);
    const auto devices = list_video_devices();
    const auto selected = std::ranges::find_if(devices, [&](const auto& device) {
        return device.path == requested || device.name == requested;
    });
    REQUIRE_MSG(selected != devices.end(), "Capture device {} was not found", requested);
    std::string error;
    const auto audio_id = video_audio_device(selected->path, error);
    REQUIRE_MSG(!audio_id.empty(), "{}", error);
    auto project = red_project();
    project.canvases[0].width = width; project.canvases[0].height = height;
    project.canvases[0].fps = {static_cast<std::int32_t>(std::lround(fps)), 1};
    project.sources[0].type = "source.v4l2";
    project.sources[0].settings = {{"device", selected->path}, {"audioDevice", audio_id},
        {"resolution", resolution}, {"frameRate", rate},
        {"colourRange", std::string{"Default"}}};
    if (const auto* backend = std::getenv("MUNKICAST_TEST_CAPTURE_BACKEND"))
        project.sources[0].settings["useCoreMediaIO"] = std::string_view{backend} == "cmio";
    ldoc::Effect correction;
    correction.id = ldoc::Id::generate();
    correction.type = "filter.color-correction";
    correction.params["saturation"] = 0.2;
    project.sources[0].effects = {correction};
    auto& node = project.scenes[0].roots[0];
    // Letterboxed inside the canvas; fractions of it (ADR-0070).
    node.layout.size = {5.0 / 6, 5.0 / 6};
    node.transform.position = {1.0 / 12, 1.0 / 12};
    std::get<ldoc::SourceData>(node.data).audio.bus = project.buses[0].id;
    ldoc::Encode encode;
    encode.id = ldoc::Id::generate();
    encode.canvas = project.canvases[0].id;
    encode.encoder.implementation = "videotoolbox";
    encode.encoder.codec = "hevc";
    encode.encoder.rate_control = "cbr";
    project.encodes = {encode};
    const auto root = std::filesystem::temp_directory_path() / ("munkicast-soak-" + project.id.to_string());
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } cleanup{root};
    REQUIRE(ldoc::create_project(project, root).has_value());
    Renderer renderer;
    lcomp::PreviewFrame frame;
    for (int i = 0; i < 200 && frame.status != lcomp::PictureStatus::Complete; ++i) {
        frame = renderer.commit(project);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    REQUIRE_MSG(frame.status == lcomp::PictureStatus::Complete, "capture never produced a frame");
    const auto path = root / "soak.mkv";
    const auto before = renderer.commit(project);
    renderer.record(true, encode.id, path);
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    const auto after = renderer.commit(project);
    renderer.record(false, encode.id, path);
    const auto frames = after.rendered_frames - before.rendered_frames;
    const auto lag = after.render_lag_frames - before.render_lag_frames;
    // render_ns is the renderer's cumulative render time; report the per-frame average.
    const double average_ms = frames ? double(after.render_ns - before.render_ns) / double(frames) / 1e6 : 0;
    std::fprintf(stderr, "       soak %ds: %llu frames (%.2f fps), %llu lagged, %.2f ms average render\n",
                 seconds, static_cast<unsigned long long>(frames), double(frames) / seconds,
                 static_cast<unsigned long long>(lag), average_ms);
    CHECK_MSG(frames >= static_cast<std::uint64_t>(seconds * (std::lround(fps) - 1)), "rendered only {} frames", frames);
    CHECK_MSG(lag * 1000 <= frames, "{} of {} frames lagged", lag, frames);
    AVFormatContext* file = nullptr;
    REQUIRE(avformat_open_input(&file, path.c_str(), nullptr, nullptr) >= 0);
    struct File { AVFormatContext** value; ~File() { avformat_close_input(value); } } file_guard{&file};
    REQUIRE(avformat_find_stream_info(file, nullptr) >= 0);
    const int video = av_find_best_stream(file, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    REQUIRE(video >= 0);
    CHECK_EQ(file->streams[video]->codecpar->codec_id, AV_CODEC_ID_HEVC);
    CHECK_EQ(file->streams[video]->codecpar->width, width);
}

LTEST_CASE(external_devices_use_coremediaio_by_default_and_apple_cameras_do_not) {
    using namespace munkicast::capture;
    for (const auto& device : list_video_devices()) {
        const bool cmio = cmio_by_default(device.path);
        std::fprintf(stderr, "       %s: %s\n", device.name.c_str(), cmio ? "CoreMediaIO" : "AVFoundation");
        if (device.name.find("FaceTime") != std::string::npos ||
            device.name.find("iPhone") != std::string::npos)
            CHECK_MSG(!cmio, "{} is an Apple camera", device.name);
        if (device.name.find("Elgato") != std::string::npos)
            CHECK_MSG(cmio, "{} is an external capture card", device.name);
    }
    CHECK(!cmio_by_default("no-such-device"));
}

// Opt-in: both backends deliver 1080p60 NV12 IOSurfaces from the named device.
LTEST_CASE(native_capture_card_delivers_through_coremediaio_and_avfoundation_when_requested) {
    using namespace munkicast::capture;
    const auto* requested = std::getenv("MUNKICAST_TEST_VIDEO_DEVICE");
    if (!requested) return;
    const auto devices = list_video_devices();
    const auto selected = std::ranges::find_if(devices, [&](const auto& device) {
        return device.path == requested || device.name == requested;
    });
    REQUIRE_MSG(selected != devices.end(), "Capture device {} was not found", requested);
    // MUNKICAST_TEST_CAPTURE_MODE=WxH@fps follows the signal on the card; default 1080p60.
    std::string resolution = "1920x1080", rate = "60";
    if (const auto* mode = std::getenv("MUNKICAST_TEST_CAPTURE_MODE")) {
        const std::string value = mode;
        const auto at = value.find('@');
        REQUIRE_MSG(at != std::string::npos, "capture mode {} is not WxH@fps", value);
        resolution = value.substr(0, at);
        rate = value.substr(at + 1);
    }
    const int width = std::atoi(resolution.c_str());
    const int height = std::atoi(resolution.c_str() + resolution.find('x') + 1);
    const double fps = std::atof(rate.c_str());
    REQUIRE(width > 0 && height > 0 && fps > 0);
    for (const auto backend : {VideoOptions::Backend::Cmio, VideoOptions::Backend::AVFoundation}) {
        const char* name = backend == VideoOptions::Backend::Cmio ? "CoreMediaIO" : "AVFoundation";
        VideoOptions options;
        options.raw_yuv = true;
        options.backend = backend;
        std::string error;
        auto video = VideoCapture::open(selected->path, resolution, rate, "Default", error, options);
        REQUIRE_MSG(video, "{}: {}", name, error);
        std::mutex mutex;
        std::condition_variable ready;
        int frames = 0, surfaces = 0;
        std::uint32_t last_sequence = 0;
        bool ordered = true, tagged = true;
        std::chrono::steady_clock::time_point first{}, last{};
        std::shared_ptr<const VideoFrame> held;
        video->start([&](std::shared_ptr<const VideoFrame> frame) {
            std::lock_guard lock(mutex);
            const auto now = std::chrono::steady_clock::now();
            if (!frames) first = now;
            last = now;
            ordered = ordered && frame->sequence > last_sequence;
            last_sequence = frame->sequence;
            // The matrix follows the device's tag (the 4K X tags 1440p120 as BT.601); untagged HD
            // frames default to BT.709.
            bool bt709 = frame->height >= 720;
            if (frame->surface)
                if (CFTypeRef matrix = CVBufferCopyAttachment(frame->surface.get(), kCVImageBufferYCbCrMatrixKey, nullptr)) {
                    bt709 = CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2);
                    CFRelease(matrix);
                }
            tagged = tagged && frame->layout == VideoLayout::Nv12 && frame->bt709 == bt709 &&
                     frame->width == width && frame->height == height &&
                     frame->captured_at != std::chrono::steady_clock::time_point{};
            if (frame->surface) ++surfaces;
            if (frames == 10) held = frame;  // Retained frames must stay valid while capture runs.
            ++frames;
            ready.notify_one();
        });
        {
            std::unique_lock lock(mutex);
            ready.wait_for(lock, std::chrono::seconds(10), [&] { return frames >= 180; });
        }
        video->stop();
        std::lock_guard lock(mutex);
        REQUIRE_MSG(frames >= 180, "{} delivered {} frames: {}", name, frames, video->last_error());
        const double measured = (frames - 1) / std::chrono::duration<double>(last - first).count();
        std::fprintf(stderr, "       %s: %d frames at %.2f fps, %d IOSurfaces\n", name, frames, measured, surfaces);
        CHECK_MSG(measured >= fps * .92, "{} delivered only {:.2f} of {:.2f} fps", name, measured, fps);
        CHECK_MSG(surfaces == frames, "{}: {} of {} frames were IOSurfaces", name, surfaces, frames);
        CHECK(ordered);
        CHECK(tagged);
        REQUIRE(held && held->surface);
        CHECK(CVPixelBufferGetWidth(held->surface.get()) == static_cast<std::size_t>(width));
        CHECK(video->last_error().empty());
    }
    // Forcing CoreMediaIO without the GPU compositor is an error, not a silent switch.
    VideoOptions cpu;
    cpu.backend = VideoOptions::Backend::Cmio;
    std::string error;
    CHECK(!VideoCapture::open(selected->path, resolution, rate, "Default", error, cpu));
    CHECK(!error.empty());
}

namespace {
/// The window fixture as a child process with a line-based control pipe.
struct WindowFixture {
    pid_t pid = -1;
    FILE* to = nullptr;
    FILE* from = nullptr;
    std::string id;
    WindowFixture(int width, int height) {
        int in[2], out[2];
        REQUIRE(::pipe(in) == 0 && ::pipe(out) == 0);
        pid = ::fork();
        REQUIRE(pid >= 0);
        if (pid == 0) {
            ::dup2(in[0], 0); ::dup2(out[1], 1);
            ::close(in[0]); ::close(in[1]); ::close(out[0]); ::close(out[1]);
            const auto w = std::to_string(width), h = std::to_string(height);
            ::execl(MUNKICAST_WINDOW_FIXTURE, MUNKICAST_WINDOW_FIXTURE, w.c_str(), h.c_str(), nullptr);
            ::_exit(127);
        }
        ::close(in[0]); ::close(out[1]);
        to = ::fdopen(in[1], "w");
        from = ::fdopen(out[0], "r");
        char line[64] = {};
        REQUIRE_MSG(std::fgets(line, sizeof line, from) && std::strncmp(line, "ready ", 6) == 0,
                    "window fixture did not start");
        id = std::to_string(std::strtol(line + 6, nullptr, 10));
    }
    void command(const char* text, const char* expect) {
        std::fprintf(to, "%s\n", text);
        std::fflush(to);
        char line[64] = {};
        if (expect) REQUIRE(std::fgets(line, sizeof line, from) && std::strncmp(line, expect, std::strlen(expect)) == 0);
    }
    void close() {
        if (pid <= 0) return;
        command("quit", nullptr);
        int status = 0;
        ::waitpid(pid, &status, 0);
        pid = -1;
    }
    ~WindowFixture() {
        if (pid > 0) { ::kill(pid, SIGKILL); ::waitpid(pid, nullptr, 0); }
        if (to) std::fclose(to);
        if (from) std::fclose(from);
    }
};
} // namespace

// Opt-in like screen capture: needs Screen Recording permission and a logged-in display.
LTEST_CASE(window_capture_follows_one_window_through_resize_and_close_when_requested) {
    using namespace munkicast::capture;
    if (!std::getenv("MUNKICAST_TEST_SCREEN_CAPTURE")) return;
    WindowFixture fixture(640, 360);
    std::string error;
    // The fixture's window is listed with its title and owning application.
    std::vector<WlWindowInfo> windows;
    for (int i = 0; i < 20; ++i) {
        windows = list_windows(error);
        if (std::ranges::any_of(windows, [&](const auto& w) { return w.id == fixture.id; })) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const auto listed = std::ranges::find_if(windows, [&](const auto& w) { return w.id == fixture.id; });
    REQUIRE_MSG(listed != windows.end(), "fixture window {} not listed: {}", fixture.id, error);
    CHECK_EQ(listed->title, std::string{"MunkiCast window fixture"});
    CHECK(!listed->app_id.empty());
    int width = 0, height = 0;
    REQUIRE_MSG(window_size(fixture.id, width, height, error), "{}", error);
    CHECK(width >= 640 && height >= 360);  // Content plus title bar, times the display scale.

    auto capture = ScreenCapture::open(fixture.id, false, error, true);
    REQUIRE_MSG(capture, "{}", error);
    CHECK_EQ(static_cast<int>(capture->width()), width);
    CHECK_EQ(static_cast<int>(capture->height()), height);
    std::mutex mutex;
    std::condition_variable ready;
    int frames = 0;
    bool magenta = false;
    capture->start([&](std::vector<std::uint8_t>&& pixels) {
        std::lock_guard lock(mutex);
        // Sample the middle of the content area, well below the title bar. Pixels are BGRA.
        const auto w = capture->width(), h = capture->height();
        const auto* p = pixels.data() + (static_cast<std::size_t>(h) * 2 / 3 * w + w / 2) * 4;
        magenta = magenta || (p[0] > 200 && p[1] < 60 && p[2] > 200);
        ++frames;
        ready.notify_one();
    });
    {
        std::unique_lock lock(mutex);
        ready.wait_for(lock, std::chrono::seconds(10), [&] { return frames > 0 && magenta; });
    }
    REQUIRE_MSG(frames > 0, "no window frames: {}", capture->last_error());
    CHECK_MSG(magenta, "captured window did not show the fixture's colour");
    CHECK(!capture->stale());

    // Resizing the window marks the stream stale so the renderer reopens at the new size.
    fixture.command("size 900 500", "sized");
    for (int i = 0; i < 50 && !capture->stale(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_MSG(capture->stale(), "resize did not mark the window capture stale");
    int resized_w = 0, resized_h = 0;
    REQUIRE(window_size(fixture.id, resized_w, resized_h, error));
    CHECK(resized_w > width && resized_h > height);
    capture->stop();
    capture = ScreenCapture::open(fixture.id, false, error, true);
    REQUIRE_MSG(capture, "{}", error);
    CHECK_EQ(static_cast<int>(capture->width()), resized_w);

    // A closed window is reported rather than drawn as a frozen frame.
    capture->start([](std::vector<std::uint8_t>&&) {});
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    fixture.close();
    for (int i = 0; i < 50 && !capture->stale(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_MSG(capture->stale(), "closing the window did not mark the capture stale");
    capture->stop();
    CHECK(!ScreenCapture::open(fixture.id, false, error, true));
    CHECK_EQ(error, std::string{"The selected window is no longer open."});
    // Invalid IDs are errors too, never another window.
    CHECK(!ScreenCapture::open("not-a-window", false, error, true));
}

// Opt-in: a Window source draws the window through the real renderer and survives a resize.
LTEST_CASE(window_source_renders_through_the_renderer_and_follows_a_resize_when_requested) {
    if (!std::getenv("MUNKICAST_TEST_SCREEN_CAPTURE")) return;
    WindowFixture fixture(640, 360);
    auto project = red_project();
    project.canvases[0].width = 320; project.canvases[0].height = 180;
    project.sources[0].type = "source.window";
    project.sources[0].settings = {{"window", fixture.id}, {"showCursor", false}};
    auto& node = project.scenes[0].roots[0];
    node.layout.size = {1.0, 1.0};
    node.layout.fit = ldoc::FitMode::Stretch;
    Renderer renderer;
    const auto magenta_centre = [](const lcomp::PreviewFrame& frame) {
        if (frame.status != lcomp::PictureStatus::Complete || frame.width <= 0) return false;
        const auto bytes = frame.bytes();
        // RGBA preview; centre of the lower half sits in the content area.
        const auto* p = bytes.data() + (static_cast<std::size_t>(frame.height) * 2 / 3 * frame.stride +
                                        static_cast<std::size_t>(frame.width) / 2 * 4);
        return p[0] > 200 && p[1] < 60 && p[2] > 200;
    };
    bool shown = false;
    for (int i = 0; i < 100 && !shown; ++i) {
        shown = magenta_centre(renderer.commit(project));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    REQUIRE_MSG(shown, "window source never drew the fixture window");
    fixture.command("size 900 500", "sized");
    // The renderer reopens at the new size within about a second and keeps drawing the window.
    bool after = false;
    for (int i = 0; i < 100 && !after; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        after = i > 20 && magenta_centre(renderer.commit(project));
    }
    CHECK_MSG(after, "window source stopped drawing after a resize");
}

namespace {
/// Waits until `capture` delivers a sample louder than `level`.
bool hears(std::mutex& mutex, std::condition_variable& ready, const float& peak, float level) {
    std::unique_lock lock(mutex);
    return ready.wait_for(lock, std::chrono::seconds(8), [&] { return peak > level; });
}
}

LTEST_CASE(monitoring_plays_to_outputs_and_taps_capture_system_and_browser_audio_when_requested) {
    std::string error;
    const auto outputs = munkicast::capture::list_audio_sinks(error);
    CHECK_MSG(error.empty(), "{}", error);
    for (const auto& output : outputs) CHECK(!output.id.empty() && !output.name.empty() && output.monitor);
    if (!std::getenv("MUNKICAST_TEST_SYSTEM_AUDIO")) {
        std::fprintf(stderr, "       system audio acceptance requires MUNKICAST_TEST_SYSTEM_AUDIO=1\n");
        return;
    }
    REQUIRE(!outputs.empty());
    std::mutex mutex;
    std::condition_variable ready;
    float peak = 0;
    const auto listen = [&](std::span<const float> samples) {
        std::lock_guard lock(mutex);
        for (float sample : samples) peak = std::max(peak, std::abs(sample));
        ready.notify_all();
    };
    {   // Monitoring: our own output, heard through a tap on this process.
        auto monitor = munkicast::capture::AudioMonitor::open(error, outputs.front().id);
        REQUIRE_MSG(monitor != nullptr, "{}", error);
        auto tap = munkicast::capture::AudioCapture::open("process:" + std::to_string(::getpid()), false, listen, error);
        REQUIRE_MSG(tap != nullptr, "{}", error);
        std::vector<float> tone(4800 * 2);
        for (int block = 0; block < 40 && peak < 0.1f; ++block) {
            for (std::size_t i = 0; i < tone.size(); i += 2)
                tone[i] = tone[i + 1] = 0.25f * std::sin(static_cast<float>(i / 2) * 2 * 3.14159f * 440 / 48000);
            monitor->write(tone);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        CHECK_MSG(hears(mutex, ready, peak, 0.1f), "monitor tone not heard; peak {}", peak);
    }
    peak = 0;
    {   // System audio: another process playing, caught by the default (global) tap.
        auto tap = munkicast::capture::AudioCapture::open("default", true, listen, error);
        REQUIRE_MSG(tap != nullptr, "{}", error);
        CHECK(std::system("/usr/bin/afplay /System/Library/Sounds/Glass.aiff") == 0);
        CHECK_MSG(hears(mutex, ready, peak, 0.01f), "system audio not heard; peak {}", peak);
    }
    // Browser source: Chromium's WebAudio tone through the source worker into the renderer mix.
    auto project = red_project();
    project.sources[0].type = "source.browser";
    project.sources[0].settings["url"] = std::string{"file://"} + MUNKICAST_IMAGE_FIXTURES + "/browser-tone.html";
    std::get<ldoc::SourceData>(project.scenes[0].roots[0].data).audio.bus = project.buses[0].id;
    Renderer renderer;
    for (int i = 0; i < 300 && renderer.peak < 0.001f; ++i) {
        (void)renderer.commit(project);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    CHECK_MSG(renderer.peak > 0.001f, "browser audio not mixed; peak {}", renderer.peak);
}

LTEST_MAIN("macos_media")
