// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "mf_d3d11.hpp"

#include "lencode/hardware.hpp"

#include <algorithm>
#include <strmif.h>
#include <codecapi.h>
#include <condition_variable>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <cstring>
#include <deque>
#include <format>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mutex>
#include <stdexcept>
#include <lcore/log.hpp>
#include <wrl.h>

using Microsoft::WRL::ComPtr;

namespace munkicast::encode {
bool mf_hardware_h264_available() {
    const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com))
        return false;
    bool available = false;
    if (SUCCEEDED(MFStartup(MF_VERSION))) {
        IMFActivate** encoders = nullptr;
        UINT32 count = 0;
        MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, MFVideoFormat_H264};
        const auto result = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                                      MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr,
                                      &output, &encoders, &count);
        available = SUCCEEDED(result) && count > 0;
        for (UINT32 i = 0; encoders && i < count; ++i)
            encoders[i]->Release();
        CoTaskMemFree(encoders);
        MFShutdown();
    }
    CoUninitialize();
    return available;
}

namespace {
void checked(HRESULT result, const char* action) {
    if (FAILED(result))
        throw std::runtime_error(
            std::format("{}: HRESULT {:08x}", action, static_cast<unsigned long>(result)));
}

struct Event {
    MediaEventType type = MEUnknown;
    HRESULT status = S_OK;
};

struct EventQueue {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Event> events;
    bool closed = false;
    HRESULT failure = S_OK;
};

class Events final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMFAsyncCallback> {
  public:
    ComPtr<IMFMediaEventGenerator> source;
    std::shared_ptr<EventQueue> queue;

    HRESULT STDMETHODCALLTYPE GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult* result) override {
        ComPtr<IMFMediaEvent> event;
        Event received;
        received.status = source->EndGetEvent(result, &event);
        if (SUCCEEDED(received.status)) {
            received.status = event->GetType(&received.type);
            if (SUCCEEDED(received.status))
                event->GetStatus(&received.status);
        }
        {
            std::lock_guard lock(queue->mutex);
            if (queue->closed)
                return S_OK;
            if (queue->events.size() >= 256) {
                queue->events.clear();
                received.status = E_OUTOFMEMORY;
            }
            try {
                queue->events.push_back(received);
            } catch (...) {
                queue->failure = E_OUTOFMEMORY;
            }
        }
        queue->ready.notify_one();
        if (SUCCEEDED(received.status)) {
            const auto next = source->BeginGetEvent(this, nullptr);
            if (FAILED(next)) {
                std::lock_guard lock(queue->mutex);
                queue->failure = next;
                queue->ready.notify_one();
            }
        }
        return S_OK;
    }
};

/// The tracked sample retains a GPU lease until the MFT releases its input. Vulkan may
/// reacquire key 0 only after this callback, including delayed or flushed input samples.
class SampleDone final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMFAsyncCallback> {
  public:
    std::shared_ptr<const capture::D3d11Frame> owner;

    ~SampleDone() {
        if (owner)
            owner->allocation->mutex->ReleaseSync(0);
    }

    HRESULT STDMETHODCALLTYPE GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult*) override {
        if (owner) {
            owner->allocation->mutex->ReleaseSync(0);
            owner.reset();
        }
        return S_OK;
    }
};

void codec_value(ICodecAPI* codec, const GUID& key, ULONG value, bool required = false) {
    VARIANT data{};
    data.vt = VT_UI4;
    data.ulVal = value;
    const auto result = codec->SetValue(&key, &data);
    if (required)
        checked(result, "configure native H.264 encoder");
}
} // namespace

struct MfD3d11Encoder::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> video_device;
    ComPtr<ID3D11VideoContext1> video_context;
    ComPtr<ID3D11VideoProcessorEnumerator> processor_types;
    ComPtr<ID3D11VideoProcessor> processor;
    unsigned source_width = 0, source_height = 0;
    bool shared = true;

    struct InputView {
        std::shared_ptr<capture::D3d11Texture> allocation;
        ComPtr<ID3D11VideoProcessorInputView> view;
    };

    std::vector<InputView> input_views;
    ComPtr<IMFDXGIDeviceManager> manager;
    ComPtr<IMFActivate> activation;
    ComPtr<IMFTransform> transform;
    ComPtr<ICodecAPI> codec;
    ComPtr<Events> listener;
    std::shared_ptr<EventQueue> events = std::make_shared<EventQueue>();
    RuntimeConfig config;
    std::string encoder_name;
    std::vector<std::uint8_t> sequence;
    DWORD input_id = 0, output_id = 0;
    unsigned need_input = 0;
    bool started = false, drained = false, submitted = false;
    bool media_started = false;
    std::int64_t last_packet_pts = INT64_MIN;
    std::int64_t last_keyframe_request = INT64_MIN;
    ComPtr<ID3D11Texture2D> upload_staging;

    struct Upload {
        std::shared_ptr<capture::D3d11Texture> allocation;
        std::weak_ptr<const capture::D3d11Frame> frame;
        ComPtr<ID3D11VideoProcessorOutputView> view;
    };

    std::vector<Upload> uploads;

    Upload& upload_slot() {
        for (auto& slot : uploads)
            if (slot.frame.expired())
                return slot;
        if (uploads.size() >= 16)
            throw std::runtime_error("Hardware GPU frame queue exhausted");
        auto allocation = capture::D3d11Texture::create(
            device.Get(), config.width, config.height, DXGI_FORMAT_NV12,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
        if (!allocation)
            throw std::runtime_error(allocation.error());
        uploads.push_back({*allocation, {}, {}});
        return uploads.back();
    }

    void configure_processor(unsigned width, unsigned height) {
        if (processor && source_width == width && source_height == height)
            return;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = content.OutputFrameRate = {static_cast<unsigned>(config.fps_num),
                                                            static_cast<unsigned>(config.fps_den)};
        content.InputWidth = width;
        content.InputHeight = height;
        content.OutputWidth = config.width;
        content.OutputHeight = config.height;
        content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        checked(video_device->CreateVideoProcessorEnumerator(&content, &processor_types),
                "create native video processor capabilities");
        UINT input = 0, output = 0;
        checked(processor_types->CheckVideoProcessorFormat(DXGI_FORMAT_R8G8B8A8_UNORM, &input),
                "query RGBA video processing");
        checked(processor_types->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &output),
                "query NV12 video processing");
        if (!(input & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) ||
            !(output & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))
            throw std::runtime_error("GPU does not support RGBA-to-NV12 video processing");
        checked(video_device->CreateVideoProcessor(processor_types.Get(), 0, &processor),
                "create GPU color converter");
        video_context->VideoProcessorSetStreamFrameFormat(processor.Get(), 0,
                                                          D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        video_context->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        video_context->VideoProcessorSetStreamColorSpace1(processor.Get(), 0,
                                                          DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        video_context->VideoProcessorSetOutputColorSpace1(
            processor.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        const RECT source{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        const RECT target{0, 0, static_cast<LONG>(config.width), static_cast<LONG>(config.height)};
        video_context->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &source);
        video_context->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &target);
        video_context->VideoProcessorSetOutputTargetRect(processor.Get(), TRUE, &target);
        source_width = width;
        source_height = height;
        input_views.clear();
        for (auto& upload : uploads)
            upload.view.Reset();
    }

    std::shared_ptr<const capture::D3d11Frame>
    convert(std::shared_ptr<const capture::D3d11Frame> input) {
        const auto& desc = input->allocation->description;
        if (desc.Format == DXGI_FORMAT_NV12)
            return input;
        if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
            throw std::runtime_error("Unsupported GPU encoder surface format");
        configure_processor(desc.Width, desc.Height);
        auto found = std::ranges::find_if(
            input_views, [&](const auto& view) { return view.allocation == input->allocation; });
        if (found == input_views.end()) {
            std::erase_if(input_views,
                          [](const auto& view) { return view.allocation.use_count() == 1; });
            if (input_views.size() >= 32)
                throw std::runtime_error("Too many retained GPU input surfaces");
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
            view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            InputView created;
            created.allocation = input->allocation;
            checked(video_device->CreateVideoProcessorInputView(input->allocation->texture.Get(),
                                                                processor_types.Get(), &view,
                                                                &created.view),
                    "view shared RGBA surface");
            input_views.push_back(std::move(created));
            found = std::prev(input_views.end());
        }
        auto& slot = upload_slot();
        if (!slot.view) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
            view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            checked(video_device->CreateVideoProcessorOutputView(
                        slot.allocation->texture.Get(), processor_types.Get(), &view, &slot.view),
                    "view NV12 encoder surface");
        }
        if (input->allocation->mutex->AcquireSync(1, 1000) != S_OK)
            throw std::runtime_error("Shared RGBA frame is not ready");
        if (slot.allocation->mutex->AcquireSync(0, 1000) != S_OK) {
            input->allocation->mutex->ReleaseSync(0);
            throw std::runtime_error("NV12 conversion surface is busy");
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = found->view.Get();
        const auto result =
            video_context->VideoProcessorBlt(processor.Get(), slot.view.Get(), 0, 1, &stream);
        input->allocation->mutex->ReleaseSync(0);
        slot.allocation->mutex->ReleaseSync(SUCCEEDED(result) ? 1 : 0);
        checked(result, "convert shared GPU frame to NV12");
        auto frame = std::make_shared<capture::D3d11Frame>();
        frame->allocation = slot.allocation;
        slot.frame = frame;
        return frame;
    }

    ~Impl() {
        {
            std::lock_guard lock(events->mutex);
            events->closed = true;
        }
        if (transform)
            (void)transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        if (activation)
            (void)activation->ShutdownObject();
        if (media_started)
            MFShutdown();
    }

    void read_header() {
        ComPtr<IMFMediaType> type;
        checked(transform->GetOutputCurrentType(output_id, &type), "query H.264 output type");
        UINT32 size = 0;
        if (SUCCEEDED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) && size) {
            if (size > 1048576)
                throw std::runtime_error("Oversized H.264 sequence header");
            sequence.resize(size);
            checked(type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, sequence.data(), size, nullptr),
                    "read H.264 sequence header");
        }
    }

    void output(const Output& publish, std::string& error) {
        MFT_OUTPUT_STREAM_INFO info{};
        checked(transform->GetOutputStreamInfo(output_id, &info), "query H.264 output buffer");
        ComPtr<IMFSample> supplied;
        if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
            checked(MFCreateSample(&supplied), "allocate H.264 output sample");
            ComPtr<IMFMediaBuffer> buffer;
            checked(MFCreateAlignedMemoryBuffer(std::max<DWORD>(info.cbSize, 4096),
                                                info.cbAlignment ? info.cbAlignment - 1 : 0,
                                                &buffer),
                    "allocate H.264 output");
            checked(supplied->AddBuffer(buffer.Get()), "attach H.264 output buffer");
        }
        MFT_OUTPUT_DATA_BUFFER result{};
        result.dwStreamID = output_id;
        result.pSample = supplied.Get();
        DWORD status = 0;
        const auto processed = transform->ProcessOutput(0, 1, &result, &status);
        if (result.pEvents)
            result.pEvents->Release();
        ComPtr<IMFSample> sample;
        if (result.pSample != supplied.Get())
            sample.Attach(result.pSample);
        else
            sample = supplied;
        if (processed == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> type;
            checked(transform->GetOutputAvailableType(output_id, 0, &type),
                    "renegotiate the encoder's output");
            checked(transform->SetOutputType(output_id, type.Get(), 0),
                    "confirm the encoder's output");
            read_header();
            // An asynchronous MFT signals the pending picture with another output event.
            return;
        }
        if (processed == MF_E_TRANSFORM_NEED_MORE_INPUT)
            return;
        checked(processed, "receive hardware H.264 packet");
        if (!sample)
            return;
        ComPtr<IMFMediaBuffer> buffer;
        checked(sample->ConvertToContiguousBuffer(&buffer), "read H.264 packet");
        LONGLONG pts = 0, duration = 0;
        checked(sample->GetSampleTime(&pts), "read H.264 packet timestamp");
        (void)sample->GetSampleDuration(&duration);
        if (pts <= last_packet_pts)
            throw std::runtime_error("Hardware encoder reordered low-latency timestamps");
        last_packet_pts = pts;
        UINT64 decode_time = 0;
        if (SUCCEEDED(sample->GetUINT64(MFSampleExtension_DecodeTimestamp, &decode_time)) &&
            decode_time != static_cast<UINT64>(pts))
            throw std::runtime_error("Hardware encoder reordered low-latency video");
        UINT32 key = 0;
        (void)sample->GetUINT32(MFSampleExtension_CleanPoint, &key);
        BYTE* pixels = nullptr;
        DWORD bytes = 0;
        checked(buffer->Lock(&pixels, nullptr, &bytes), "lock H.264 packet");
        bool written = false;
        try {
            // Intel HEVC carries VPS/SPS/PPS in its first Annex-B picture, not a type blob.
            if (sequence.empty() && key && config.force_tier == "hevc_mf" &&
                bytes <= 64 * 1048576) {
                constexpr std::uint8_t prefix[]{0, 0, 1};
                const auto* end = pixels + bytes;
                const auto start = [&](const std::uint8_t* from) {
                    const auto* at = std::search(from, end, prefix, prefix + 3);
                    return at != end && at > from && at[-1] == 0 ? at - 1 : at;
                };
                for (const auto* at = start(pixels); at != end;) {
                    const auto* nal = at + (at[2] == 1 ? 3 : 4);
                    const auto* next = start(nal);
                    if (next - nal >= 2 && (nal[0] >> 1) >= 32 && (nal[0] >> 1) <= 34) {
                        if (sequence.size() + static_cast<std::size_t>(next - at) > 1048576)
                            throw std::runtime_error("Oversized HEVC sequence header");
                        sequence.insert(sequence.end(), at, next);
                    }
                    at = next;
                }
            }
            written =
                bytes <= 64 * 1048576 &&
                publish({pixels, bytes}, pts * 100, duration * 100, key != 0, sequence, error);
        } catch (...) {
            buffer->Unlock();
            throw;
        }
        buffer->Unlock();
        if (!written)
            throw std::runtime_error(error.empty() ? "H.264 packet rejected" : error);
    }

    bool event(bool wait, const Output& publish, std::string& error) {
        Event value;
        {
            std::unique_lock lock(events->mutex);
            if (wait && !events->ready.wait_for(lock, std::chrono::seconds(5), [&] {
                    return !events->events.empty() || events->closed || FAILED(events->failure);
                }))
                throw std::runtime_error("Native H.264 encoder event timed out");
            checked(events->failure, "receive hardware encoder events");
            if (events->events.empty())
                return false;
            value = events->events.front();
            events->events.pop_front();
        }
        checked(value.status, "native H.264 encoder event");
        if (value.type == METransformNeedInput)
            ++need_input;
        else if (value.type == METransformHaveOutput)
            output(publish, error);
        else if (value.type == METransformDrainComplete)
            drained = true;
        return true;
    }

    void send(std::shared_ptr<const capture::D3d11Frame> frame, std::int64_t pts_ns, bool keyframe,
              const Output& publish, std::string& error) {
        if (!frame || !frame->allocation || !frame->allocation->texture)
            throw std::runtime_error("GPU frame is missing");
        ComPtr<ID3D11Device> owner;
        frame->allocation->texture->GetDevice(&owner);
        if (owner.Get() != device.Get())
            throw std::runtime_error("GPU frame belongs to another encoder device");
        frame = convert(std::move(frame));
        if (drained || !frame || !frame->allocation ||
            frame->allocation->description.Format != DXGI_FORMAT_NV12 ||
            frame->allocation->description.Width != config.width ||
            frame->allocation->description.Height != config.height)
            throw std::runtime_error("Invalid native NV12 encoder frame");
        while (!need_input)
            event(true, publish, error);
        auto done = Microsoft::WRL::Make<SampleDone>();
        const auto acquired = frame->allocation->mutex->AcquireSync(1, 1000);
        if (acquired != S_OK)
            throw std::runtime_error("Native NV12 GPU frame is not ready");
        done->owner = frame;
        ComPtr<IMFTrackedSample> tracked;
        checked(MFCreateTrackedSample(&tracked), "allocate tracked GPU sample");
        checked(tracked->SetAllocator(done.Get(), nullptr), "retain GPU frame lease");
        ComPtr<IMFSample> sample;
        checked(tracked.As(&sample), "get GPU sample");
        ComPtr<IMFMediaBuffer> buffer;
        checked(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D),
                                          frame->allocation->texture.Get(), 0, FALSE, &buffer),
                "wrap native NV12 surface");
        checked(sample->AddBuffer(buffer.Get()), "attach NV12 texture");
        checked(sample->SetSampleTime(pts_ns / 100), "timestamp native NV12 surface");
        checked(sample->SetSampleDuration(10000000ll * config.fps_den / config.fps_num),
                "set native NV12 duration");
        // Some hardware MFTs accept GOPSize yet never emit periodic IDRs. Explicit requests
        // bound fragmented-recording recovery and replay start latency on those drivers.
        keyframe =
            keyframe || last_keyframe_request == INT64_MIN ||
            (config.keyframe_interval_ms > 0 &&
             pts_ns - last_keyframe_request >= std::int64_t(config.keyframe_interval_ms) * 1000000);
        if (keyframe) {
            codec_value(codec.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1, true);
            last_keyframe_request = pts_ns;
        }
        checked(transform->ProcessInput(input_id, sample.Get(), 0), "submit native NV12 surface");
        --need_input;
        submitted = true;
        while (event(false, publish, error)) {
        }
    }
};

MfD3d11Encoder::MfD3d11Encoder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

MfD3d11Encoder::~MfD3d11Encoder() = default;

const std::string& MfD3d11Encoder::name() const {
    return impl_->encoder_name;
}

bool MfD3d11Encoder::shares_device() const {
    return impl_->shared;
}

std::span<const std::uint8_t> MfD3d11Encoder::header() const {
    return impl_->sequence;
}

std::unique_ptr<MfD3d11Encoder> MfD3d11Encoder::open(const RuntimeConfig& config,
                                                     std::string& error) {
    if ((!config.d3d11_device && config.device.empty()) || !config.custom_options.empty() || !config.width || !config.height ||
        config.width > 8192 || config.height > 8192 || config.width % 2 || config.height % 2 ||
        config.fps_num <= 0 || config.fps_den <= 0 || config.bitrate <= 0 ||
        config.bitrate > UINT32_MAX)
        return {};
    for (const auto& [name, value] : config.video_options)
        if ((name != "hw_encoding" || value != "1") && name != "rate_control")
            return {};
    if (config.video_options.contains("rate_control") &&
        config.video_options.at("rate_control") != "cbr" &&
        config.video_options.at("rate_control") != "pc_vbr")
        return {};
    ComPtr<IMFAttributes> attributes;
    IMFActivate** raw = nullptr;
    UINT32 count = 0;
    auto media = MFStartup(MF_VERSION);
    if (FAILED(media))
        return {};
    try {
        checked(MFCreateAttributes(&attributes, 1), "create hardware encoder enumeration");
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC adapter_desc{};
        ComPtr<ID3D11Device> device = config.d3d11_device;
        if (device) {
            checked(device.As(&dxgi), "query encoder GPU");
            checked(dxgi->GetAdapter(&adapter), "query encoder adapter");
            checked(adapter->GetDesc(&adapter_desc), "query encoder adapter identity");
        }
        bool shared = true;
        if (!config.device.empty()) {
            const auto cards = gpus();
            const auto card = std::ranges::find(cards, config.device, &Gpu::address);
            if (card == cards.end())
                throw std::runtime_error("this computer has no graphics card " + config.device);
            std::int64_t ours = 0;
            std::memcpy(&ours, &adapter_desc.AdapterLuid, sizeof(ours));
            if (!device || ours != card->luid) {
                shared = false;
                std::memcpy(&adapter_desc.AdapterLuid, &card->luid, sizeof(card->luid));
                ComPtr<IDXGIFactory4> factory;
                checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "list graphics cards");
                adapter.Reset();
                checked(factory->EnumAdapterByLuid(adapter_desc.AdapterLuid, IID_PPV_ARGS(&adapter)),
                        "find the graphics card");
                ComPtr<ID3D11DeviceContext> immediate;
                device.Reset();
                checked(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                          D3D11_CREATE_DEVICE_VIDEO_SUPPORT |
                                              D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                          nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                                          &immediate),
                        "open the graphics card");
                ComPtr<ID3D11Multithread> threads;
                checked(immediate.As(&threads), "share the graphics card between threads");
                threads->SetMultithreadProtected(TRUE);
            }
        }
        const bool hevc = config.force_tier == "hevc_mf";
        const GUID format = hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;
        UINT64 luid = 0;
        std::memcpy(&luid, &adapter_desc.AdapterLuid, sizeof(luid));
        checked(attributes->SetUINT64(MFT_ENUM_ADAPTER_LUID, luid), "select encoder adapter");
        MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, MFVideoFormat_NV12};
        MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, format};
        checked(MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER,
                         MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &input, &output,
                         attributes.Get(), &raw, &count),
                "enumerate native GPU encoders");
        std::vector<ComPtr<IMFActivate>> encoders;
        for (UINT32 i = 0; i < count; ++i) {
            ComPtr<IMFActivate> encoder;
            encoder.Attach(raw[i]);
            raw[i] = nullptr;
            encoders.push_back(std::move(encoder));
        }
        CoTaskMemFree(raw);
        raw = nullptr;
        if (encoders.empty())
            error = "this graphics card has no such encoder";
        for (const auto& activation : encoders)
            try {
                auto impl = std::make_unique<Impl>();
                impl->config = config;
                impl->device = device;
                impl->shared = shared;
                impl->device->GetImmediateContext(&impl->context);
                checked(impl->device.As(&impl->video_device), "open GPU video processing device");
                checked(impl->context.As(&impl->video_context),
                        "open GPU video processing context");
                // Frames from another card arrive as NV12 already.
                if (shared)
                    impl->configure_processor(config.source_width, config.source_height);
                impl->activation = activation;
                checked(activation->ActivateObject(IID_PPV_ARGS(&impl->transform)),
                        "activate GPU encoder");
                ComPtr<IMFAttributes> attrs;
                checked(impl->transform->GetAttributes(&attrs), "query GPU encoder attributes");
                UINT32 aware = 0, async = 0;
                (void)attrs->GetUINT32(MF_SA_D3D11_AWARE, &aware);
                (void)attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async);
                if (!aware || !async)
                    throw std::runtime_error("Encoder lacks asynchronous D3D11 input");
                checked(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE), "unlock GPU encoder");
                (void)attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
                UINT token = 0;
                checked(MFCreateDXGIDeviceManager(&token, &impl->manager),
                        "create encoder GPU manager");
                checked(impl->manager->ResetDevice(impl->device.Get(), token),
                        "set encoder GPU device");
                checked(impl->transform->ProcessMessage(
                            MFT_MESSAGE_SET_D3D_MANAGER,
                            reinterpret_cast<ULONG_PTR>(impl->manager.Get())),
                        "share encoder GPU device");
                const auto ids =
                    impl->transform->GetStreamIDs(1, &impl->input_id, 1, &impl->output_id);
                if (ids != E_NOTIMPL)
                    checked(ids, "query hardware encoder streams");
                checked(impl->transform.As(&impl->codec), "configure H.264 codec API");
                VARIANT latency{};
                latency.vt = VT_BOOL;
                latency.boolVal = VARIANT_TRUE;
                (void)impl->codec->SetValue(&CODECAPI_AVEncCommonLowLatency, &latency);
                (void)impl->codec->SetValue(&CODECAPI_AVLowLatencyMode, &latency);
                ComPtr<IMFMediaType> type;
                checked(MFCreateMediaType(&type), "create H.264 type");
                checked(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "set H.264 media type");
                checked(type->SetGUID(MF_MT_SUBTYPE, format), "set video format");
                checked(
                    MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, config.width, config.height),
                    "set H.264 size");
                checked(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, config.fps_num,
                                            config.fps_den),
                        "set H.264 rate");
                checked(MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1),
                        "set H.264 aspect");
                checked(type->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(config.bitrate)),
                        "set H.264 bitrate");
                checked(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive),
                        "set progressive video");
                checked(type->SetUINT32(MF_MT_MPEG2_PROFILE,
                                        hevc ? static_cast<UINT32>(eAVEncH265VProfile_Main_420_8)
                                             : static_cast<UINT32>(eAVEncH264VProfile_High)),
                        "set video profile");
                checked(type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709),
                        "set H.264 matrix");
                checked(type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235),
                        "set H.264 range");
                checked(type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709),
                        "set H.264 primaries");
                checked(type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709),
                        "set H.264 transfer");
                checked(impl->transform->SetOutputType(impl->output_id, type.Get(), 0),
                        "negotiate H.264 output");
                // A copy: Intel's encoder keeps the output type it was given, not what it said.
                ComPtr<IMFMediaType> picture;
                checked(MFCreateMediaType(&picture), "create NV12 type");
                checked(type->CopyAllItems(picture.Get()), "copy the video type");
                checked(picture->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12),
                        "set native NV12 format");
                checked(impl->transform->SetInputType(impl->input_id, picture.Get(), 0),
                        "negotiate NV12 input");
                codec_value(impl->codec.Get(), CODECAPI_AVEncCommonRateControlMode,
                            config.video_options.contains("rate_control") &&
                                    config.video_options.at("rate_control") == "pc_vbr"
                                ? eAVEncCommonRateControlMode_PeakConstrainedVBR
                                : eAVEncCommonRateControlMode_CBR,
                            true);
                codec_value(impl->codec.Get(), CODECAPI_AVEncCommonMeanBitRate,
                            static_cast<ULONG>(config.bitrate), true);

                codec_value(impl->codec.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
                impl->read_header();
                wchar_t* name = nullptr;
                UINT32 name_size = 0;
                if (SUCCEEDED(activation->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name,
                                                             &name_size))) {
                    const int bytes =
                        WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(name_size), nullptr,
                                            0, nullptr, nullptr);
                    impl->encoder_name.resize(bytes);
                    WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(name_size),
                                        impl->encoder_name.data(), bytes, nullptr, nullptr);
                    CoTaskMemFree(name);
                }
                impl->listener = Microsoft::WRL::Make<Events>();
                checked(impl->transform.As(&impl->listener->source), "open encoder event source");
                impl->listener->queue = impl->events;
                checked(impl->listener->source->BeginGetEvent(impl->listener.Get(), nullptr),
                        "receive encoder events");
                checked(impl->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0),
                        "begin GPU encoding");
                checked(impl->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0),
                        "start GPU encoder stream");
                impl->started = true;
                impl->media_started =
                    true; // Transfer the MFStartup reference to the chosen encoder.
                return std::unique_ptr<MfD3d11Encoder>(new MfD3d11Encoder(std::move(impl)));
            } catch (const std::exception& e) {
                error = e.what();
                lc::info("Native GPU encoder candidate rejected: {}", error);
            }
    } catch (const std::exception& e) {
        error = e.what();
    }
    if (raw) {
        for (UINT32 i = 0; i < count; ++i)
            if (raw[i])
                raw[i]->Release();
        CoTaskMemFree(raw);
    }
    MFShutdown();
    return {};
}

bool MfD3d11Encoder::frame(std::shared_ptr<const capture::D3d11Frame> frame, std::int64_t pts_ns,
                           bool keyframe, const Output& publish, std::string& error) {
    try {
        impl_->send(std::move(frame), pts_ns, keyframe, publish, error);
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

bool MfD3d11Encoder::host_frame(const std::uint8_t* y, int y_stride, const std::uint8_t* uv,
                                int uv_stride, std::int64_t pts_ns, bool keyframe,
                                const Output& publish, std::string& error) {
    try {
        if (!y || !uv || y_stride < static_cast<int>(impl_->config.width) ||
            uv_stride < static_cast<int>(impl_->config.width))
            throw std::runtime_error("Invalid host NV12 input");
        auto* unused = &impl_->upload_slot();
        if (!impl_->upload_staging) {
            auto desc = unused->allocation->description;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = desc.MiscFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            checked(impl_->device->CreateTexture2D(&desc, nullptr, &impl_->upload_staging),
                    "create host NV12 upload");
        }
        if (unused->allocation->mutex->AcquireSync(0, 1000) != S_OK)
            throw std::runtime_error("Host upload surface is busy");
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const auto result =
            impl_->context->Map(impl_->upload_staging.Get(), 0, D3D11_MAP_WRITE, 0, &mapped);
        if (FAILED(result))
            unused->allocation->mutex->ReleaseSync(0);
        checked(result, "map host NV12 upload");
        auto* out = static_cast<std::uint8_t*>(mapped.pData);
        for (unsigned row = 0; row < impl_->config.height; ++row)
            std::memcpy(out + std::size_t(row) * mapped.RowPitch, y + std::size_t(row) * y_stride,
                        impl_->config.width);
        out += std::size_t(mapped.RowPitch) * impl_->config.height;
        for (unsigned row = 0; row < impl_->config.height / 2; ++row)
            std::memcpy(out + std::size_t(row) * mapped.RowPitch, uv + std::size_t(row) * uv_stride,
                        impl_->config.width);
        impl_->context->Unmap(impl_->upload_staging.Get(), 0);
        impl_->context->CopyResource(unused->allocation->texture.Get(),
                                     impl_->upload_staging.Get());
        checked(unused->allocation->mutex->ReleaseSync(1), "publish host NV12 upload");
        auto frame = std::make_shared<capture::D3d11Frame>();
        frame->allocation = unused->allocation;
        unused->frame = frame;
        impl_->send(std::move(frame), pts_ns, keyframe, publish, error);
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

bool MfD3d11Encoder::finish(const Output& publish, std::string& error) {
    try {
        if (!impl_->submitted || impl_->drained)
            return true;
        checked(impl_->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, impl_->input_id),
                "end GPU input");
        checked(impl_->transform->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0),
                "drain GPU encoder");
        while (!impl_->drained)
            impl_->event(true, publish, error);
        while (impl_->event(false, publish, error)) {
        }
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
} // namespace munkicast::encode
