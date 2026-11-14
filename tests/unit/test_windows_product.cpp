// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcapture/audio.hpp"
#include "lcapture/video.hpp"
#include "lcomp/preview.hpp"
#include "ldoc/project_io.hpp"
#include "lencode/native_recorder.hpp"
#include "ltest.hpp"

#include <QCoreApplication>
#include <QTemporaryDir>
#include <cmath>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

namespace {
std::filesystem::path renderer;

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
    REQUIRE(ldoc::create_project(project, directory / L"show-ユニコード.munkicast"));
    auto reopened = ldoc::open_project(directory / L"show-ユニコード.munkicast");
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

static void elgato_product_capture() {
    auto project = ldoc::make_default_project("Elgato acceptance");
    auto& canvas = project.canvases.front();
    canvas.width = 640;
    canvas.height = 360;
    canvas.fps = {30, 1};
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.name = "Elgato HDMI";
    source.type = "source.v4l2";
    for (const auto& device : munkicast::capture::list_video_devices())
        if (device.name.find("4K60") != std::string::npos)
            source.settings["device"] = device.path;
    REQUIRE(source.settings.contains("device"));
    source.settings["audioDevice"] = std::string("default");
    project.sources.push_back(source);
    auto node = ldoc::make_node(ldoc::NodeKind::Source, "Elgato HDMI");
    auto& placed = std::get<ldoc::SourceData>(node.data);
    placed.source = source.id;
    placed.audio.bus = project.buses.front().id;
    node.transform.scale = {640.0 / 3840, 360.0 / 2160};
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
    auto pair = lipc::Channel::pair();
    REQUIRE(pair);
    auto child = lcomp::spawn_renderer(renderer, pair->second.take_socket());
    REQUIRE_MSG(child.has_value(), "{}", child ? "" : child.error());
    pair->first.set_peer_process(child->id);
    lcomp::PreviewLink link{std::move(pair->first)};
    REQUIRE(link.take_hello(5000));
    REQUIRE(link.send_project(project));
    bool frame = false, signal = false;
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
            for (const auto& level : (**event).audio)
                signal |= level.available && (level.left > 0.00001f || level.right > 0.00001f);
        if ((**event).kind == lcomp::PreviewEvent::Kind::Ack) {
            ::Sleep(20);
            REQUIRE(link.refresh());
        }
    }
    REQUIRE_MSG(frame && signal, "Elgato renderer video={} audio={}", frame, signal);
    until(link, lcomp::PreviewEvent::Kind::Ack);
    auto path = std::filesystem::absolute("build/windows-x64") /
                ("elgato-" + ldoc::Id::generate().to_string() + ".mp4");
    const auto utf8 = path.u8string();
    lcomp::RecordRequest request;
    request.start = true;
    request.encode = video.id;
    request.output = output.id;
    request.path.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
    REQUIRE(link.send_record(request));
    const auto started = until(link, lcomp::PreviewEvent::Kind::Record).record;
    REQUIRE_MSG(started.running, "{}", started.error);
    ::Sleep(3000);
    request.start = false;
    REQUIRE(link.send_record(request));
    const auto stopped = until(link, lcomp::PreviewEvent::Kind::Record).record;
    REQUIRE_MSG(!stopped.running && stopped.error.empty(), "{}", stopped.error);
    REQUIRE(stopped.frames >= 30);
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
        std::size_t bytes_decoded = 0;
        float peak = 0;
        for (int i = 0; i < 200; ++i) {
            ComPtr<IMFSample> sample;
            DWORD flags = 0;
            LONGLONG timestamp = 0;
            REQUIRE(SUCCEEDED(reader->ReadSample(static_cast<DWORD>(stream), 0, nullptr, &flags,
                                                 &timestamp, &sample)));
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
                break;
            if (!sample)
                continue;
            ComPtr<IMFMediaBuffer> buffer;
            REQUIRE(SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)));
            BYTE* bytes = nullptr;
            DWORD length = 0;
            REQUIRE(SUCCEEDED(buffer->Lock(&bytes, nullptr, &length)));
            bytes_decoded += length;
            if (!video_stream)
                for (std::size_t j = 0; j < length / sizeof(float); ++j)
                    peak = std::max(peak, std::abs(reinterpret_cast<float*>(bytes)[j]));
            REQUIRE(SUCCEEDED(buffer->Unlock()));
        }
        REQUIRE(bytes_decoded > 48000);
        REQUIRE(video_stream || peak > 0.00001f);
        std::printf("Elgato recorded %s: decoded=%zu bytes peak=%f\n",
                    video_stream ? "video" : "audio", bytes_decoded, static_cast<double>(peak));
    }
    std::printf("Elgato product capture: PASS frames=%llu file=%s\n",
                static_cast<unsigned long long>(stopped.frames), path.string().c_str());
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
    if (argc == 3 && std::string_view(argv[2]) == "--capture-card") {
        ltest::registry().clear();
        ltest::registry().push_back({"elgato_product_capture", elgato_product_capture});
    }
    const auto result = ltest::run_all("windows_product");
    MFShutdown();
    CoUninitialize();
    return result;
}
