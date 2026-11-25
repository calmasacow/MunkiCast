// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcapture/audio.hpp"

// clang-format off
#include <windows.h>
// clang-format on

#include <algorithm>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <deque>
#include <dshow.h>
#include <format>
#include <future>
#include <mmdeviceapi.h>
#include <mutex>
#include <thread>
#include <wrl.h>

using Microsoft::WRL::ComPtr;

namespace munkicast::capture {
namespace {
// These published DirectShow COM interfaces remain in qedit.dll; current Windows SDKs
// no longer ship qedit.h. Keep their ABI declarations here, without a replacement SDK header.
MIDL_INTERFACE("0579154A-2B53-4994-B0D0-E773148EFF85") SampleCallback : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) = 0;
    virtual HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE*, long) = 0;
};

MIDL_INTERFACE("6B652FFF-11FE-4fce-92AD-0266B5D7C78F") SampleGrabber : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetOneShot(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMediaType(const AM_MEDIA_TYPE*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConnectedMediaType(AM_MEDIA_TYPE*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBufferSamples(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentBuffer(long*, long*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSample(IMediaSample**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCallback(SampleCallback*, long) = 0;
};

const CLSID null_renderer{
    0xC1F400A4, 0x3F08, 0x11d3, {0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E, 0x37}};
const CLSID sample_grabber{
    0xC1F400A0, 0x3F08, 0x11d3, {0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E, 0x37}};

void checked(HRESULT result, const char* action) {
    if (FAILED(result))
        throw std::runtime_error(
            std::format("{}: HRESULT {:08x}", action, static_cast<unsigned long>(result)));
}

struct Com {
    Com() { checked(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "initialize audio COM"); }

    ~Com() { CoUninitialize(); }
};

WAVEFORMATEX format() {
    return {WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 48000 * 8, 8, 32, 0};
}

class AudioCallback final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, SampleCallback> {
  public:
    AudioCapture::Callback callback;

    HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE* data, long length) override {
        try {
            if (!data || length < 0 || length % 4)
                return E_INVALIDARG;
            std::vector<float> pcm(static_cast<std::size_t>(length) / 2);
            for (std::size_t i = 0; i < pcm.size(); ++i)
                pcm[i] = reinterpret_cast<const short*>(data)[i] / 32768.0f;
            callback(pcm);
            return S_OK;
        } catch (...) {
            return E_FAIL;
        }
    }
};

void capture_directshow(const std::string& identity, const AudioCapture::Callback& callback,
                        std::stop_token stop, std::promise<void>& opened) {
    ComPtr<ICreateDevEnum> enumerator;
    checked(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(&enumerator)),
            "enumerate DirectShow audio");
    ComPtr<IEnumMoniker> devices;
    if (enumerator->CreateClassEnumerator(CLSID_AudioInputDeviceCategory, &devices, 0) != S_OK)
        throw std::runtime_error("No DirectShow audio inputs");
    ComPtr<IBaseFilter> source;
    ComPtr<IMoniker> moniker;
    while (devices->Next(1, &moniker, nullptr) == S_OK) {
        ComPtr<IPropertyBag> properties;
        checked(moniker->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&properties)),
                "read DirectShow audio identity");
        VARIANT path{};
        if (SUCCEEDED(properties->Read(L"DevicePath", &path, nullptr))) {
            const auto size =
                WideCharToMultiByte(CP_UTF8, 0, path.bstrVal, -1, nullptr, 0, nullptr, nullptr);
            std::string value(static_cast<std::size_t>(size), '\0');
            WideCharToMultiByte(CP_UTF8, 0, path.bstrVal, -1, value.data(), size, nullptr, nullptr);
            VariantClear(&path);
            if (size > 0)
                value.pop_back();
            if (value == identity) {
                checked(moniker->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&source)),
                        "open selected capture-card audio");
                break;
            }
        }
        moniker.Reset();
    }
    if (!source)
        throw std::runtime_error("Selected DirectShow audio input is disconnected");
    ComPtr<IGraphBuilder> graph;
    ComPtr<ICaptureGraphBuilder2> builder;
    checked(
        CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&graph)),
        "create audio capture graph");
    checked(CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(&builder)),
            "create audio capture builder");
    checked(builder->SetFiltergraph(graph.Get()), "attach capture graph");
    checked(graph->AddFilter(source.Get(), L"Selected audio input"), "add audio input");
    ComPtr<IBaseFilter> filter, sink;
    checked(CoCreateInstance(sample_grabber, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&filter)),
            "create audio sample receiver");
    checked(CoCreateInstance(null_renderer, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sink)),
            "create silent capture sink");
    checked(graph->AddFilter(filter.Get(), L"PCM capture"), "add PCM receiver");
    checked(graph->AddFilter(sink.Get(), L"No local playback"), "add silent capture sink");
    ComPtr<SampleGrabber> grabber;
    checked(filter.As(&grabber), "get audio sample receiver");
    WAVEFORMATEX wave{WAVE_FORMAT_PCM, 2, 48000, 48000 * 4, 4, 16, 0};
    AM_MEDIA_TYPE type{};
    type.majortype = MEDIATYPE_Audio;
    type.subtype = MEDIASUBTYPE_PCM;
    type.formattype = FORMAT_WaveFormatEx;
    type.cbFormat = sizeof(wave);
    type.pbFormat = reinterpret_cast<BYTE*>(&wave);
    checked(grabber->SetMediaType(&type), "request capture-card PCM");
    checked(builder->RenderStream(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Audio, source.Get(),
                                  filter.Get(), sink.Get()),
            "connect capture-card audio");
    AM_MEDIA_TYPE actual{};
    checked(grabber->GetConnectedMediaType(&actual), "query negotiated audio");
    const auto* negotiated = reinterpret_cast<const WAVEFORMATEX*>(actual.pbFormat);
    const bool supported = actual.formattype == FORMAT_WaveFormatEx &&
                           actual.cbFormat >= sizeof(WAVEFORMATEX) && negotiated &&
                           negotiated->wFormatTag == WAVE_FORMAT_PCM &&
                           negotiated->nSamplesPerSec == 48000 && negotiated->nChannels == 2 &&
                           negotiated->wBitsPerSample == 16;
    CoTaskMemFree(actual.pbFormat);
    if (actual.pUnk)
        actual.pUnk->Release();
    // ponytail: DirectShow requires 48 kHz stereo PCM16; resample other pin formats later.
    if (!supported)
        throw std::runtime_error("DirectShow input must deliver 48 kHz stereo PCM16");
    auto receiver = Microsoft::WRL::Make<AudioCallback>();
    receiver->callback = callback;
    checked(grabber->SetCallback(receiver.Get(), 1), "attach audio callback");
    ComPtr<IMediaControl> control;
    checked(graph.As(&control), "control audio capture graph");
    checked(control->Run(), "start capture-card audio");
    opened.set_value();
    while (!stop.stop_requested())
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    control->Stop();
    grabber->SetCallback(nullptr, 1);
}

ComPtr<IAudioClient> endpoint(const std::string& identity, bool output) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    checked(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                             IID_PPV_ARGS(&enumerator)),
            "enumerate audio endpoints");
    ComPtr<IMMDevice> device;
    if (identity.empty() || identity == "default") {
        checked(enumerator->GetDefaultAudioEndpoint(output ? eRender : eCapture, eConsole, &device),
                "open default audio endpoint");
    } else {
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, identity.data(),
                                               static_cast<int>(identity.size()), nullptr, 0);
        if (!length || identity.find('\0') != std::string::npos)
            throw std::runtime_error("Invalid audio endpoint identity");
        std::wstring wide(length, L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, identity.data(),
                            static_cast<int>(identity.size()), wide.data(), length);
        checked(enumerator->GetDevice(wide.c_str(), &device),
                "open selected audio endpoint (no fallback)");
    }
    ComPtr<IAudioClient> client;
    checked(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client),
            "activate audio endpoint");
    return client;
}

class Activation final : public Microsoft::WRL::RuntimeClass<
                             Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                             IActivateAudioInterfaceCompletionHandler, Microsoft::WRL::FtmBase> {
  public:
    std::promise<ComPtr<IAudioClient>> ready;

    HRESULT STDMETHODCALLTYPE
    ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        try {
            HRESULT result = E_FAIL;
            ComPtr<IUnknown> object;
            checked(operation->GetActivateResult(&result, &object),
                    "complete process audio activation");
            checked(result, "activate process loopback (Windows build 20348+ required)");
            ComPtr<IAudioClient> client;
            checked(object.As(&client), "get process audio client");
            ready.set_value(std::move(client));
        } catch (...) {
            ready.set_exception(std::current_exception());
        }
        return S_OK;
    }
};

ComPtr<IAudioClient> process_endpoint(const std::string& identity) {
    DWORD pid = 0;
    const auto parsed = std::from_chars(identity.data(), identity.data() + identity.size(), pid);
    if (parsed.ec != std::errc{} || parsed.ptr != identity.data() + identity.size() || !pid)
        throw std::runtime_error("Invalid process audio identity");
    AUDIOCLIENT_ACTIVATION_PARAMS parameters{};
    parameters.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    parameters.ProcessLoopbackParams.TargetProcessId = pid;
    parameters.ProcessLoopbackParams.ProcessLoopbackMode =
        PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT value{};
    value.vt = VT_BLOB;
    value.blob.cbSize = sizeof(parameters);
    value.blob.pBlobData = reinterpret_cast<BYTE*>(&parameters);
    auto completion = Microsoft::WRL::Make<Activation>();
    auto ready = completion->ready.get_future();
    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    checked(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
                                        __uuidof(IAudioClient), &value, completion.Get(),
                                        &operation),
            "request process audio");
    if (ready.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
        throw std::runtime_error("Process audio activation timed out");
    return ready.get();
}
} // namespace

struct AudioCapture::State {
    std::jthread thread;
};

AudioCapture::AudioCapture(std::unique_ptr<State> state) : state_(std::move(state)) {}

AudioCapture::~AudioCapture() = default;

std::unique_ptr<AudioCapture> AudioCapture::open(const std::string& device, bool output,
                                                 Callback callback, std::string& error,
                                                 bool exact_device) {
    error.clear();
    if (device == "none" || (exact_device && (device.empty() || device == "default"))) {
        error = "Select an explicit audio endpoint";
        return {};
    }
    auto state = std::make_unique<State>();
    std::promise<void> opened;
    auto ready = opened.get_future();
    state->thread = std::jthread([device, output, callback = std::move(callback),
                                  opened = std::move(opened)](std::stop_token stop) mutable {
        bool started = false;
        try {
            Com com;
            if (device.starts_with("dshow:")) {
                capture_directshow(device.substr(6), callback, stop, opened);
                return;
            }
            auto client = device.starts_with("process:") ? process_endpoint(device.substr(8))
                                                         : endpoint(device, output);
            auto wave = format();
            checked(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                       AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                           AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY |
                                           (output ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0),
                                       1000000, 0, &wave, nullptr),
                    "negotiate 48 kHz stereo capture");
            ComPtr<IAudioCaptureClient> capture;
            checked(client->GetService(IID_PPV_ARGS(&capture)), "open audio capture service");
            checked(client->Start(), "start audio capture");
            started = true;
            opened.set_value();
            while (!stop.stop_requested()) {
                UINT32 packet = 0;
                checked(capture->GetNextPacketSize(&packet), "poll audio capture");
                while (packet && !stop.stop_requested()) {
                    BYTE* bytes = nullptr;
                    UINT32 frames = 0;
                    DWORD flags = 0;
                    checked(capture->GetBuffer(&bytes, &frames, &flags, nullptr, nullptr),
                            "read audio capture");
                    std::vector<float> samples(static_cast<std::size_t>(frames) * 2, 0);
                    if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && bytes)
                        std::copy_n(reinterpret_cast<const float*>(bytes), samples.size(),
                                    samples.begin());
                    checked(capture->ReleaseBuffer(frames), "release audio capture");
                    for (auto& sample : samples)
                        if (!std::isfinite(sample))
                            sample = 0;
                    callback(samples);
                    checked(capture->GetNextPacketSize(&packet), "poll audio capture");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            client->Stop();
        } catch (const std::exception& failure) {
            if (!started)
                opened.set_exception(std::current_exception());
            else {
                std::fprintf(stderr, "audio capture: %s\n", failure.what());
                callback({});
            }
        }
    });
    try {
        ready.get();
    } catch (const std::exception& failure) {
        error = failure.what();
        return {};
    }
    return std::unique_ptr<AudioCapture>(new AudioCapture(std::move(state)));
}

struct AudioMonitor::State {
    std::mutex mu;
    std::deque<float> pending;
    std::jthread thread;
};

AudioMonitor::AudioMonitor(std::unique_ptr<State> state) : state_(std::move(state)) {}

AudioMonitor::~AudioMonitor() = default;

std::unique_ptr<AudioMonitor> AudioMonitor::open(std::string& error, const std::string& device) {
    error.clear();
    auto state = std::make_unique<State>();
    auto* queue = state.get();
    std::promise<void> opened;
    auto ready = opened.get_future();
    state->thread =
        std::jthread([queue, device, opened = std::move(opened)](std::stop_token stop) mutable {
            bool started = false;
            try {
                Com com;
                auto client = endpoint(device, true);
                auto wave = format();
                checked(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                           AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                               AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                           1000000, 0, &wave, nullptr),
                        "negotiate audio monitor");
                UINT32 capacity = 0;
                checked(client->GetBufferSize(&capacity), "query audio monitor buffer");
                ComPtr<IAudioRenderClient> render;
                checked(client->GetService(IID_PPV_ARGS(&render)), "open audio monitor service");
                checked(client->Start(), "start audio monitor");
                started = true;
                opened.set_value();
                while (!stop.stop_requested()) {
                    UINT32 padding = 0;
                    checked(client->GetCurrentPadding(&padding), "poll audio monitor");
                    const auto count = capacity - padding;
                    if (count) {
                        BYTE* buffer = nullptr;
                        checked(render->GetBuffer(count, &buffer), "map audio monitor");
                        auto* samples = reinterpret_cast<float*>(buffer);
                        std::lock_guard lock(queue->mu);
                        for (std::size_t i = 0; i < static_cast<std::size_t>(count) * 2; ++i) {
                            samples[i] = queue->pending.empty()
                                             ? 0
                                             : std::clamp(queue->pending.front(), -1.0f, 1.0f);
                            if (!queue->pending.empty())
                                queue->pending.pop_front();
                        }
                        checked(render->ReleaseBuffer(count, 0), "write audio monitor");
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                client->Stop();
            } catch (const std::exception& failure) {
                if (!started)
                    opened.set_exception(std::current_exception());
                else
                    std::fprintf(stderr, "audio monitor: %s\n", failure.what());
            }
        });
    try {
        ready.get();
    } catch (const std::exception& failure) {
        error = failure.what();
        return {};
    }
    return std::unique_ptr<AudioMonitor>(new AudioMonitor(std::move(state)));
}

void AudioMonitor::write(std::span<const float> samples) {
    std::lock_guard lock(state_->mu);
    for (const auto sample : samples)
        state_->pending.push_back(std::isfinite(sample) ? sample : 0);
    while (state_->pending.size() > 9600)
        state_->pending.pop_front();
}
} // namespace munkicast::capture
