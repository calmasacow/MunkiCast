// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcapture/d3d11.hpp"

#include <format>

namespace munkicast::capture {
D3d11Texture::~D3d11Texture() {
    if (handle)
        CloseHandle(handle);
}

std::expected<std::shared_ptr<D3d11Texture>, std::string>
D3d11Texture::create(ID3D11Device* device, unsigned width, unsigned height, DXGI_FORMAT format,
                     unsigned bind_flags) {
    if (!device || !width || !height || width > 8192 || height > 8192 ||
        (format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_R8G8B8A8_UNORM &&
         format != DXGI_FORMAT_NV12) ||
        (format == DXGI_FORMAT_NV12 && (width % 2 || height % 2)))
        return std::unexpected("Invalid shared D3D11 texture dimensions or format");
    auto allocation = std::make_shared<D3d11Texture>();
    auto& desc = allocation->description;
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = format;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bind_flags;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    auto result = device->CreateTexture2D(&desc, nullptr, &allocation->texture);
    Microsoft::WRL::ComPtr<IDXGIResource1> resource;
    if (SUCCEEDED(result))
        result = allocation->texture.As(&resource);
    if (SUCCEEDED(result))
        result = allocation->texture.As(&allocation->mutex);
    if (SUCCEEDED(result))
        result = resource->CreateSharedHandle(
            nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
            &allocation->handle);
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC adapter_desc{};
    if (SUCCEEDED(result))
        result = device->QueryInterface(IID_PPV_ARGS(&dxgi));
    if (SUCCEEDED(result))
        result = dxgi->GetAdapter(&adapter);
    if (SUCCEEDED(result))
        result = adapter->GetDesc(&adapter_desc);
    if (FAILED(result))
        return std::unexpected(std::format("Shared D3D11 texture: HRESULT {:08x}",
                                           static_cast<unsigned long>(result)));
    allocation->adapter = adapter_desc.AdapterLuid;
    return allocation;
}
} // namespace munkicast::capture
