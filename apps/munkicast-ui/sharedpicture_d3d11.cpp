// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "sharedpicture.hpp"

#include <QQuickWindow>
#include <QSGTexture>
#include <chrono>
#include <cstring>
#include <d3d11.h>
#include <dxgi.h>
#include <thread>
#include <wrl.h>

namespace munkicast::ui {
namespace {
using Microsoft::WRL::ComPtr;

struct D3dPicture : NativePicture {
    ComPtr<ID3D11Texture2D> image;
    ComPtr<ID3D11Device> device;

    QSGTexture* texture(QQuickWindow* window, const QSize& size) override {
        if (FAILED(device->GetDeviceRemovedReason()))
            return nullptr;
        return QNativeInterface::QSGD3D11Texture::fromNative(image.Get(), window, size,
                                                             QQuickWindow::TextureIsOpaque);
    }

    void settle() override {
        ComPtr<ID3D11DeviceContext> context;
        device->GetImmediateContext(&context);
        ComPtr<ID3D11Query> query;
        const D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
        if (FAILED(device->CreateQuery(&desc, &query)))
            return;
        context->End(query.Get());
        context->Flush();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (context->GetData(query.Get(), nullptr, 0, 0) == S_FALSE &&
               SUCCEEDED(device->GetDeviceRemovedReason()) &&
               std::chrono::steady_clock::now() < until)
            std::this_thread::yield();
    }
};
} // namespace

void allow_shared_pictures(QQuickWindow* window) {
    Q_UNUSED(window)
}

std::unique_ptr<NativePicture> native_picture(QQuickWindow* window, const lcut::Gpu::Shared& from) {
    if (!window || !from.handle)
        return {};
    const auto* api = window->rendererInterface();
    if (!api || api->graphicsApi() != QSGRendererInterface::Direct3D11)
        return {};
    auto* device =
        static_cast<ID3D11Device*>(api->getResource(window, QSGRendererInterface::DeviceResource));
    if (!device || FAILED(device->GetDeviceRemovedReason()))
        return {};
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetDesc(&desc)) ||
        std::memcmp(&desc.AdapterLuid, from.card.data(), sizeof(LUID)) != 0)
        return {};
    auto out = std::make_unique<D3dPicture>();
    out->device = device;
    if (FAILED(device->OpenSharedResource(from.handle, IID_PPV_ARGS(&out->image))))
        return {};
    return out;
}
} // namespace munkicast::ui
