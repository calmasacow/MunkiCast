// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lencode/native_recorder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <codecapi.h>
#include <deque>
#include <format>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdexcept>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

namespace lencode {
namespace {
void checked(HRESULT result, const char* action) {
    if (FAILED(result))
        throw std::runtime_error(
            std::format("{}: HRESULT {:08x}", action, static_cast<unsigned long>(result)));
}

const std::array<int, 256> rec709 = [] {
    std::array<int, 256> table{};
    for (std::size_t i = 0; i < table.size(); ++i) {
        const double srgb = static_cast<double>(i) / 255;
        const double linear =
            srgb <= 0.04045 ? srgb / 12.92 : std::pow((srgb + 0.055) / 1.055, 2.4);
        table[i] = static_cast<int>(std::lround(
            255 * (linear < 0.018 ? 4.5 * linear : 1.099 * std::pow(linear, 0.45) - 0.099)));
    }
    return table;
}();
} // namespace

struct NativeRecorder::Impl {
    ComPtr<IMFSinkWriter> writer;
    ComPtr<IMFByteStream> stream;
    DWORD index = 0;
    DWORD audio_index = 0;
    bool audio = false;
    std::uint64_t audio_frames = 0;
    std::deque<float> pending_audio;
    std::function<void(const ldoc::Id&)> select_audio;
    std::function<std::vector<float>()> audio_samples;
    ldoc::Id canvas;
    int width = 0, height = 0;
    LONGLONG duration = 0;
    std::chrono::steady_clock::time_point started;
    lcomp::RecordState state;
    std::filesystem::path path;

    void stop() {
        const auto result = writer ? writer->Finalize() : S_OK;
        writer.Reset();
        // The MP4 sink finalizes and closes its byte stream; flushing that closed stream fails.
        stream.Reset();
        state.running = state.recording = false;
        if (select_audio)
            select_audio(ldoc::Id::nil());
        audio = false;
        pending_audio.clear();
        checked(result, "finalize recording (partial file retained)");
    }
};

NativeRecorder::NativeRecorder(std::function<void(const ldoc::Id&)> select_audio,
                               std::function<std::vector<float>()> audio_samples)
    : impl_(std::make_unique<Impl>()) {
    impl_->select_audio = std::move(select_audio);
    impl_->audio_samples = std::move(audio_samples);
}

NativeRecorder::~NativeRecorder() {
    try {
        impl_->stop();
    } catch (...) {
    }
}

bool NativeRecorder::wants(const ldoc::Id& canvas) const {
    return impl_->state.running && canvas == impl_->canvas;
}

lcomp::RecordState NativeRecorder::control(const lcomp::RecordRequest& request,
                                           const ldoc::Project& project) {
    const bool was_running = impl_->state.running;
    try {
        impl_->state.error.clear();
        impl_->state.control_reply = true;
        if (request.operation != lcomp::RecordOperation::Output)
            throw std::runtime_error("Replay is unavailable in the Windows MVP");
        if (!request.start) {
            impl_->stop();
            return impl_->state;
        }
        if (impl_->state.running)
            throw std::runtime_error("A recording is already running");
        const auto* encode = project.encode(request.encode);
        const auto* canvas = encode ? project.canvas(encode->canvas) : nullptr;
        if (!encode || !canvas)
            throw std::runtime_error("Recording encode/canvas is missing");
        if (encode->encoder.codec != "h264" || encode->encoder.implementation != "mediafoundation")
            throw std::runtime_error("Select H.264 (Windows Media Foundation) for this encode");
        if (!encode->encoder.preset.empty() || !encode->encoder.extra.empty())
            throw std::runtime_error(
                "Windows recording requires default preset and no extra encoder options");
        if (encode->encoder.rate_control != "cbr" && encode->encoder.rate_control != "vbr")
            throw std::runtime_error("Windows recording supports CBR or VBR");
        if (encode->encoder.keyframe_interval_ms < 0 ||
            encode->encoder.keyframe_interval_ms > 600000)
            throw std::runtime_error("Invalid keyframe interval");
        const ldoc::AudioEncode* audio = nullptr;
        if (!request.output.is_nil()) {
            const auto output =
                std::ranges::find(project.outputs, request.output, &ldoc::Output::id);
            if (output == project.outputs.end() ||
                output->destination.kind != ldoc::DestinationKind::File)
                throw std::runtime_error("Windows output must be a file destination");
            if (output->audio_encode) {
                audio = project.audio_encode(*output->audio_encode);
                if (!audio || audio->codec != "aac" || !project.bus(audio->bus) ||
                    !audio->extra.empty() || audio->bitrate_kbps < 96 ||
                    audio->bitrate_kbps > 320 || !impl_->select_audio || !impl_->audio_samples)
                    throw std::runtime_error(
                        "Windows audio recording requires AAC 96..320 kbps and a connected bus");
            }
        }
        if (encode->encoder.bitrate_kbps <= 0 || encode->encoder.bitrate_kbps > 1000000)
            throw std::runtime_error("Invalid video bitrate");
        if (encode->rescale)
            throw std::runtime_error("Recording rescale is unavailable; use the canvas size");
        if (canvas->width <= 0 || canvas->height <= 0 || canvas->width > 8192 ||
            canvas->height > 8192 || canvas->width % 2 || canvas->height % 2 ||
            !canvas->fps.valid() || canvas->color_space != ldoc::ColorSpace::Rec709)
            throw std::runtime_error("Recording requires an even-sized SDR Rec.709 canvas");
        if (request.path.empty() || !request.path.ends_with(".mp4"))
            throw std::runtime_error("Windows recordings use .mp4");
        const auto path = std::filesystem::path{std::u8string{
            reinterpret_cast<const char8_t*>(request.path.data()), request.path.size()}};
        if (path.native().find(L'\0') != std::wstring::npos)
            throw std::runtime_error("Invalid recording path");
        impl_->state = {};
        impl_->state.output = request.output;
        impl_->width = canvas->width;
        impl_->height = canvas->height;
        impl_->canvas = canvas->id;
        impl_->path = path;
        impl_->duration = 10000000ll * canvas->fps.den / canvas->fps.num;
        if (impl_->duration <= 0)
            throw std::runtime_error("Invalid recording frame rate");
        ComPtr<IMFAttributes> attributes;
        checked(::MFCreateAttributes(&attributes, 2), "create recorder attributes");
        checked(attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4),
                "select MP4");
        checked(::MFCreateFile(MF_ACCESSMODE_WRITE, MF_OPENMODE_FAIL_IF_EXIST, MF_FILEFLAGS_NONE,
                               path.c_str(), &impl_->stream),
                "create new recording (existing files are preserved)");
        checked(::MFCreateSinkWriterFromURL(path.c_str(), impl_->stream.Get(), attributes.Get(),
                                            &impl_->writer),
                "create native MP4 writer");
        ComPtr<IMFMediaType> type;
        checked(::MFCreateMediaType(&type), "create encoder type");
        checked(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "select video");
        checked(type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264), "select H.264");
        checked(type->SetUINT32(MF_MT_AVG_BITRATE,
                                static_cast<UINT32>(encode->encoder.bitrate_kbps) * 1000),
                "set bitrate");
        checked(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive),
                "set progressive video");
        checked(::MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, canvas->width, canvas->height),
                "set frame size");
        checked(
            ::MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, canvas->fps.num, canvas->fps.den),
            "set frame rate");
        checked(::MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1),
                "set pixel aspect");
        checked(type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709),
                "set colour matrix");
        checked(type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235),
                "set video range");
        checked(type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709), "set transfer");
        checked(type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709), "set primaries");
        checked(impl_->writer->AddStream(type.Get(), &impl_->index), "add H.264 output");
        ComPtr<IMFMediaType> input;
        checked(MFCreateMediaType(&input), "create input type");
        checked(type->CopyAllItems(input.Get()), "copy video geometry");
        checked(input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12), "select NV12 input");
        ComPtr<IMFAttributes> parameters;
        checked(MFCreateAttributes(&parameters, 2), "create encoder parameters");
        checked(parameters->SetUINT32(CODECAPI_AVEncCommonRateControlMode,
                                      encode->encoder.rate_control == "cbr"
                                          ? eAVEncCommonRateControlMode_CBR
                                          : eAVEncCommonRateControlMode_PeakConstrainedVBR),
                "set rate control");
        if (encode->encoder.keyframe_interval_ms)
            checked(
                parameters->SetUINT32(CODECAPI_AVEncMPVGOPSize,
                                      static_cast<UINT32>(std::max<std::uint64_t>(
                                          1, std::uint64_t{static_cast<unsigned>(
                                                 encode->encoder.keyframe_interval_ms)} *
                                                 canvas->fps.num / (1000ull * canvas->fps.den)))),
                "set keyframe interval");
        checked(impl_->writer->SetInputMediaType(impl_->index, input.Get(), parameters.Get()),
                "negotiate native encoder");
        impl_->audio = audio != nullptr;
        impl_->audio_frames = 0;
        impl_->pending_audio.clear();
        if (audio) {
            ComPtr<IMFMediaType> output_type, input_type;
            checked(MFCreateMediaType(&output_type), "create AAC type");
            checked(output_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio), "select audio");
            checked(output_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC), "select AAC");
            checked(output_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2), "set AAC channels");
            checked(output_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000), "set AAC rate");
            checked(output_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16), "set AAC depth");
            checked(output_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                                           static_cast<UINT32>(audio->bitrate_kbps) * 125),
                    "set AAC bitrate");
            checked(output_type->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0), "select raw AAC");
            checked(impl_->writer->AddStream(output_type.Get(), &impl_->audio_index),
                    "add AAC output");
            checked(MFCreateMediaType(&input_type), "create PCM type");
            checked(input_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio), "select PCM audio");
            checked(input_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM), "select PCM16");
            checked(input_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2), "set PCM channels");
            checked(input_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000), "set PCM rate");
            checked(input_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16), "set PCM depth");
            checked(input_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4), "set PCM alignment");
            checked(input_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 192000),
                    "set PCM byte rate");
            checked(impl_->writer->SetInputMediaType(impl_->audio_index, input_type.Get(), nullptr),
                    "negotiate AAC encoder");
        }
        checked(impl_->writer->BeginWriting(), "start recording");
        if (audio)
            impl_->select_audio(audio->bus);
        impl_->started = std::chrono::steady_clock::now();
        impl_->state.running = impl_->state.recording = true;
    } catch (const std::exception& error) {
        if (!was_running) {
            try {
                impl_->stop();
            } catch (...) {
            }
        }
        impl_->state.error = error.what();
    }
    return impl_->state;
}

std::optional<lcomp::RecordState>
NativeRecorder::frame(const ldoc::Id& canvas, const lcomp::Picture& picture,
                      std::chrono::steady_clock::time_point time) {
    if (!wants(canvas))
        return {};
    try {
        const auto w = impl_->width, h = impl_->height;
        if (picture.width != w || picture.height != h || !picture.read_from() ||
            picture.stride < static_cast<unsigned>(w) * 4 ||
            (!picture.borrowed && picture.pixels.size() < std::size_t{picture.stride} * h))
            throw std::runtime_error(
                "Recording frame dimensions changed; stop and restart recording");
        ComPtr<IMFMediaBuffer> buffer;
        const auto size = static_cast<DWORD>(w) * static_cast<DWORD>(h) * 3 / 2;
        checked(::MFCreateMemoryBuffer(size, &buffer), "allocate recording sample");
        BYTE* data = nullptr;
        checked(buffer->Lock(&data, nullptr, nullptr), "map recording sample");
        const auto* rgba = picture.read_from();
        for (int y = 0; y < h; y += 2)
            for (int x = 0; x < w; x += 2) {
                int red = 0, green = 0, blue = 0;
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx) {
                        const auto* pixel =
                            rgba + std::size_t{picture.stride} * (y + dy) + (x + dx) * 4;
                        const int r = rec709[pixel[0]], g = rec709[pixel[1]], b = rec709[pixel[2]];
                        red += r;
                        green += g;
                        blue += b;
                        data[static_cast<std::size_t>(y + dy) * w + x + dx] = static_cast<BYTE>(
                            std::clamp(16 + ((47 * r + 157 * g + 16 * b + 128) >> 8), 16, 235));
                    }
                const auto chroma =
                    static_cast<std::size_t>(w) * h + static_cast<std::size_t>(y / 2) * w + x;
                data[chroma] = static_cast<BYTE>(
                    std::clamp(128 + ((-26 * red - 87 * green + 112 * blue + 512) >> 10), 16, 240));
                data[chroma + 1] = static_cast<BYTE>(
                    std::clamp(128 + ((112 * red - 102 * green - 10 * blue + 512) >> 10), 16, 240));
            }
        checked(buffer->Unlock(), "unmap recording sample");
        checked(buffer->SetCurrentLength(size), "set sample length");
        ComPtr<IMFSample> sample;
        checked(::MFCreateSample(&sample), "create sample");
        checked(sample->AddBuffer(buffer.Get()), "attach sample");
        const auto stamp =
            std::chrono::duration_cast<std::chrono::nanoseconds>(time - impl_->started).count() /
            100;
        checked(sample->SetSampleTime(std::max<LONGLONG>(stamp, 0)), "set sample timestamp");
        checked(sample->SetSampleDuration(impl_->duration), "set sample duration");
        checked(impl_->writer->WriteSample(impl_->index, sample.Get()), "encode video frame");
        if (impl_->audio) {
            const auto pcm = impl_->audio_samples();
            for (const float value : pcm)
                impl_->pending_audio.push_back(std::isfinite(value) ? value : 0);
            while (impl_->pending_audio.size() > 96000)
                impl_->pending_audio.pop_front();
            const auto target = static_cast<std::uint64_t>(
                (std::max<LONGLONG>(stamp, 0) + impl_->duration) * 48000 / 10000000);
            if (target > impl_->audio_frames) {
                const auto frames = std::min<std::uint64_t>(target - impl_->audio_frames, 48000);
                ComPtr<IMFMediaBuffer> audio_buffer;
                checked(MFCreateMemoryBuffer(static_cast<DWORD>(frames * 4), &audio_buffer),
                        "allocate PCM sample");
                BYTE* bytes = nullptr;
                checked(audio_buffer->Lock(&bytes, nullptr, nullptr), "map PCM sample");
                auto* samples = reinterpret_cast<short*>(bytes);
                for (std::size_t i = 0; i < frames * 2; ++i) {
                    const float value =
                        impl_->pending_audio.empty() ? 0 : impl_->pending_audio.front();
                    samples[i] = static_cast<short>(
                        std::lround(std::clamp(value, -1.0f, 0.999969f) * 32768));
                    if (!impl_->pending_audio.empty())
                        impl_->pending_audio.pop_front();
                }
                checked(audio_buffer->Unlock(), "unmap PCM sample");
                checked(audio_buffer->SetCurrentLength(static_cast<DWORD>(frames * 4)),
                        "set PCM length");
                ComPtr<IMFSample> audio_sample;
                checked(MFCreateSample(&audio_sample), "create audio sample");
                checked(audio_sample->AddBuffer(audio_buffer.Get()), "attach PCM");
                checked(audio_sample->SetSampleTime(
                            static_cast<LONGLONG>(impl_->audio_frames * 10000000 / 48000)),
                        "set audio timestamp");
                checked(audio_sample->SetSampleDuration(
                            static_cast<LONGLONG>(frames * 10000000 / 48000)),
                        "set audio duration");
                checked(impl_->writer->WriteSample(impl_->audio_index, audio_sample.Get()),
                        "encode AAC audio");
                impl_->audio_frames += frames;
            }
        }
        ++impl_->state.frames;
        std::error_code error;
        const auto bytes = std::filesystem::file_size(impl_->path, error);
        if (!error)
            impl_->state.bytes = bytes;
        impl_->state.control_reply = false;
    } catch (const std::exception& error) {
        try {
            impl_->stop();
        } catch (...) {
        }
        impl_->state.error = error.what();
    }
    return impl_->state;
}
} // namespace lencode
