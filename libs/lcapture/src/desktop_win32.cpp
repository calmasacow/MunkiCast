// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcapture/desktop_win32.hpp"

#include <cstring>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <filesystem>
#include <format>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

namespace munkicast::capture {
struct DesktopCapture::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIOutputDuplication> duplication;
    ComPtr<ID3D11Texture2D> staging;
    std::shared_ptr<const VideoFrame> latest;
};

DesktopCapture::DesktopCapture(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

DesktopCapture::~DesktopCapture() = default;

std::expected<std::unique_ptr<DesktopCapture>, std::string>
DesktopCapture::open(const std::string& output_name) {
    if (output_name.empty())
        return std::unexpected("Choose a screen before starting capture");
    ComPtr<IDXGIFactory1> factory;
    auto result = ::CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(result))
        return std::unexpected(std::format("DXGI factory: HRESULT {:08x}", result));
    for (UINT adapter_index = 0;; ++adapter_index) {
        ComPtr<IDXGIAdapter1> adapter;
        result = factory->EnumAdapters1(adapter_index, &adapter);
        if (result == DXGI_ERROR_NOT_FOUND)
            break;
        if (FAILED(result))
            return std::unexpected("Cannot enumerate display adapters");
        for (UINT index = 0;; ++index) {
            ComPtr<IDXGIOutput> output;
            result = adapter->EnumOutputs(index, &output);
            if (result == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(result))
                return std::unexpected("Cannot enumerate adapter displays");
            DXGI_OUTPUT_DESC description{};
            if (FAILED(output->GetDesc(&description)) ||
                std::filesystem::path(description.DeviceName).string() != output_name)
                continue;
            if (description.Rotation != DXGI_MODE_ROTATION_IDENTITY)
                return std::unexpected("Rotated displays are unavailable in the Windows MVP");
            ComPtr<IDXGIOutput6> hdr;
            DXGI_OUTPUT_DESC1 mode{};
            if (FAILED(output.As(&hdr)) || FAILED(hdr->GetDesc1(&mode)))
                return std::unexpected("Cannot verify SDR display mode");
            if (mode.ColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
                return std::unexpected("Choose an SDR display; HDR capture is unavailable");
            auto impl = std::make_unique<Impl>();
            result = ::D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                         D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                         D3D11_SDK_VERSION, &impl->device, nullptr, &impl->context);
            if (FAILED(result))
                return std::unexpected(std::format("D3D11 device: HRESULT {:08x}", result));
            ComPtr<IDXGIOutput1> capture;
            result = output.As(&capture);
            if (SUCCEEDED(result))
                result = capture->DuplicateOutput(impl->device.Get(), &impl->duplication);
            if (FAILED(result))
                return std::unexpected(std::format("Desktop Duplication: HRESULT {:08x}", result));
            return std::unique_ptr<DesktopCapture>(new DesktopCapture(std::move(impl)));
        }
    }
    return std::unexpected("The selected display is disconnected");
}

std::shared_ptr<const VideoFrame> DesktopCapture::frame(std::string& error) {
    error.clear();
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    auto result = impl_->duplication->AcquireNextFrame(0, &info, &resource);
    if (result == DXGI_ERROR_WAIT_TIMEOUT)
        return impl_->latest;
    if (FAILED(result)) {
        error = std::format("Capture stopped: HRESULT {:08x}; reopen the source to retry", result);
        impl_->latest.reset();
        return {};
    }

    struct Release {
        IDXGIOutputDuplication* value;

        ~Release() { value->ReleaseFrame(); }
    } release{impl_->duplication.Get()};

    ComPtr<ID3D11Texture2D> texture;
    result = resource.As(&texture);
    if (FAILED(result)) {
        error = "Captured resource is not a texture";
        return {};
    }
    D3D11_TEXTURE2D_DESC size{};
    texture->GetDesc(&size);
    if (size.Width == 0 || size.Height == 0 || size.Width > 8192 || size.Height > 8192 ||
        std::uint64_t{size.Width} * size.Height * 4 > 128ull * 1024 * 1024 ||
        size.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        error = "Unsupported capture dimensions or pixel format";
        return {};
    }
    if (impl_->staging) {
        D3D11_TEXTURE2D_DESC old{};
        impl_->staging->GetDesc(&old);
        if (old.Width != size.Width || old.Height != size.Height)
            impl_->staging.Reset();
    }
    if (!impl_->staging) {
        size.Usage = D3D11_USAGE_STAGING;
        size.BindFlags = 0;
        size.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        size.MiscFlags = 0;
        result = impl_->device->CreateTexture2D(&size, nullptr, &impl_->staging);
        if (FAILED(result)) {
            error = "Cannot allocate capture readback";
            return {};
        }
    }
    impl_->context->CopyResource(impl_->staging.Get(), texture.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    result = impl_->context->Map(impl_->staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(result)) {
        error = "Cannot read captured texture";
        return {};
    }

    struct Unmap {
        ID3D11DeviceContext* context;
        ID3D11Texture2D* texture;

        ~Unmap() { context->Unmap(texture, 0); }
    } unmap{impl_->context.Get(), impl_->staging.Get()};

    auto frame = std::make_shared<VideoFrame>();
    frame->width = static_cast<int>(size.Width);
    frame->height = static_cast<int>(size.Height);
    frame->pixels.resize(static_cast<std::size_t>(size.Width) * size.Height * 4);
    for (UINT y = 0; y < size.Height; ++y)
        std::memcpy(frame->pixels.data() + static_cast<std::size_t>(y) * size.Width * 4,
                    static_cast<const std::byte*>(mapped.pData) +
                        static_cast<std::size_t>(y) * mapped.RowPitch,
                    static_cast<std::size_t>(size.Width) * 4);
    frame->captured_at = std::chrono::steady_clock::now();
    impl_->latest = frame;
    return frame;
}
} // namespace munkicast::capture
