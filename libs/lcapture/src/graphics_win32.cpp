// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcapture/graphics_win32.hpp"
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;

namespace munkicast::capture {
struct GraphicsCapture::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    Direct3D11::IDirect3DDevice runtime{nullptr};
    GraphicsCaptureItem item{nullptr};
    Direct3D11CaptureFramePool pool{nullptr};
    GraphicsCaptureSession session{nullptr};
    winrt::Windows::Graphics::SizeInt32 size{};
    HWND window = nullptr;
    DWORD pid = 0;

    struct Slot {
        std::shared_ptr<D3d11Texture> allocation;
        std::weak_ptr<const D3d11Frame> lease;
    };

    std::vector<Slot> slots;
    std::shared_ptr<const D3d11Frame> latest;

    ~Impl() {
        try {
            if (session)
                session.Close();
        } catch (...) {
        }
        try {
            if (pool)
                pool.Close();
        } catch (...) {
        }
    }
};

GraphicsCapture::GraphicsCapture(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

GraphicsCapture::~GraphicsCapture() = default;

std::expected<std::unique_ptr<GraphicsCapture>, std::string>
GraphicsCapture::open(ID3D11Device* device, const std::string& identity, bool window, bool cursor) {
    try {
        if (!device || !GraphicsCaptureSession::IsSupported())
            return std::unexpected("Native GPU capture is unavailable");
        auto impl = std::make_unique<Impl>();
        impl->device = device;
        device->GetImmediateContext(&impl->context);
        HMONITOR monitor = nullptr;
        if (window) {
            const auto colon = identity.find(':');
            std::uintptr_t handle = 0;
            DWORD pid = 0;
            if (colon == std::string::npos)
                return std::unexpected("Invalid window identity");
            const auto a = std::from_chars(identity.data(), identity.data() + colon, handle);
            const auto b = std::from_chars(identity.data() + colon + 1,
                                           identity.data() + identity.size(), pid);
            impl->window = reinterpret_cast<HWND>(handle);
            impl->pid = pid;
            DWORD owner = 0;
            GetWindowThreadProcessId(impl->window, &owner);
            if (a.ec != std::errc{} || a.ptr != identity.data() + colon || b.ec != std::errc{} ||
                b.ptr != identity.data() + identity.size() || !pid || owner != pid ||
                !IsWindow(impl->window))
                return std::unexpected("Selected window closed; choose it again");
            monitor = MonitorFromWindow(impl->window, MONITOR_DEFAULTTONEAREST);
        }
        ComPtr<IDXGIFactory1> factory;
        winrt::check_hresult(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
        bool sdr = false;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            const auto enumerated = factory->EnumAdapters1(i, &adapter);
            if (enumerated == DXGI_ERROR_NOT_FOUND)
                break;
            winrt::check_hresult(enumerated);
            for (UINT j = 0;; ++j) {
                ComPtr<IDXGIOutput> output;
                const auto found = adapter->EnumOutputs(j, &output);
                if (found == DXGI_ERROR_NOT_FOUND)
                    break;
                winrt::check_hresult(found);
                DXGI_OUTPUT_DESC desc{};
                winrt::check_hresult(output->GetDesc(&desc));
                if (window ? desc.Monitor != monitor
                           : std::filesystem::path(desc.DeviceName).string() != identity)
                    continue;
                ComPtr<IDXGIOutput6> output6;
                DXGI_OUTPUT_DESC1 mode{};
                winrt::check_hresult(output.As(&output6));
                winrt::check_hresult(output6->GetDesc1(&mode));
                sdr = mode.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
                monitor = desc.Monitor;
            }
        }
        if (!monitor || !sdr)
            return std::unexpected("Native capture requires an SDR display");
        const auto factory_item =
            winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        if (window)
            winrt::check_hresult(factory_item->CreateForWindow(
                impl->window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(impl->item)));
        else
            winrt::check_hresult(factory_item->CreateForMonitor(
                monitor, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(impl->item)));
        ComPtr<IDXGIDevice> dxgi;
        winrt::check_hresult(device->QueryInterface(IID_PPV_ARGS(&dxgi)));
        winrt::com_ptr<IInspectable> runtime;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), runtime.put()));
        impl->runtime = runtime.as<Direct3D11::IDirect3DDevice>();
        impl->size = impl->item.Size();
        impl->pool = Direct3D11CaptureFramePool::CreateFreeThreaded(
            impl->runtime, DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, impl->size);
        impl->session = impl->pool.CreateCaptureSession(impl->item);
        impl->session.IsCursorCaptureEnabled(cursor);
        impl->session.StartCapture();
        return std::unique_ptr<GraphicsCapture>(new GraphicsCapture(std::move(impl)));
    } catch (const winrt::hresult_error& e) {
        return std::unexpected(winrt::to_string(e.message()));
    } catch (const std::exception& e) {
        return std::unexpected(e.what());
    }
}

std::shared_ptr<const D3d11Frame> GraphicsCapture::frame(std::string& error) {
    error.clear();
    try {
        if (impl_->window) {
            DWORD owner = 0;
            GetWindowThreadProcessId(impl_->window, &owner);
            if (!IsWindow(impl_->window) || owner != impl_->pid)
                throw std::runtime_error("Selected window closed; choose it again");
        }
        auto incoming = impl_->pool.TryGetNextFrame();
        if (!incoming)
            return impl_->latest;
        // Drain stale queued pictures, keeping capture latency bounded to the newest frame.
        while (auto next = impl_->pool.TryGetNextFrame())
            incoming = std::move(next);
        const auto size = incoming.ContentSize();
        if (size.Width <= 0 || size.Height <= 0 || size.Width > 8192 || size.Height > 8192 ||
            std::uint64_t(size.Width) * size.Height * 4 > 128ull * 1024 * 1024)
            throw std::runtime_error("Unsupported native capture size");
        if (size.Width != impl_->size.Width || size.Height != impl_->size.Height) {
            incoming.Close();
            impl_->pool.Recreate(impl_->runtime, DirectXPixelFormat::B8G8R8A8UIntNormalized, 2,
                                 size);
            impl_->size = size;
            impl_->latest.reset();
            return {};
        }
        ComPtr<ID3D11Texture2D> texture;
        const auto access =
            incoming.Surface()
                .as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&texture)));
        std::erase_if(impl_->slots, [&](const auto& slot) {
            return slot.lease.expired() &&
                   (slot.allocation->description.Width != unsigned(size.Width) ||
                    slot.allocation->description.Height != unsigned(size.Height));
        });
        Impl::Slot* slot = nullptr;
        for (auto& candidate : impl_->slots) {
            if (!candidate.lease.expired())
                continue;
            auto result = candidate.allocation->mutex->AcquireSync(0, 0);
            if (result == WAIT_TIMEOUT)
                result = candidate.allocation->mutex->AcquireSync(1, 0);
            if (result == S_OK) {
                slot = &candidate;
                break;
            }
        }
        if (!slot) {
            // ponytail: eight leased frames; retain the last picture under downstream pressure.
            if (impl_->slots.size() >= 8)
                return impl_->latest;
            auto allocation = D3d11Texture::create(impl_->device.Get(), size.Width, size.Height,
                                                   DXGI_FORMAT_B8G8R8A8_UNORM);
            if (!allocation)
                throw std::runtime_error(allocation.error());
            impl_->slots.push_back({*allocation, {}});
            slot = &impl_->slots.back();
            if (slot->allocation->mutex->AcquireSync(0, 0) != S_OK)
                throw std::runtime_error("Cannot acquire native capture surface");
        }
        const D3D11_BOX box{0, 0, 0, unsigned(size.Width), unsigned(size.Height), 1};
        impl_->context->CopySubresourceRegion(slot->allocation->texture.Get(), 0, 0, 0, 0,
                                              texture.Get(), 0, &box);
        winrt::check_hresult(slot->allocation->mutex->ReleaseSync(1));
        auto frame = std::make_shared<D3d11Frame>();
        frame->allocation = slot->allocation;
        slot->lease = frame;
        impl_->latest = frame;
        return frame;
    } catch (const winrt::hresult_error& e) {
        error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        error = e.what();
    }
    impl_->latest.reset();
    return {};
}
} // namespace munkicast::capture
