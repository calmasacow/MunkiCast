// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sharedpicture.hpp"

#include <QQuickWindow>
#include <QSGTexture>

#import <Metal/Metal.h>

namespace munkicast::ui {
namespace {

struct MetalPicture : NativePicture {
    id<MTLTexture> picture = nil;
    id<MTLCommandQueue> queue = nil;

    QSGTexture* texture(QQuickWindow* window, const QSize& size) override {
        return QNativeInterface::QSGMetalTexture::fromNative(picture, window, size,
                                                             QQuickWindow::TextureIsOpaque);
    }

    /// Qt's command buffers do not keep what they draw with, so the picture has to outlast them.
    void settle() override {
        @autoreleasepool {
            id<MTLCommandBuffer> last = [queue commandBuffer];
            [last commit];
            [last waitUntilCompleted];
        }
    }
};

} // namespace

/// There is one device, and a texture on it is anybody's.
void allow_shared_pictures(QQuickWindow*) {}

std::unique_ptr<NativePicture> native_picture(QQuickWindow* window,
                                              const lcut::Gpu::Shared& from) {
    const auto* api = window->rendererInterface();
    if (!api || api->graphicsApi() != QSGRendererInterface::Metal)
        return nullptr;
    auto device = (__bridge id<MTLDevice>)api->getResource(window,
                                                           QSGRendererInterface::DeviceResource);
    auto queue = (__bridge id<MTLCommandQueue>)api->getResource(
        window, QSGRendererInterface::CommandQueueResource);
    auto texture = (__bridge id<MTLTexture>)from.handle;
    if (!device || !queue || texture.device != device)
        return nullptr;
    auto made = std::make_unique<MetalPicture>();
    made->picture = texture;
    made->queue = queue;
    return made;
}

} // namespace munkicast::ui
