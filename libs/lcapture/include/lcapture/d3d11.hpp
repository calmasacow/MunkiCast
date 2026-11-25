// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <expected>
#include <atomic>
#include <memory>
#include <string>

namespace munkicast::capture {

/// A private NT-shared allocation. The producer owns key 0; a published frame carries key 1.
/// Vulkan imports retain the allocation separately from the per-frame lease, so an import
/// cache does not prevent reuse. The texture remains valid after a Vulkan import is destroyed.
struct D3d11Texture {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> mutex;
    HANDLE handle = nullptr;
    D3D11_TEXTURE2D_DESC description{};
    LUID adapter{};

    ~D3d11Texture();
    static std::expected<std::shared_ptr<D3d11Texture>, std::string>
    create(ID3D11Device* device, unsigned width, unsigned height, DXGI_FORMAT format,
           unsigned bind_flags = D3D11_BIND_SHADER_RESOURCE);
};

/// One immutable use of an allocation. Pool slots may be rewritten only after their weak
/// frame reference expires AND key 0 is available. A discarded, never-consumed frame can be
/// reclaimed with key 1 once the producer's GPU copy finishes.
struct D3d11Frame {
    std::shared_ptr<D3d11Texture> allocation;
    mutable std::atomic<bool> consumed{false};
};

} // namespace munkicast::capture
