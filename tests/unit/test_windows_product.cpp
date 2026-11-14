// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcomp/preview.hpp"
#include "ldoc/project_io.hpp"
#include "ltest.hpp"

#include <QCoreApplication>
#include <QTemporaryDir>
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

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc != 2)
        return 2;
    renderer = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(argv[1])));
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
        return 2;
    if (FAILED(MFStartup(MF_VERSION))) {
        CoUninitialize();
        return 2;
    }
    const auto result = ltest::run_all("windows_product");
    MFShutdown();
    CoUninitialize();
    return result;
}
