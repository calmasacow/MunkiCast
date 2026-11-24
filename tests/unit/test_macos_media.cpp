// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ltest.hpp"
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
#include <sys/wait.h>
#include <thread>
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
    node.layout.size = {256, 144};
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
    const auto devices = list_video_devices();
    const auto selected = std::ranges::find_if(devices, [&](const auto& device) {
        return device.path == requested || device.name == requested;
    });
    REQUIRE_MSG(selected != devices.end(), "Capture device {} was not found", requested);
    std::string error;
    const auto audio_id = video_audio_device(selected->path, error);
    REQUIRE_MSG(!audio_id.empty(), "{}", error);
    auto project = red_project();
    project.canvases[0].width = 1920; project.canvases[0].height = 1080;
    project.canvases[0].fps = {60, 1};
    project.sources[0].type = "source.v4l2";
    project.sources[0].settings = {{"device", selected->path}, {"audioDevice", audio_id},
        {"resolution", std::string{"1920x1080"}}, {"frameRate", std::string{"60"}},
        {"colourRange", std::string{"Default"}}};
    ldoc::Effect correction;
    correction.id = ldoc::Id::generate();
    correction.type = "filter.color-correction";
    correction.params["saturation"] = 0.2;
    project.sources[0].effects = {correction};
    auto& node = project.scenes[0].roots[0];
    node.layout.size = {1600, 900};
    node.transform.position = {160, 90};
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
    CHECK_MSG(frames >= static_cast<std::uint64_t>(seconds) * 59, "rendered only {} frames", frames);
    CHECK_MSG(lag * 1000 <= frames, "{} of {} frames lagged", lag, frames);
    AVFormatContext* file = nullptr;
    REQUIRE(avformat_open_input(&file, path.c_str(), nullptr, nullptr) >= 0);
    struct File { AVFormatContext** value; ~File() { avformat_close_input(value); } } file_guard{&file};
    REQUIRE(avformat_find_stream_info(file, nullptr) >= 0);
    const int video = av_find_best_stream(file, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    REQUIRE(video >= 0);
    CHECK_EQ(file->streams[video]->codecpar->codec_id, AV_CODEC_ID_HEVC);
    CHECK_EQ(file->streams[video]->codecpar->width, 1920);
}

LTEST_MAIN("macos_media")
