// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../apps/munkicast-render/scene_transitions.hpp"
#include "../../apps/munkicast-ui/credentials_win32.hpp"
#include "lcapture/audio.hpp"
#include "lcapture/video.hpp"
#include "lcomp/preview.hpp"
#include "ldoc/project_io.hpp"
#include "lencode/encoder.hpp"
#include "lencode/hardware.hpp"
#include "lrhi/vulkan.hpp"
#include "lencode/native_recorder.hpp"
#include "ltest.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTemporaryDir>
#include <future>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
#include <cmath>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <tlhelp32.h>
using Microsoft::WRL::ComPtr;

namespace {
std::filesystem::path renderer;
unsigned capture_seconds = 3;
bool combined_capture = false;

struct PacketTimeline {
    std::uint64_t packets = 0;
    std::int64_t first = AV_NOPTS_VALUE, end = AV_NOPTS_VALUE, last = AV_NOPTS_VALUE;
    std::int64_t largest_step = 0;
    bool monotonic = true;

    void add(const AVPacket& packet, AVRational time_base) {
        if (packet.pts == AV_NOPTS_VALUE) {
            monotonic = false;
            return;
        }
        const auto time = av_rescale_q(packet.pts, time_base, {1, 1000000000});
        const auto duration = av_rescale_q(packet.duration, time_base, {1, 1000000000});
        if (!packets)
            first = time;
        else {
            monotonic = monotonic && time > last;
            largest_step = std::max(largest_step, time - last);
        }
        last = time;
        end = time + duration;
        ++packets;
    }
};

struct StreamTimeline {
    PacketTimeline video, audio;
};

StreamTimeline packet_timeline(const std::string& path) {
    AVFormatContext* file = nullptr;
    REQUIRE(avformat_open_input(&file, path.c_str(), nullptr, nullptr) >= 0);
    REQUIRE(avformat_find_stream_info(file, nullptr) >= 0);
    auto* packet = av_packet_alloc();
    REQUIRE(packet);
    StreamTimeline result;
    while (av_read_frame(file, packet) >= 0) {
        const auto* stream = file->streams[packet->stream_index];
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
            result.video.add(*packet, stream->time_base);
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
            result.audio.add(*packet, stream->time_base);
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&file);
    return result;
}

void restart_capture_worker(DWORD renderer_pid) {
    lipc::Resource snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
    REQUIRE(snapshot.valid());
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    for (BOOL found = Process32FirstW(snapshot.get(), &entry); found;
         found = Process32NextW(snapshot.get(), &entry)) {
        if (entry.th32ParentProcessID != renderer_pid ||
            _wcsicmp(entry.szExeFile, L"munkicast-source.exe"))
            continue;
        lipc::Resource child{
            OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
                        entry.th32ProcessID)};
        std::array<wchar_t, 32768> path{};
        DWORD size = static_cast<DWORD>(path.size());
        if (!child.valid() || !QueryFullProcessImageNameW(child.get(), 0, path.data(), &size) ||
            !std::filesystem::equivalent(std::filesystem::path(std::wstring(path.data(), size)),
                                         renderer.parent_path() / L"munkicast-source.exe"))
            continue;
        REQUIRE(TerminateProcess(child.get(), 77));
        REQUIRE(WaitForSingleObject(child.get(), 5000) == WAIT_OBJECT_0);
        return;
    }
    REQUIRE_MSG(false, "Capture child not found for renderer {}", renderer_pid);
}

munkicast::rhi::VkCtxPtr native_device;

lcomp::PreviewEvent until(lcomp::PreviewLink& link, lcomp::PreviewEvent::Kind kind) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline) {
        auto next = link.receive(100);
        REQUIRE_MSG(next.has_value(), "{}", next ? "" : next.error());
        if (!*next)
            continue;
        REQUIRE((**next).kind != lcomp::PreviewEvent::Kind::PeerGone);
        REQUIRE_MSG((**next).kind != lcomp::PreviewEvent::Kind::Fault, "{}", (**next).fault);
        if ((**next).kind == kind)
            return std::move(**next);
    }
    REQUIRE_MSG(false, "Timed out waiting for renderer message {}", static_cast<int>(kind));
    return {};
}
} // namespace

LTEST_CASE(shared_transitions_keep_cut_timing_and_fade_opacity) {
    auto project = ldoc::make_default_project("Transitions");
    auto next = project.scenes.front();
    next.id = ldoc::Id::generate();
    next.name = "Next";
    project.scenes.push_back(next);
    auto& deck = project.decks.front();
    deck.program_scene = project.scenes.front().id;
    deck.transition = "transition.fade";
    deck.transition_ms = 1000;
    SceneTransitions transitions;
    const auto now = std::chrono::steady_clock::now();
    int restarts = 0;
    const auto ready = [&](const auto&) {
        ++restarts;
        return true;
    };
    const auto warm = [](const auto&, const auto&) {};
    transitions.prepare(project, ready, warm, now);
    deck.program_scene = next.id;
    transitions.prepare(project, ready, warm, now);
    const auto& halfway =
        transitions.prepare(project, ready, warm, now + std::chrono::milliseconds(500));
    const auto* scene = halfway.scene(*halfway.decks.front().program_scene);
    REQUIRE(scene);
    REQUIRE(scene->roots.size() == 2);
    CHECK(scene->roots.front().blend.opacity == 0.5);
    CHECK(std::get<ldoc::PrecompData>(scene->roots.front().data).scene == next.id);
    CHECK(transitions.prepare(project, ready, warm, now + std::chrono::seconds(1)) == project);
    ldoc::Source stinger;
    stinger.id = ldoc::Id::generate();
    stinger.type = "source.media";
    stinger.settings["transitionStinger"] = true;
    stinger.settings["stingerCutMs"] = std::int64_t{500};
    stinger.settings["stingerDurationMs"] = std::int64_t{1000};
    project.sources.push_back(stinger);
    deck.transition = "transition.stinger:" + stinger.id.to_string();
    deck.program_scene = project.scenes.front().id;
    const auto& before = transitions.prepare(project, ready, warm, now + std::chrono::seconds(2));
    scene = before.scene(*before.decks.front().program_scene);
    REQUIRE(scene && scene->roots.size() == 2);
    CHECK(std::get<ldoc::PrecompData>(scene->roots.back().data).scene == next.id);
    const auto& after =
        transitions.prepare(project, ready, warm, now + std::chrono::milliseconds(2500));
    scene = after.scene(*after.decks.front().program_scene);
    REQUIRE(scene && scene->roots.size() == 2);
    CHECK(std::get<ldoc::PrecompData>(scene->roots.back().data).scene == project.scenes.front().id);
    CHECK(restarts == 1);
}

LTEST_CASE(windows_hardware_encoder_is_negotiated_or_reports_software_fallback) {
    using namespace munkicast::encode;
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    RuntimeConfig config;
    if (native_device)
        config.d3d11_device = munkicast::rhi::vk_d3d11_device(*native_device, true);
    config.path = (directory.path() + "/Hardware.mp4").toUtf8().toStdString();
    config.width = 1920;
    config.height = 1080;
    config.audio_channels = 0;
    config.force_tier = "h264_mf";
    std::string error;
    auto encoder = encoder_open(config, error);
    REQUIRE_MSG(encoder, "{}", error);
    if (native_device)
        REQUIRE(encoder_takes_device_frames(*encoder));
    std::fprintf(stderr, "Media Foundation 1080p: %s\n",
                 encoder_stats(*encoder).hardware ? "hardware" : "software fallback");
    std::vector<std::uint8_t> pixels(1920 * 1080 * 4, 255);
    for (int i = 0; i < 15; ++i)
        REQUIRE_MSG(encoder_video(*encoder, pixels.data(), 1920 * 4, 1000000000ll * i / 60, error),
                    "{}", error);
    REQUIRE(encoder_is_nv12(*encoder));
    // Padded host planes exercise the same API used by Vulkan's NV12 readback.
    constexpr int pitch = 1928;
    std::vector<std::uint8_t> nv12(pitch * 1080 * 3 / 2, 128);
    std::fill_n(nv12.begin(), pitch * 1080, std::uint8_t{235});
    const auto* uv = nv12.data() + pitch * 1080;
    CHECK(!encoder_video_nv12(*encoder, nullptr, pitch, uv, pitch, 0, error));
    CHECK(!encoder_video_nv12(*encoder, nv12.data(), pitch, nullptr, pitch, 0, error));
    CHECK(!encoder_video_nv12(*encoder, nv12.data(), 1919, uv, pitch, 0, error));
    CHECK(!encoder_video_nv12(*encoder, nv12.data(), pitch, uv, 1919, 0, error));
    error.clear();
    for (int i = 15; i < 30; ++i)
        REQUIRE_MSG(encoder_video_nv12(*encoder, nv12.data(), pitch, uv, pitch,
                                       1000000000ll * i / 60, error),
                    "{}", error);
    REQUIRE_MSG(encoder_finish(*encoder, error), "{}", error);
    CHECK(encoder_stats(*encoder).video_frames == 30);
    CHECK(encoder_stats(*encoder).convert_ms.size() == 15);
    CHECK(encoder_stats(*encoder).copy_ms.size() == (native_device ? 0 : 15));
    encoder.reset();
    // Failed hardware probing must preserve MF for later recordings and decoders.
    ComPtr<IMFByteStream> stream;
    const auto check_path = (directory.path() + "/After-encoder.tmp").toStdWString();
    const auto media = MFCreateFile(MF_ACCESSMODE_WRITE, MF_OPENMODE_FAIL_IF_EXIST,
                                    MF_FILEFLAGS_NONE, check_path.c_str(), &stream);
    REQUIRE_MSG(SUCCEEDED(media), "Media Foundation after encoder cleanup: HRESULT {:08x}",
                static_cast<unsigned long>(media));
}

LTEST_CASE(windows_encoder_publishes_h264_to_local_rtmp_receiver) {
    using namespace munkicast::encode;
    QTcpServer reservation;
    REQUIRE(reservation.listen(QHostAddress::LocalHost, 0));
    const auto url = "rtmp://127.0.0.1:" + std::to_string(reservation.serverPort()) + "/live/test";
    reservation.close();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    auto receiver = std::async(std::launch::async, [&] {
        AVFormatContext* input = avformat_alloc_context();
        if (!input)
            return -1;
        input->interrupt_callback = {
            [](void* opaque) {
                return std::chrono::steady_clock::now() >=
                               *static_cast<const std::chrono::steady_clock::time_point*>(opaque)
                           ? 1
                           : 0;
            },
            const_cast<void*>(static_cast<const void*>(&deadline))};
        AVDictionary* options = nullptr;
        av_dict_set(&options, "listen", "1", 0);
        av_dict_set(&options, "listen_timeout", "5", 0);
        const int opened = avformat_open_input(&input, url.c_str(), nullptr, &options);
        av_dict_free(&options);
        if (opened < 0) {
            avformat_close_input(&input);
            return -2;
        }
        AVPacket* packet = av_packet_alloc();
        int packets = 0;
        bool sequence_header = false;
        if (packet) {
            while (av_read_frame(input, packet) >= 0) {
                const auto* codec = input->streams[packet->stream_index]->codecpar;
                if (codec->codec_id == AV_CODEC_ID_H264) {
                    sequence_header |= codec->extradata_size > 0;
                    ++packets;
                }
                av_packet_unref(packet);
            }
        }
        av_packet_free(&packet);
        avformat_close_input(&input);
        return sequence_header ? packets : -3;
    });
    ::Sleep(250);
    RuntimeConfig config;
    if (native_device)
        config.d3d11_device = munkicast::rhi::vk_d3d11_device(*native_device, true);
    config.path = url;
    config.width = config.height = 64;
    config.fps_num = 30;
    config.audio_channels = 0;
    config.force_tier = "h264_mf";
    std::string error;
    auto encoder = encoder_open(config, error);
    REQUIRE_MSG(encoder, "{}", error);
    if (native_device)
        REQUIRE(encoder_takes_device_frames(*encoder));
    std::vector<std::uint8_t> pixels(64 * 64 * 4, 255);
    for (int i = 0; i < 60; ++i)
        REQUIRE_MSG(encoder_video(*encoder, pixels.data(), 256, 1000000000ll * i / 30, error), "{}",
                    error);
    REQUIRE_MSG(encoder_finish(*encoder, error), "{}", error);
    encoder.reset();
    CHECK_MSG(receiver.get() >= 50, "Local RTMP receiver must receive actual H.264 packets");
}

LTEST_CASE(windows_credentials_roundtrip_and_invalid_input) {
    using namespace munkicast::ui;
    const auto ref = QString::fromStdString(ldoc::Id::generate().to_string());

    struct Cleanup {
        QString target;

        ~Cleanup() { CredDeleteW(target.toStdWString().c_str(), CRED_TYPE_GENERIC, 0); }
    } cleanup{stream_key_target(ref)};

    QString error;
    REQUIRE_MSG(store_stream_key(ref, QByteArray("test-secret"), error), "{}", error.toStdString());
    CHECK(read_stream_key(ref, error) == QByteArray("test-secret"));
    CHECK(!store_stream_key(ref, QByteArray("bad\0key", 7), error));
    CHECK(read_stream_key(ref, error) == QByteArray("test-secret"));
    CHECK(!store_stream_key({}, QByteArray("secret"), error));
    CHECK(read_stream_key(ref + "-missing", error).isEmpty());
    CHECK(!error.isEmpty());
}

LTEST_CASE(saved_project_renders_and_records_decodable_video_in_native_process) {
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    const auto directory = std::filesystem::path(temporary.path().toStdWString());
    auto project = ldoc::make_default_project("Windows roundtrip");
    auto& canvas = project.canvases.front();
    canvas.width = canvas.height = 64;
    canvas.fps = {30, 1};
    ldoc::Source colour;
    colour.id = ldoc::Id::generate();
    colour.type = "source.color";
    colour.name = "Red";
    colour.settings["color"] = ldoc::Rgba::from_srgb8(255, 0, 0);
    colour.settings["width"] = std::int64_t{64};
    colour.settings["height"] = std::int64_t{64};
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Red");
    std::get<ldoc::SourceData>(node.data).source = colour.id;
    project.sources.push_back(colour);
    project.scenes.front().roots.push_back(node);
    ldoc::Encode encode;
    encode.id = ldoc::Id::generate();
    encode.canvas = canvas.id;
    encode.name = "Native H264";
    encode.encoder.implementation = "mediafoundation";
    project.encodes.push_back(encode);
    ldoc::Output file;
    file.id = ldoc::Id::generate();
    file.encode = encode.id;
    file.destination.kind = ldoc::DestinationKind::File;
    file.enabled = false; // An explicit Record command does not require an armed destination.
    project.outputs.push_back(file);
    REQUIRE(ldoc::create_project(project,
                                 directory / L"show-ユニコード.munkicast"));
    auto reopened =
        ldoc::open_project(directory / L"show-ユニコード.munkicast");
    REQUIRE_MSG(reopened.has_value(), "{}", reopened ? "" : reopened.error());
    CHECK_EQ(reopened->project.sources.front().name, "Red");
    project = reopened->project;
    project.decks.front().program_scene = project.scenes.front().id;
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    auto child = lcomp::spawn_renderer(renderer, pair->second.take_socket());
    REQUIRE_MSG(child.has_value(), "{}", child ? "" : child.error());
    pair->first.set_peer_process(child->id);
    lcomp::PreviewLink link{std::move(pair->first)};
    REQUIRE(link.take_hello(5000));
    REQUIRE(link.send_project(project));
    const auto preview = until(link, lcomp::PreviewEvent::Kind::Frame).frame;
    REQUIRE(preview.bytes().size() == 64 * 64 * 4);
    CHECK_EQ(preview.bytes()[0], 255);
    CHECK_EQ(preview.bytes()[1], 0);
    until(link, lcomp::PreviewEvent::Kind::Ack);
    const auto path = directory / L"video-ユニコード.mp4";
    const auto utf8 = path.u8string();
    lcomp::RecordRequest request;
    request.start = true;
    request.encode = encode.id;
    request.output = file.id;
    request.path = std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
    REQUIRE(link.send_record(request));
    const auto started = until(link, lcomp::PreviewEvent::Kind::Record).record;
    REQUIRE_MSG(started.running, "{}", started.error);
    // A rejected request must leave the active recording running.
    REQUIRE(link.send_record(request));
    const auto duplicate = until(link, lcomp::PreviewEvent::Kind::Record).record;
    CHECK(duplicate.running);
    CHECK(!duplicate.error.empty());
    ::Sleep(800);
    request.start = false;
    request.path.clear();
    REQUIRE(link.send_record(request));
    const auto stopped = until(link, lcomp::PreviewEvent::Kind::Record).record;
    REQUIRE_MSG(!stopped.running && stopped.error.empty(), "{} ({} frames)", stopped.error,
                stopped.frames);
    CHECK(stopped.frames >= 10);
    REQUIRE(link.send_record(
        {true, encode.id, std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size())}));
    const auto collision = until(link, lcomp::PreviewEvent::Kind::Record).record;
    CHECK(!collision.running);
    CHECK(!collision.error.empty());
    link.quit();
    CHECK(child->wait(5000));
    link.close();
    REQUIRE(std::filesystem::file_size(path) > 1000);
    ComPtr<IMFSourceReader> reader;
    REQUIRE(SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader)));
    ComPtr<IMFMediaType> type;
    REQUIRE(SUCCEEDED(MFCreateMediaType(&type)));
    REQUIRE(SUCCEEDED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)));
    REQUIRE(SUCCEEDED(type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12)));
    REQUIRE(SUCCEEDED(reader->SetCurrentMediaType(
        static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, type.Get())));
    unsigned frames = 0;
    LONGLONG previous = -1;
    for (unsigned attempts = 0; attempts < 200; ++attempts) {
        DWORD flags = 0;
        LONGLONG timestamp = 0;
        ComPtr<IMFSample> sample;
        REQUIRE(
            SUCCEEDED(reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
                                         nullptr, &flags, &timestamp, &sample)));
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
            break;
        if (!sample)
            continue;
        CHECK(timestamp >= previous);
        previous = timestamp;
        ComPtr<IMFMediaBuffer> buffer;
        REQUIRE(SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)));
        BYTE* data = nullptr;
        DWORD size = 0;
        REQUIRE(SUCCEEDED(buffer->Lock(&data, nullptr, &size)));
        const bool red = size >= 64 * 64 * 3 / 2 && data[0] > 50 && data[0] < 80 &&
                         data[64 * 64] > 85 && data[64 * 64] < 115 && data[64 * 64 + 1] > 220;
        REQUIRE(SUCCEEDED(buffer->Unlock()));
        CHECK(red);
        ++frames;
    }
    CHECK(frames >= 10);
    CHECK(previous > 2000000);
}

LTEST_CASE(native_recording_encodes_and_decodes_aac_bus_audio) {
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    const auto path = std::filesystem::path(temporary.path().toStdWString()) / L"audio.mp4";
    auto project = ldoc::make_default_project("AAC check");
    auto& canvas = project.canvases.front();
    canvas.width = canvas.height = 64;
    canvas.fps = {30, 1};
    ldoc::Encode video;
    video.id = ldoc::Id::generate();
    video.canvas = canvas.id;
    video.encoder.implementation = "mediafoundation";
    project.encodes.push_back(video);
    ldoc::AudioEncode audio;
    audio.id = ldoc::Id::generate();
    audio.bus = project.buses.front().id;
    project.audio_encodes.push_back(audio);
    ldoc::Output output;
    output.id = ldoc::Id::generate();
    output.encode = video.id;
    output.audio_encode = audio.id;
    output.destination.kind = ldoc::DestinationKind::File;
    project.outputs.push_back(output);
    ldoc::Id tapped;
    std::uint64_t phase = 0;
    lencode::NativeRecorder recorder(
        [&](const auto& bus) { tapped = bus; },
        [&] {
            std::vector<float> pcm(3200);
            for (std::size_t i = 0; i < pcm.size(); i += 2) {
                const auto value = static_cast<float>(
                    0.1 * std::sin(static_cast<double>(phase++) * 6.283185307179586 * 440 / 48000));
                pcm[i] = pcm[i + 1] = value;
            }
            return pcm;
        });
    const auto utf8 = path.u8string();
    lcomp::RecordRequest request;
    request.start = true;
    request.encode = video.id;
    request.output = output.id;
    request.path.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
    const auto started = recorder.control(request, project);
    REQUIRE_MSG(started.running, "{}", started.error);
    CHECK(tapped == audio.bus);
    lcomp::Picture picture;
    picture.width = picture.height = 64;
    picture.stride = 256;
    picture.pixels.resize(64 * 64 * 4, 255);
    const auto epoch = std::chrono::steady_clock::now();
    for (int i = 0; i < 30; ++i) {
        const auto state = recorder.frame(canvas.id, picture,
                                          epoch + std::chrono::nanoseconds(1000000000ll * i / 30));
        REQUIRE_MSG(state && state->running, "{}", state ? state->error : "missing state");
    }
    request.start = false;
    const auto stopped = recorder.control(request, project);
    REQUIRE_MSG(!stopped.running && stopped.error.empty(), "{}", stopped.error);
    CHECK(tapped.is_nil());
    ComPtr<IMFSourceReader> reader;
    REQUIRE(SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader)));
    ComPtr<IMFMediaType> type;
    REQUIRE(SUCCEEDED(MFCreateMediaType(&type)));
    REQUIRE(SUCCEEDED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio)));
    REQUIRE(SUCCEEDED(type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float)));
    REQUIRE(SUCCEEDED(reader->SetCurrentMediaType(
        static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, type.Get())));
    std::size_t samples = 0;
    float peak = 0;
    LONGLONG previous = -1;
    for (int i = 0; i < 100; ++i) {
        DWORD flags = 0;
        LONGLONG timestamp = 0;
        ComPtr<IMFSample> sample;
        REQUIRE(
            SUCCEEDED(reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0,
                                         nullptr, &flags, &timestamp, &sample)));
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
            break;
        if (!sample)
            continue;
        CHECK(timestamp >= previous);
        previous = timestamp;
        ComPtr<IMFMediaBuffer> buffer;
        REQUIRE(SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)));
        BYTE* bytes = nullptr;
        DWORD length = 0;
        REQUIRE(SUCCEEDED(buffer->Lock(&bytes, nullptr, &length)));
        for (std::size_t j = 0; j < length / sizeof(float); ++j)
            peak = std::max(peak, std::abs(reinterpret_cast<float*>(bytes)[j]));
        samples += length / sizeof(float);
        REQUIRE(SUCCEEDED(buffer->Unlock()));
    }
    CHECK(samples >= 90000);
    CHECK(peak > 0.05f && peak < 0.2f);
}

LTEST_CASE(browser_worker_pixels_reach_the_product_renderer) {
    auto project = ldoc::make_default_project("Worker composition check");
    project.canvases.front().width = 64;
    project.canvases.front().height = 32;
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.type = "source.browser";
    source.settings["url"] = std::string("file:///") + MUNKICAST_IMAGE_FIXTURES + "/browser.html";
    source.settings["ignoreAudio"] = true;
    source.settings["width"] = std::int64_t{64};
    source.settings["height"] = std::int64_t{32};
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Browser");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    project.scenes.front().roots.push_back(node);
    project.decks.front().program_scene = project.scenes.front().id;
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    auto child = lcomp::spawn_renderer(renderer, pair->second.take_socket());
    REQUIRE_MSG(child.has_value(), "{}", child ? "" : child.error());
    pair->first.set_peer_process(child->id);
    lcomp::PreviewLink link{std::move(pair->first)};
    REQUIRE(link.take_hello(5000));
    REQUIRE(link.send_project(project));
    lcomp::PreviewFrame frame;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    do {
        frame = until(link, lcomp::PreviewEvent::Kind::Frame).frame;
        until(link, lcomp::PreviewEvent::Kind::Ack);
        if (frame.status == lcomp::PictureStatus::Complete)
            break;
        ::Sleep(40);
        REQUIRE(link.refresh());
    } while (std::chrono::steady_clock::now() < deadline);
    REQUIRE(frame.status == lcomp::PictureStatus::Complete);
    REQUIRE(frame.bytes().size() == 64 * 32 * 4);
    CHECK(frame.bytes()[0] > 200);
    CHECK(frame.bytes()[1] < 50);
    CHECK(frame.bytes()[2] < 50);
    link.quit();
    CHECK(child->wait(5000));
}

LTEST_CASE(native_renderer_fades_and_plays_preloaded_alpha_stingers) {
    auto project = ldoc::make_default_project("Native transitions");
    project.canvases.front().width = 64;
    project.canvases.front().height = 32;
    for (const auto color :
         {ldoc::Rgba::from_srgb8(255, 0, 0), ldoc::Rgba::from_srgb8(0, 0, 255)}) {
        ldoc::Source source;
        source.id = ldoc::Id::generate();
        source.type = "source.color";
        source.settings["color"] = color;
        source.settings["width"] = std::int64_t{64};
        source.settings["height"] = std::int64_t{32};
        project.sources.push_back(source);
        auto scene = project.scenes.front();
        scene.id = ldoc::Id::generate();
        scene.roots.clear();
        auto node = ldoc::make_node(ldoc::NodeKind::Source, "Color");
        std::get<ldoc::SourceData>(node.data).source = source.id;
        scene.roots.push_back(node);
        project.scenes.push_back(scene);
    }
    auto& deck = project.decks.front();
    deck.program_scene = project.scenes[1].id;
    deck.transition = "transition.fade";
    deck.transition_ms = 1200;
    ldoc::Source stinger;
    stinger.id = ldoc::Id::generate();
    stinger.type = "source.media";
    stinger.settings["localFile"] = std::string(MUNKICAST_IMAGE_FIXTURES) + "/alpha.webm";
    stinger.settings["transitionStinger"] = true;
    stinger.settings["stingerCutMs"] = std::int64_t{700};
    stinger.settings["stingerDurationMs"] = std::int64_t{1400};
    stinger.settings["width"] = std::int64_t{64};
    stinger.settings["height"] = std::int64_t{32};
    project.sources.push_back(stinger);
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    auto child = lcomp::spawn_renderer(renderer, pair->second.take_socket());
    REQUIRE(child);
    pair->first.set_peer_process(child->id);
    lcomp::PreviewLink link(std::move(pair->first));
    REQUIRE(link.take_hello(5000));
    const auto refresh = [&](bool send) {
        if (send)
            REQUIRE(link.send_project(project));
        else
            REQUIRE(link.refresh());
        auto frame = until(link, lcomp::PreviewEvent::Kind::Frame).frame;
        until(link, lcomp::PreviewEvent::Kind::Ack);
        return frame;
    };
    auto frame = refresh(true);
    REQUIRE(frame.bytes()[0] > 220 && frame.bytes()[2] < 30);
    // Allow the inactive stinger to produce its first decoded frame.
    ::Sleep(1000);
    (void)refresh(false);
    deck.program_scene = project.scenes[2].id;
    (void)refresh(true);
    ::Sleep(400);
    frame = refresh(false);
    CHECK(frame.bytes()[0] > 40 && frame.bytes()[2] > 40);
    ::Sleep(900);
    frame = refresh(false);
    REQUIRE(frame.bytes()[0] < 30 && frame.bytes()[2] > 220);
    deck.transition = "transition.stinger:" + stinger.id.to_string();
    deck.program_scene = project.scenes[1].id;
    frame = refresh(true);
    // A clear pixel still exposes the outgoing blue scene before the cut.
    bool outgoing = false, alpha = false;
    for (std::size_t i = 0; i + 3 < frame.bytes().size(); i += 4) {
        outgoing |= frame.bytes()[i] < 30 && frame.bytes()[i + 2] > 220;
        alpha |= frame.bytes()[i] > 30 && frame.bytes()[i + 2] > 30;
    }
    CHECK(outgoing);
    CHECK(alpha);
    ::Sleep(1500);
    frame = refresh(false);
    CHECK(frame.bytes()[0] > 220 && frame.bytes()[2] < 30);
    link.quit();
    CHECK(child->wait(5000));
}

static void elgato_product_capture() {
    auto project = ldoc::make_default_project("Elgato acceptance");
    auto& canvas = project.canvases.front();
    canvas.width = 1920;
    canvas.height = 1080;
    canvas.fps = {60, 1};
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.name = "Elgato HDMI";
    source.type = "source.v4l2";
    for (const auto& device : munkicast::capture::list_video_devices())
        if (device.name.find("4K60") != std::string::npos)
            source.settings["device"] = device.path;
    REQUIRE(source.settings.contains("device"));
    source.settings["resolution"] = std::string("1920x1080");
    source.settings["frameRate"] = std::string("Auto");
    source.settings["audioDevice"] = std::string("default");
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Elgato HDMI");
    auto& placed = std::get<ldoc::SourceData>(node.data);
    placed.source = source.id;
    placed.audio.bus = project.buses.front().id;
    node.transform.scale = {1, 1};
    project.scenes.front().roots.push_back(node);
    project.decks.front().program_scene = project.scenes.front().id;
    ldoc::Encode video;
    video.id = ldoc::Id::generate();
    video.canvas = canvas.id;
    video.encoder.implementation = "mediafoundation";
    project.encodes.push_back(video);
    ldoc::AudioEncode audio;
    audio.id = ldoc::Id::generate();
    audio.bus = project.buses.front().id;
    project.audio_encodes.push_back(audio);
    ldoc::Output output;
    output.id = ldoc::Id::generate();
    output.encode = video.id;
    output.audio_encode = audio.id;
    output.destination.kind = ldoc::DestinationKind::File;
    project.outputs.push_back(output);
    std::future<StreamTimeline> receiver;
    std::string stream_url;
    auto stream_output = output;
    stream_output.id = ldoc::Id::generate();
    if (combined_capture) {
        stream_output.enabled = true;
        stream_output.destination.kind = ldoc::DestinationKind::Rtmp;
        project.outputs.push_back(stream_output);
        auto alternate = project.scenes.front();
        alternate.id = ldoc::Id::generate();
        alternate.name = "Second live scene";
        alternate.roots.front().id = ldoc::Id::generate();
        alternate.roots.front().transform.scale = {.9, .9};
        project.scenes.push_back(alternate);
        project.decks.front().transition = "transition.fade";
        project.decks.front().transition_ms = 250;
        QTcpServer reservation;
        REQUIRE(reservation.listen(QHostAddress::LocalHost, 0));
        stream_url =
            "rtmp://127.0.0.1:" + std::to_string(reservation.serverPort()) + "/live/combined";
        reservation.close();
        const auto receive_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(capture_seconds + 90);
        receiver = std::async(std::launch::async, [stream_url, receive_deadline] {
            auto* input = avformat_alloc_context();
            if (!input)
                throw std::runtime_error("Cannot allocate RTMP receiver");
            input->interrupt_callback = {
                [](void* value) {
                    return std::chrono::steady_clock::now() >=
                                   *static_cast<const std::chrono::steady_clock::time_point*>(value)
                               ? 1
                               : 0;
                },
                const_cast<void*>(static_cast<const void*>(&receive_deadline))};
            AVDictionary* options = nullptr;
            av_dict_set(&options, "listen", "1", 0);
            av_dict_set(&options, "listen_timeout", "30", 0);
            const auto opened = avformat_open_input(&input, stream_url.c_str(), nullptr, &options);
            av_dict_free(&options);
            if (opened < 0) {
                avformat_close_input(&input);
                throw std::runtime_error("RTMP receiver failed to open");
            }
            auto* packet = av_packet_alloc();
            StreamTimeline result;
            if (packet)
                while (av_read_frame(input, packet) >= 0) {
                    const auto* stream = input->streams[packet->stream_index];
                    if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
                        result.video.add(*packet, stream->time_base);
                    if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
                        result.audio.add(*packet, stream->time_base);
                    av_packet_unref(packet);
                }
            av_packet_free(&packet);
            avformat_close_input(&input);
            return result;
        });
    }
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    auto child = lcomp::spawn_renderer(renderer, pair->second.take_socket());
    REQUIRE_MSG(child.has_value(), "{}", child ? "" : child.error());
    pair->first.set_peer_process(child->id);
    lcomp::PreviewLink link{std::move(pair->first)};
    REQUIRE(link.take_hello(5000));
    REQUIRE(link.send_project(project, 960));
    bool frame = false, signal = false, audio_available = false;
    float input_peak = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline && (!frame || !signal)) {
        const auto event = link.receive(100);
        REQUIRE(event);
        if (!*event)
            continue;
        REQUIRE((**event).kind != lcomp::PreviewEvent::Kind::Fault);
        REQUIRE((**event).kind != lcomp::PreviewEvent::Kind::PeerGone);
        if ((**event).kind == lcomp::PreviewEvent::Kind::Frame)
            frame |= (**event).frame.status == lcomp::PictureStatus::Complete;
        if ((**event).kind == lcomp::PreviewEvent::Kind::Audio)
            for (const auto& level : (**event).audio) {
                if (level.node != node.id)
                    continue;
                audio_available |= level.available;
                input_peak = std::max({input_peak, level.left, level.right});
                signal |= level.available && (level.left > 0.00001f || level.right > 0.00001f);
            }
        if ((**event).kind == lcomp::PreviewEvent::Kind::Ack) {
            ::Sleep(20);
            REQUIRE(link.refresh(960));
        }
    }
    std::printf("Elgato input: video=%d audio_buffers=%d audio_peak=%.8f\n", frame, audio_available,
                double(input_peak));
    REQUIRE_MSG(frame && signal, "Elgato renderer video={} audio_buffers={} audio_peak={}", frame,
                audio_available, input_peak);
    until(link, lcomp::PreviewEvent::Kind::Ack);
    auto path = std::filesystem::absolute("build/windows-x64") /
                ("elgato-" + ldoc::Id::generate().to_string() + ".mp4");
    const auto utf8 = path.u8string();
    lcomp::RecordRequest request;
    request.start = true;
    request.encode = video.id;
    request.output = output.id;
    request.path.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
    std::printf("Elgato 1920x1080@60: starting recording\n");
    std::fflush(stdout);
    if (combined_capture) {
        lcomp::RecordRequest stream{true, video.id, stream_url, stream_output.id};
        REQUIRE(link.send_record(stream));
        const auto streaming = until(link, lcomp::PreviewEvent::Kind::Record).record;
        REQUIRE_MSG(streaming.running && streaming.streaming, "{}", streaming.error);
    }
    REQUIRE(link.send_record(request));
    const auto started = until(link, lcomp::PreviewEvent::Kind::Record).record;
    REQUIRE_MSG(started.running, "{}", started.error);
    std::printf("Elgato 1920x1080@60: recording for %u seconds\n", capture_seconds);
    std::fflush(stdout);
    const auto renderer_cpu = [&] {
        FILETIME created{}, exited{}, kernel{}, user{};
        REQUIRE(GetProcessTimes(child->process.get(), &created, &exited, &kernel, &user));
        const auto ticks = [](FILETIME value) {
            return (std::uint64_t(value.dwHighDateTime) << 32) | value.dwLowDateTime;
        };
        return std::pair{ticks(kernel), ticks(user)};
    };
    const auto cpu_started = renderer_cpu();
    if (combined_capture) {
        REQUIRE(link.send_projector(
            QJsonDocument(QJsonObject{{"id", 1},
                                      {"canvas", QString::fromStdString(canvas.id.to_string())},
                                      {"fullscreen", false},
                                      {"screen", ""}})
                .toJson(QJsonDocument::Compact)
                .toStdString()));
        const auto state = until(link, lcomp::PreviewEvent::Kind::Projector).projector;
        REQUIRE_MSG(QJsonDocument::fromJson(QByteArray::fromStdString(state))
                        .object()["error"]
                        .toString()
                        .isEmpty(),
                    "{}", state);
    }
    unsigned changes = 0, restarts = 0, recoveries = 0, resizes = 0;
    bool recovering = false, recovery_saw_gap = false;
    const auto interval = std::chrono::seconds(capture_seconds > 120 ? 30 : 5);
    auto next_scene = std::chrono::steady_clock::now() + interval;
    auto next_restart =
        std::chrono::steady_clock::now() + interval * (capture_seconds > 120 ? 10 : 3);
    auto recovery_deadline = std::chrono::steady_clock::time_point::max();
    auto next_progress = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    // Keep preview/status traffic active as in the real workspace, alongside full-rate output.
    REQUIRE(link.refresh(960));
    std::size_t previews = 0;
    std::optional<std::pair<std::uint64_t, std::uint64_t>> first_render;
    std::pair<std::uint64_t, std::uint64_t> last_render{};
    const auto record_until =
        std::chrono::steady_clock::now() + std::chrono::seconds(capture_seconds);
    auto preview_after = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < record_until) {
        const auto event = link.receive(100);
        REQUIRE(event);
        if (recovering)
            REQUIRE_MSG(std::chrono::steady_clock::now() < recovery_deadline,
                        "Live capture did not recover within 15 seconds");
        if (!*event)
            continue;
        const auto& value = **event;
        REQUIRE(value.kind != lcomp::PreviewEvent::Kind::Fault);
        REQUIRE(value.kind != lcomp::PreviewEvent::Kind::PeerGone);
        if (value.kind == lcomp::PreviewEvent::Kind::Frame) {
            if (recovering && value.frame.status != lcomp::PictureStatus::Complete)
                recovery_saw_gap = true;
            if (value.frame.status == lcomp::PictureStatus::Complete && recovering &&
                recovery_saw_gap) {
                recovering = false;
                ++recoveries;
                std::printf("Combined capture recovered %u/%u\n", recoveries, restarts);
                std::fflush(stdout);
            }
            REQUIRE(recovering || value.frame.status == lcomp::PictureStatus::Complete);
            ++previews;
            last_render = {value.frame.render_ns, value.frame.rendered_frames};
            if (!first_render)
                first_render = last_render;
        }
        if (value.kind == lcomp::PreviewEvent::Kind::Record)
            REQUIRE_MSG(value.record.error.empty(), "{}", value.record.error);
        if (value.kind == lcomp::PreviewEvent::Kind::Ack) {
            preview_after = std::max(preview_after + std::chrono::milliseconds(33),
                                     std::chrono::steady_clock::now());
            std::this_thread::sleep_until(preview_after);
            const auto now = std::chrono::steady_clock::now();
            bool changed = false;
            if (combined_capture && now >= next_scene &&
                now + std::chrono::seconds(2) < record_until) {
                ++changes;
                project.decks.front().program_scene = project.scenes[changes % 2].id;
                next_scene += interval;
                REQUIRE(link.send_project(project, 960));
                changed = true;

                struct Search {
                    DWORD pid;
                    HWND window = nullptr;
                } search{child->id};

                EnumWindows(
                    [](HWND window, LPARAM opaque) -> BOOL {
                        auto& found = *reinterpret_cast<Search*>(opaque);
                        DWORD pid = 0;
                        GetWindowThreadProcessId(window, &pid);
                        wchar_t title[64]{};
                        GetWindowTextW(window, title, 64);
                        if (pid == found.pid && std::wstring_view(title) == L"MunkiCast Projector")
                            found.window = window;
                        return TRUE;
                    },
                    reinterpret_cast<LPARAM>(&search));
                if (search.window) {
                    REQUIRE(SetWindowPos(search.window, nullptr, 100, 100, changes % 2 ? 800 : 960,
                                         changes % 2 ? 450 : 540, SWP_NOZORDER | SWP_NOACTIVATE));
                    ++resizes;
                }
            }
            if (combined_capture && now >= next_restart &&
                now + std::chrono::seconds(20) < record_until) {
                restart_capture_worker(child->id);
                ++restarts;
                recovering = true;
                recovery_saw_gap = false;
                recovery_deadline = now + std::chrono::seconds(15);
                next_restart += interval * (capture_seconds > 120 ? 10 : 3);
                std::printf("Combined capture restart %u\n", restarts);
                std::fflush(stdout);
            }
            if (combined_capture && now >= next_progress) {
                std::printf("Combined progress: elapsed=%.1f previews=%zu scenes=%u restarts=%u "
                            "recovered=%u resizes=%u\n",
                            double(capture_seconds) -
                                std::chrono::duration<double>(record_until - now).count(),
                            previews, changes, restarts, recoveries, resizes);
                std::fflush(stdout);
                next_progress += std::chrono::seconds(30);
            }
            if (now < record_until && !changed)
                REQUIRE(link.refresh(960));
        }
    }
    REQUIRE(previews >= capture_seconds * 20);
    std::printf("Elgato live previews=%zu\n", previews);
    if (first_render && last_render.second > first_render->second)
        std::printf("Elgato render main-thread wall average_ms=%.3f\n",
                    double(last_render.first - first_render->first) /
                        double(last_render.second - first_render->second) / 1e6);
    request.start = false;
    if (combined_capture) {
        request.encode = ldoc::Id::nil();
        request.output = ldoc::Id::nil();
    }
    REQUIRE(link.send_record(request));
    auto stopped = until(link, lcomp::PreviewEvent::Kind::Record).record;
    while (!stopped.control_reply)
        stopped = until(link, lcomp::PreviewEvent::Kind::Record).record;
    REQUIRE_MSG(!stopped.running && stopped.error.empty(), "{}", stopped.error);
    std::printf("Elgato output frames=%llu missed=%llu encode_lag=%llu\n",
                static_cast<unsigned long long>(stopped.frames),
                static_cast<unsigned long long>(stopped.missed),
                static_cast<unsigned long long>(stopped.encode_lag));
    const auto cpu_finished = renderer_cpu();
    std::printf("Elgato renderer CPU kernel_ms_per_frame=%.3f user_ms_per_frame=%.3f\n",
                double(cpu_finished.first - cpu_started.first) / 10000 /
                    std::max<std::uint64_t>(1, stopped.frames),
                double(cpu_finished.second - cpu_started.second) / 10000 /
                    std::max<std::uint64_t>(1, stopped.frames));
    std::fflush(stdout);
    REQUIRE_MSG(stopped.frames >= capture_seconds * 59,
                "Expected at least 59 fps: frames={} seconds={}", stopped.frames, capture_seconds);
    if (combined_capture) {
        const auto streamed = receiver.get();
        const auto recorded = packet_timeline(request.path);
        std::printf("Combined result: encoded=%llu streamed=%llu recorded=%llu changes=%u "
                    "restarts=%u recoveries=%u resizes=%u\n",
                    static_cast<unsigned long long>(stopped.frames),
                    static_cast<unsigned long long>(streamed.video.packets),
                    static_cast<unsigned long long>(recorded.video.packets), changes, restarts,
                    recoveries, resizes);
        REQUIRE(stopped.missed == 0 && stopped.encode_lag == 0);
        REQUIRE(streamed.video.packets == stopped.frames);
        REQUIRE(recorded.video.packets + 2 >= stopped.frames);
        REQUIRE(restarts > 0 && recoveries == restarts && changes > 0 && resizes > 0);
        for (const auto& [label, timeline] : {std::pair{"RTMP", streamed}, {"MP4", recorded}}) {
            REQUIRE(timeline.video.monotonic && timeline.audio.monotonic &&
                    timeline.audio.packets > 0);
            CHECK(timeline.video.largest_step <= 34000000);
            CHECK(timeline.audio.largest_step <= 50000000);
            const double drift_ms = double((timeline.audio.end - timeline.audio.first) -
                                           (timeline.video.end - timeline.video.first)) /
                                    1e6;
            std::printf("Combined %s timestamp-span drift_ms=%.3f audio_packets=%llu\n", label,
                        drift_ms, static_cast<unsigned long long>(timeline.audio.packets));
            CHECK(std::abs(drift_ms) < 100);
        }
        std::fflush(stdout);
    }
    link.quit();
    REQUIRE(child->wait(5000));
    ComPtr<IMFSourceReader> reader;
    REQUIRE(SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader)));
    for (const auto stream :
         {MF_SOURCE_READER_FIRST_VIDEO_STREAM, MF_SOURCE_READER_FIRST_AUDIO_STREAM}) {
        ComPtr<IMFMediaType> type;
        REQUIRE(SUCCEEDED(MFCreateMediaType(&type)));
        const bool video_stream = stream == MF_SOURCE_READER_FIRST_VIDEO_STREAM;
        REQUIRE(SUCCEEDED(
            type->SetGUID(MF_MT_MAJOR_TYPE, video_stream ? MFMediaType_Video : MFMediaType_Audio)));
        REQUIRE(SUCCEEDED(
            type->SetGUID(MF_MT_SUBTYPE, video_stream ? MFVideoFormat_NV12 : MFAudioFormat_Float)));
        REQUIRE(SUCCEEDED(
            reader->SetCurrentMediaType(static_cast<DWORD>(stream), nullptr, type.Get())));
        if (video_stream) {
            ComPtr<IMFMediaType> negotiated;
            REQUIRE(
                SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(stream), &negotiated)));
            UINT32 width = 0, height = 0;
            REQUIRE(
                SUCCEEDED(MFGetAttributeSize(negotiated.Get(), MF_MT_FRAME_SIZE, &width, &height)));
            CHECK(width == 1920 && height == 1080);
        }
        std::size_t bytes_decoded = 0, samples_decoded = 0;
        bool end_of_stream = false;
        float peak = 0;
        for (unsigned i = 0; i < capture_seconds * 100 + 200; ++i) {
            ComPtr<IMFSample> sample;
            DWORD flags = 0;
            LONGLONG timestamp = 0;
            REQUIRE(SUCCEEDED(reader->ReadSample(static_cast<DWORD>(stream), 0, nullptr, &flags,
                                                 &timestamp, &sample)));
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                end_of_stream = true;
                break;
            }
            if (!sample)
                continue;
            ComPtr<IMFMediaBuffer> buffer;
            REQUIRE(SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)));
            BYTE* bytes = nullptr;
            DWORD length = 0;
            REQUIRE(SUCCEEDED(buffer->Lock(&bytes, nullptr, &length)));
            bytes_decoded += length;
            ++samples_decoded;
            if (!video_stream)
                for (std::size_t j = 0; j < length / sizeof(float); ++j)
                    peak = std::max(peak, std::abs(reinterpret_cast<float*>(bytes)[j]));
            REQUIRE(SUCCEEDED(buffer->Unlock()));
        }
        REQUIRE(end_of_stream);
        REQUIRE(!video_stream || samples_decoded == stopped.frames);
        REQUIRE(bytes_decoded > 48000);
        REQUIRE(video_stream || peak > 0.00001f);
        std::printf("Elgato recorded %s: decoded=%zu bytes peak=%f\n",
                    video_stream ? "video" : "audio", bytes_decoded, static_cast<double>(peak));
    }
    std::printf("Elgato product capture: PASS frames=%llu file=%s\n",
                static_cast<unsigned long long>(stopped.frames), path.string().c_str());
}

LTEST_CASE(shared_windows_encoder_writes_recoverable_mp4_and_replay) {
    using namespace munkicast::encode;
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    const auto path =
        temporary.path() + QStringLiteral("/Shared-ユニコード.mp4");
    RuntimeConfig config;
    if (native_device)
        config.d3d11_device = munkicast::rhi::vk_d3d11_device(*native_device, true);
    config.path = path.toUtf8().toStdString();
    config.width = config.height = 64;
    config.source_rgba = true;
    config.fps_num = 30;
    config.audio_channels = 0;
    config.force_tier = "h264_mf";
    config.keyframe_interval_ms = 500;
    if (native_device) config.video_options["rate_control"] = "pc_vbr";
    std::string error;
    auto encoder = encoder_open(config, error);
    REQUIRE_MSG(encoder, "{}", error);
    if (native_device)
        REQUIRE(encoder_takes_device_frames(*encoder));
    REQUIRE_MSG(encoder_set_replay(*encoder, 2, 4 * 1024 * 1024, error), "{}", error);
    std::vector<std::uint8_t> pixels(64 * 64 * 4, 255);
    for (std::size_t i = 0; i < pixels.size(); i += 4)
        pixels[i + 1] = pixels[i + 2] = 0;
    for (int i = 0; i < 90; ++i)
        REQUIRE_MSG(encoder_video(*encoder, pixels.data(), 256, 1000000000ll * i / 30, error), "{}",
                    error);
    const auto clip = temporary.path() + QStringLiteral("/Replay.mkv");
    REQUIRE_MSG(encoder_save_replay(*encoder, clip.toUtf8().toStdString(), error), "{}", error);
    std::optional<ReplayResult> saved;
    for (int i = 0; i < 250 && !saved; ++i) {
        ::Sleep(20);
        saved = encoder_poll_replay(*encoder);
    }
    REQUIRE(saved);
    REQUIRE_MSG(saved->error.empty(), "{}", saved->error);
    REQUIRE_MSG(encoder_finish(*encoder, error), "{}", error);
    CHECK(encoder_stats(*encoder).video_frames == 90);
    encoder.reset();
    for (const auto& file : {path, clip}) {
        ComPtr<IMFSourceReader> reader;
        REQUIRE(SUCCEEDED(MFCreateSourceReaderFromURL(
            reinterpret_cast<const wchar_t*>(file.utf16()), nullptr, &reader)));
        unsigned frames = 0;
        for (int i = 0; i < 150; ++i) {
            DWORD flags = 0;
            ComPtr<IMFSample> sample;
            REQUIRE(SUCCEEDED(
                reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
                                   nullptr, &flags, nullptr, &sample)));
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
                break;
            frames += sample ? 1 : 0;
        }
        if (frames < 15) temporary.setAutoRemove(false);
        CHECK_MSG(frames >= 15, "Recovered {} frames from {}", frames, file.toStdString());
    }
    if (native_device) {
        for (const auto& file : {path, clip}) {
            AVFormatContext* recording = nullptr;
            const auto name = file.toUtf8().toStdString();
            REQUIRE(avformat_open_input(&recording, name.c_str(), nullptr, nullptr) >= 0);
            REQUIRE(avformat_find_stream_info(recording, nullptr) >= 0);
            const int video = av_find_best_stream(recording, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            REQUIRE(video >= 0);
            AVPacket* packet = av_packet_alloc();
            REQUIRE(packet);
            unsigned keys = 0;
            while (av_read_frame(recording, packet) >= 0) {
                keys += packet->stream_index == video && (packet->flags & AV_PKT_FLAG_KEY) ? 1 : 0;
                av_packet_unref(packet);
            }
            av_packet_free(&packet);
            avformat_close_input(&recording);
            CHECK_MSG(keys >= 3, "Native encoder must emit periodic keyframes; got {} in {}", keys, name);
        }
    }
    // Existing takes remain untouched even through the shared Windows file writer.
    CHECK(!encoder_open(config, error));
}

LTEST_CASE(every_listed_card_writes_the_codec_it_is_listed_for) {
    using namespace munkicast::encode;
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    int at = 0;
    for (const auto& found : available_encoders()) {
        std::printf("  %s on %s [%s]\n", found.codec.c_str(),
                    found.gpu.empty() ? "whichever Windows picks" : found.gpu.c_str(), found.device.c_str());
        for (const char* suffix : {".mp4", ".mkv"}) {
            RuntimeConfig config;
            if (native_device)
                config.d3d11_device = munkicast::rhi::vk_d3d11_device(*native_device, true);
            config.path = (temporary.path() + QStringLiteral("/%1").arg(at++)).toUtf8().toStdString() + suffix;
            config.width = config.height = 256;
            config.source_rgba = true;
            config.fps_num = 30;
            config.audio_channels = 0;
            config.force_tier = ffmpeg_name(found.codec, found.implementation);
            config.device = found.device;
            config.video_options["rate_control"] = "cbr";
            std::string error;
            auto encoder = encoder_open(config, error);
            CHECK_MSG(encoder, "{} {}: {}", found.codec, found.gpu, error);
            if (!encoder)
                continue;
            std::vector<std::uint8_t> pixels(256 * 256 * 4, 255);
            for (std::size_t i = 0; i < pixels.size(); i += 4)
                pixels[i + 1] = pixels[i + 2] = 0;
            for (int i = 0; i < 60; ++i)
                REQUIRE_MSG(encoder_video(*encoder, pixels.data(), 1024, 1000000000ll * i / 30, error),
                            "{}", error);
            REQUIRE_MSG(encoder_finish(*encoder, error), "{}", error);
            encoder.reset();
            AVFormatContext* file = nullptr;
            REQUIRE(avformat_open_input(&file, config.path.c_str(), nullptr, nullptr) >= 0);
            REQUIRE(avformat_find_stream_info(file, nullptr) >= 0);
            const int video = av_find_best_stream(file, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            REQUIRE(video >= 0);
            const auto* par = file->streams[video]->codecpar;
            CHECK_EQ(par->codec_id == AV_CODEC_ID_HEVC, found.codec == "hevc");
            CHECK(par->width == 256 && par->height == 256);
            // Decoded, because a file can hold packets nobody can play: red has to come back red.
            auto* decoder = avcodec_alloc_context3(avcodec_find_decoder(par->codec_id));
            REQUIRE(avcodec_parameters_to_context(decoder, par) >= 0);
            REQUIRE(avcodec_open2(decoder, nullptr, nullptr) >= 0);
            auto* packet = av_packet_alloc();
            auto* frame = av_frame_alloc();
            int frames = 0, red = 0;
            const auto take = [&] {
                while (avcodec_receive_frame(decoder, frame) >= 0) {
                    ++frames;
                    red = frame->format == AV_PIX_FMT_NV12 ? frame->data[1][frame->linesize[1] * 64 + 129]
                                                           : frame->data[2][frame->linesize[2] * 64 + 64];
                }
            };
            while (av_read_frame(file, packet) >= 0) {
                if (packet->stream_index == video && avcodec_send_packet(decoder, packet) >= 0)
                    take();
                av_packet_unref(packet);
            }
            avcodec_send_packet(decoder, nullptr);
            take();
            CHECK_MSG(frames >= 59, "{} on {}{}: {} of 60 frames", found.codec, found.gpu, suffix, frames);
            CHECK_MSG(red > 200, "{} on {}{}: red came back as {}", found.codec, found.gpu, suffix, red);
            av_frame_free(&frame);
            av_packet_free(&packet);
            avcodec_free_context(&decoder);
            avformat_close_input(&file);
        }
    }
}

LTEST_CASE(renderer_records_on_every_graphics_card_at_once) {
    std::vector<munkicast::encode::AvailableEncoder> cards;
    for (auto& e : munkicast::encode::available_encoders())
        if (!e.device.empty() && e.codec == "h264")
            cards.push_back(std::move(e));
    std::printf("  recording on %zu graphics cards together\n", cards.size());
    if (cards.empty())
        return;
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto project = ldoc::make_default_project("Every card");
    auto& canvas = project.canvases.front();
    canvas.width = 640;
    canvas.height = 360;
    canvas.fps = {30, 1};
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.type = "source.color";
    source.settings["color"] = ldoc::Rgba::from_srgb8(255, 0, 0);
    source.settings["width"] = source.settings["height"] = std::int64_t{64};
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Red");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    project.scenes.front().roots.push_back(node);
    for (const auto& card : cards) {
        ldoc::Encode encode;
        encode.id = ldoc::Id::generate();
        encode.name = card.gpu;
        encode.canvas = canvas.id;
        encode.encoder.implementation = card.implementation;
        encode.encoder.extra["encoder.device"] = card.device;
        ldoc::Output output;
        output.id = ldoc::Id::generate();
        output.encode = encode.id;
        output.destination.kind = ldoc::DestinationKind::File;
        project.encodes.push_back(encode);
        project.outputs.push_back(output);
    }
    auto ends = lipc::Channel::pair();
    REQUIRE(ends);
    auto child = lcomp::spawn_renderer(renderer, std::move(ends->second).take_socket());
    REQUIRE(child);
    ends->first.set_peer_process(child->id);
    lcomp::PreviewLink link(std::move(ends->first));
    REQUIRE(link.take_hello(5000));
    REQUIRE(link.send_project(project));
    until(link, lcomp::PreviewEvent::Kind::Ack);
    const auto ask = [&](const lcomp::RecordRequest& request) {
        REQUIRE(link.send_record(request));
        for (;;) {
            const auto state = until(link, lcomp::PreviewEvent::Kind::Record).record;
            CHECK_MSG(state.error.empty(), "{}", state.error);
            if (state.control_reply)
                return state;
        }
    };
    const auto file = [&](std::size_t i) { return temporary.path() + QStringLiteral("/Card %1.mp4").arg(i); };
    for (std::size_t i = 0; i < cards.size(); ++i)
        CHECK_EQ(ask({true, project.encodes[i].id, file(i).toUtf8().toStdString(), project.outputs[i].id})
                     .outputs.size(), i + 1);
    ::Sleep(2500);
    for (std::size_t i = 0; i < cards.size(); ++i)
        (void)ask({false, project.encodes[i].id, {}, project.outputs[i].id});
    link.quit();
    link.close();
    REQUIRE(child->wait(5000));
    for (std::size_t i = 0; i < cards.size(); ++i) {
        AVFormatContext* recording = nullptr;
        REQUIRE(avformat_open_input(&recording, file(i).toUtf8().constData(), nullptr, nullptr) >= 0);
        REQUIRE(avformat_find_stream_info(recording, nullptr) >= 0);
        int frames = 0;
        AVPacket* packet = av_packet_alloc();
        while (av_read_frame(recording, packet) >= 0) {
            ++frames;
            av_packet_unref(packet);
        }
        av_packet_free(&packet);
        avformat_close_input(&recording);
        CHECK_MSG(frames > 45, "{} wrote only {} frames", cards[i].gpu, frames);
    }
}

LTEST_CASE(renderer_replay_and_recording_survive_forced_process_termination) {
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    auto project = ldoc::make_default_project("Interrupted recording");
    project.canvases.front().width = project.canvases.front().height = 64;
    project.canvases.front().fps = {30, 1};
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.type = "source.color";
    source.settings["color"] = ldoc::Rgba::from_srgb8(255, 0, 0);
    source.settings["width"] = source.settings["height"] = std::int64_t{64};
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Red");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    project.scenes.front().roots.push_back(node);
    ldoc::Encode encode;
    encode.id = ldoc::Id::generate();
    encode.canvas = project.canvases.front().id;
    encode.encoder.implementation = "mediafoundation";
    encode.encoder.keyframe_interval_ms = 500;
    project.encodes.push_back(encode);
    ldoc::Output output;
    output.id = ldoc::Id::generate();
    output.encode = encode.id;
    output.enabled = true;
    output.destination.kind = ldoc::DestinationKind::Replay;
    output.destination.replay_seconds = 2;
    output.destination.replay_memory_mb = 4;
    project.outputs.push_back(output);
    auto ends = lipc::Channel::pair();
    REQUIRE(ends);
    auto child = lcomp::spawn_renderer(renderer, std::move(ends->second).take_socket());
    REQUIRE(child);
    ends->first.set_peer_process(child->id);
    lcomp::PreviewLink link(std::move(ends->first));
    REQUIRE(link.take_hello(5000));
    REQUIRE(link.send_project(project));
    until(link, lcomp::PreviewEvent::Kind::Ack);
    lcomp::RecordRequest request{
        true, encode.id, {}, output.id, lcomp::RecordOperation::ReplayStart};
    REQUIRE(link.send_record(request));
    auto state = until(link, lcomp::PreviewEvent::Kind::Record).record;
    REQUIRE_MSG(state.replay && state.running, "{}", state.error);
    const auto path = temporary.path() + QStringLiteral("/Interrupted.mp4");
    request = {true, encode.id, path.toUtf8().toStdString()};
    REQUIRE(link.send_record(request));
    state = until(link, lcomp::PreviewEvent::Kind::Record).record;
    REQUIRE_MSG(state.recording && state.replay, "{}", state.error);
    ::Sleep(2800);
    const auto clip = temporary.path() + QStringLiteral("/Saved.mkv");
    request = {false, encode.id, clip.toUtf8().toStdString(), output.id,
               lcomp::RecordOperation::ReplaySave};
    REQUIRE(link.send_record(request));
    do {
        state = until(link, lcomp::PreviewEvent::Kind::Record).record;
        REQUIRE_MSG(state.error.empty(), "{}", state.error);
    } while (state.clip_path.empty());
    CHECK(state.clip_path == clip.toUtf8().toStdString());
    child->terminate();
    REQUIRE(child->wait(5000));
    link.close();
    for (const auto& file : {path, clip}) {
        ComPtr<IMFSourceReader> reader;
        REQUIRE(SUCCEEDED(MFCreateSourceReaderFromURL(
            reinterpret_cast<const wchar_t*>(file.utf16()), nullptr, &reader)));
        ComPtr<IMFMediaType> type;
        REQUIRE(SUCCEEDED(MFCreateMediaType(&type)));
        REQUIRE(SUCCEEDED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)));
        REQUIRE(SUCCEEDED(type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12)));
        REQUIRE(SUCCEEDED(reader->SetCurrentMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, type.Get())));
        unsigned frames = 0;
        for (int attempt = 0; attempt < 150; ++attempt) {
            DWORD flags = 0;
            ComPtr<IMFSample> sample;
            REQUIRE(SUCCEEDED(
                reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
                                   nullptr, &flags, nullptr, &sample)));
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
                break;
            frames += sample ? 1 : 0;
        }
        if (frames < 15) temporary.setAutoRemove(false);
        CHECK_MSG(frames >= 15, "Recovered {} frames from {}", frames, file.toStdString());
    }
}

void native_projector_presents_gpu_pixels_and_handles_resize_and_close() {
    auto project = ldoc::make_default_project("Native projector");
    project.canvases.front().width = 1920;
    project.canvases.front().height = 1080;
    project.canvases.front().fps = {60, 1};
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.type = "source.color";
    source.settings["color"] = ldoc::Rgba::from_srgb8(255, 0, 0);
    source.settings["width"] = source.settings["height"] = std::int64_t{64};
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Red");
    std::get<ldoc::SourceData>(node.data).source = source.id;
    node.layout.fit = ldoc::FitMode::Stretch;
    node.layout.size = {1, 1};
    project.scenes.front().roots.push_back(node);
    QTemporaryDir temporary;
    REQUIRE(temporary.isValid());
    ldoc::Encode encode;
    encode.id = ldoc::Id::generate();
    encode.canvas = project.canvases.front().id;
    encode.encoder.implementation = "mediafoundation";
    project.encodes.push_back(encode);
    ldoc::AudioEncode audio;
    audio.id = ldoc::Id::generate();
    audio.bus = project.buses.front().id;
    project.audio_encodes.push_back(audio);
    ldoc::Output file_output;
    file_output.id = ldoc::Id::generate();
    file_output.encode = encode.id;
    file_output.audio_encode = audio.id;
    file_output.destination.kind = ldoc::DestinationKind::File;
    project.outputs.push_back(file_output);
    auto stream_output = file_output;
    stream_output.id = ldoc::Id::generate();
    stream_output.enabled = true;
    stream_output.destination.kind = ldoc::DestinationKind::Rtmp;
    project.outputs.push_back(stream_output);
    QTcpServer reservation;
    REQUIRE(reservation.listen(QHostAddress::LocalHost, 0));
    const auto url =
        "rtmp://127.0.0.1:" + std::to_string(reservation.serverPort()) + "/live/projector";
    reservation.close();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    auto receiver = std::async(std::launch::async, [&] {
        auto* input = avformat_alloc_context();
        if (!input)
            return -1;
        input->interrupt_callback = {
            [](void* value) {
                return std::chrono::steady_clock::now() >=
                               *static_cast<const std::chrono::steady_clock::time_point*>(value)
                           ? 1
                           : 0;
            },
            const_cast<void*>(static_cast<const void*>(&deadline))};
        AVDictionary* options = nullptr;
        av_dict_set(&options, "listen", "1", 0);
        av_dict_set(&options, "listen_timeout", "5", 0);
        const auto opened = avformat_open_input(&input, url.c_str(), nullptr, &options);
        av_dict_free(&options);
        if (opened < 0) {
            avformat_close_input(&input);
            return -2;
        }
        auto* packet = av_packet_alloc();
        int frames = 0;
        if (packet)
            while (av_read_frame(input, packet) >= 0) {
                frames +=
                    input->streams[packet->stream_index]->codecpar->codec_id == AV_CODEC_ID_H264
                        ? 1
                        : 0;
                av_packet_unref(packet);
            }
        av_packet_free(&packet);
        avformat_close_input(&input);
        return frames;
    });
    auto ends = lipc::Channel::pair();
    REQUIRE(ends);
    auto child = lcomp::spawn_renderer(renderer, std::move(ends->second).take_socket());
    REQUIRE(child);
    ends->first.set_peer_process(child->id);
    lcomp::PreviewLink link(std::move(ends->first));
    REQUIRE(link.take_hello(5000));
    REQUIRE(link.send_project(project));
    until(link, lcomp::PreviewEvent::Kind::Ack);
    lcomp::RecordRequest streaming{true, encode.id, url, stream_output.id};
    REQUIRE(link.send_record(streaming));
    const auto stream_started = until(link, lcomp::PreviewEvent::Kind::Record).record;
    REQUIRE_MSG(stream_started.running && stream_started.streaming, "{}", stream_started.error);
    lcomp::RecordRequest recording{true, encode.id,
                                   (temporary.path() + "/Projector.mp4").toUtf8().toStdString()};
    REQUIRE(link.send_record(recording));
    const auto started = until(link, lcomp::PreviewEvent::Kind::Record).record;
    REQUIRE_MSG(started.running, "{}", started.error);
    const auto request =
        QJsonDocument(
            QJsonObject{{"id", 1},
                        {"canvas", QString::fromStdString(project.canvases.front().id.to_string())},
                        {"fullscreen", false},
                        {"screen", ""}})
            .toJson(QJsonDocument::Compact);
    REQUIRE(link.send_projector(request.toStdString()));
    auto state =
        QJsonDocument::fromJson(
            QByteArray::fromStdString(until(link, lcomp::PreviewEvent::Kind::Projector).projector))
            .object();
    REQUIRE_MSG(state["error"].toString().isEmpty(), "{}", state["error"].toString().toStdString());
    for (int attempt = 0; attempt < 50; ++attempt) {
        ::Sleep(50);
        REQUIRE(link.send_projector("{\"status\":true}"));
        state = QJsonDocument::fromJson(
                    QByteArray::fromStdString(
                        until(link, lcomp::PreviewEvent::Kind::Projector).projector))
                    .object();
        REQUIRE_MSG(state["error"].toString().isEmpty(), "{}",
                    state["error"].toString().toStdString());
        if (state["windows"].toArray().first().toObject()["submitted"].toInt() >= 3)
            break;
    }
    REQUIRE_MSG(state["windows"].toArray().first().toObject()["submitted"].toInt() >= 3, "{}",
                QJsonDocument(state).toJson(QJsonDocument::Compact).toStdString());

    struct Search {
        DWORD pid;
        HWND window = nullptr;
    } search{child->id};

    EnumWindows(
        [](HWND window, LPARAM opaque) -> BOOL {
            auto& found = *reinterpret_cast<Search*>(opaque);
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            wchar_t title[64]{};
            GetWindowTextW(window, title, 64);
            if (pid == found.pid && std::wstring_view(title) == L"MunkiCast Projector")
                found.window = window;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    REQUIRE(search.window);
    for (int resize = 0; resize < 12; ++resize) {
        REQUIRE(SetWindowPos(search.window, nullptr, 100, 100, resize % 2 ? 640 : 800,
                             resize % 2 ? 480 : 600, SWP_NOZORDER | SWP_NOACTIVATE));
        ::Sleep(60);
    }
    REQUIRE(SetWindowPos(search.window, HWND_TOPMOST, 100, 100, 640, 480,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW));
    REQUIRE(IsWindowVisible(search.window));
    SetForegroundWindow(search.window);
    ::Sleep(250);
    RECT bounds{};
    REQUIRE(GetClientRect(search.window, &bounds));
    POINT centre{bounds.right / 2, bounds.bottom / 2};
    REQUIRE(ClientToScreen(search.window, &centre));
    const auto screen = GetDC(nullptr);
    REQUIRE(screen);
    const auto pixel = GetPixel(screen, centre.x, centre.y);
    ReleaseDC(nullptr, screen);
    REQUIRE(pixel != CLR_INVALID);
    CHECK_MSG(GetRValue(pixel) > 220 && GetGValue(pixel) < 30 && GetBValue(pixel) < 30,
              "Projector centre must contain red GPU output; pixel {}", pixel);
    REQUIRE(link.send_projector("{\"status\":true}"));
    state =
        QJsonDocument::fromJson(
            QByteArray::fromStdString(until(link, lcomp::PreviewEvent::Kind::Projector).projector))
            .object();
    CHECK(state["windows"].toArray().first().toObject()["width"].toInt() == bounds.right);
    PostMessageW(search.window, WM_KEYDOWN, VK_ESCAPE, 0);
    ::Sleep(100);
    REQUIRE(link.send_projector("{\"status\":true}"));
    state =
        QJsonDocument::fromJson(
            QByteArray::fromStdString(until(link, lcomp::PreviewEvent::Kind::Projector).projector))
            .object();
    CHECK(state["windows"].toArray().isEmpty());
    recording.start = false;
    recording.encode = ldoc::Id::nil();
    REQUIRE(link.send_record(recording));
    auto stopped = until(link, lcomp::PreviewEvent::Kind::Record).record;
    while (!stopped.control_reply)
        stopped = until(link, lcomp::PreviewEvent::Kind::Record).record;
    CHECK_MSG(!stopped.running && stopped.error.empty(), "{}", stopped.error);
    CHECK(stopped.frames >= 60);
    std::printf(
        "1080p60 projector create/12 resizes/close: frames=%llu missed=%llu encode_lag=%llu\n",
        static_cast<unsigned long long>(stopped.frames),
        static_cast<unsigned long long>(stopped.missed),
        static_cast<unsigned long long>(stopped.encode_lag));
    CHECK(stopped.missed == 0);
    CHECK(stopped.encode_lag == 0);
    const auto received = receiver.get();
    std::printf("Projector stress RTMP video packets=%d encoded_frames=%llu\n", received,
                static_cast<unsigned long long>(stopped.frames));
    CHECK_MSG(received >= static_cast<int>(stopped.frames) - 2,
              "RTMP received {} video packets for {} encoded frames", received, stopped.frames);
    AVFormatContext* recorded = nullptr;
    REQUIRE(avformat_open_input(&recorded, recording.path.c_str(), nullptr, nullptr) >= 0);
    REQUIRE(avformat_find_stream_info(recorded, nullptr) >= 0);
    auto* recorded_packet = av_packet_alloc();
    REQUIRE(recorded_packet);
    int recorded_frames = 0;
    while (av_read_frame(recorded, recorded_packet) >= 0) {
        recorded_frames +=
            recorded->streams[recorded_packet->stream_index]->codecpar->codec_id == AV_CODEC_ID_H264
                ? 1
                : 0;
        av_packet_unref(recorded_packet);
    }
    av_packet_free(&recorded_packet);
    avformat_close_input(&recorded);
    std::printf("Projector stress recorded video packets=%d\n", recorded_frames);
    CHECK(recorded_frames >= static_cast<int>(stopped.frames) - 2);
    link.quit();
    REQUIRE(child->wait(5000));
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc != 2 && argc != 3)
        return 2;
    renderer = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(argv[1])));
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
        return 2;
    if (FAILED(MFStartup(MF_VERSION))) {
        CoUninitialize();
        return 2;
    }
    if (argc == 3 && (std::string_view(argv[2]) == "--capture-card" ||
                      std::string_view(argv[2]) == "--capture-soak" ||
                      std::string_view(argv[2]) == "--combined-short" ||
                      std::string_view(argv[2]) == "--combined-soak")) {
        if (std::string_view(argv[2]) == "--capture-soak")
            capture_seconds = 120;
        if (std::string_view(argv[2]) == "--combined-short") {
            combined_capture = true;
            capture_seconds = 45;
        }
        if (std::string_view(argv[2]) == "--combined-soak") {
            combined_capture = true;
            capture_seconds = 1800;
        }
        ltest::registry().clear();
        ltest::registry().push_back({"elgato_product_capture", elgato_product_capture});
    }
    if (argc == 3 && std::string_view(argv[2]) == "--projector") {
        ltest::registry().clear();
        ltest::registry().push_back(
            {"native_projector",
             native_projector_presents_gpu_pixels_and_handles_resize_and_close});
    }
    if (argc == 3 && std::string_view(argv[2]) == "--native") {
        std::string error;
        native_device = munkicast::rhi::vk_init("", error);
        if (!native_device || !munkicast::rhi::vk_d3d11_device(*native_device, true))
            return 2;
    }
    const auto result = ltest::run_all("windows_product");
    native_device.reset();
    MFShutdown();
    CoUninitialize();
    return result;
}
