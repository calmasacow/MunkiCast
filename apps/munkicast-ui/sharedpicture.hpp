// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QSGNode>
#include <deque>
#include <lcut/gpu.hpp>
#include <map>
#include <memory>

class QQuickWindow;
class QSGImageNode;
class QSGTexture;

namespace munkicast::ui {

/// Lets a window show pictures that are on the graphics card without copying them. Asked of a
/// window before anything is drawn in it.
void allow_shared_pictures(QQuickWindow* window);

/// A picture from lcut as the window's own device has it. Vulkan, Direct3D and Metal each have a
/// file of their own for this, and for allow_shared_pictures.
struct NativePicture {
    virtual ~NativePicture() = default;
    /// Null when it cannot be. Whoever asks owns it.
    virtual QSGTexture* texture(QQuickWindow* window, const QSize& size) = 0;

    /// Wait until nothing on the window's device is reading any of them.
    virtual void settle() {}
};

/// Null when the window is drawn some other way, or on another card.
[[nodiscard]] std::unique_ptr<NativePicture> native_picture(QQuickWindow* window,
                                                            const lcut::Gpu::Shared& from);

/// What a viewer is drawn with: the picture, and what it takes to show one that lives on the
/// card, where Qt has a device of its own. For the thread that draws, like any node.
class PictureNode : public QSGNode {
  public:
    explicit PictureNode(QQuickWindow* window);
    ~PictureNode() override;

    /// Show this one. False if it has to come as a QImage instead.
    bool show(const lcut::ImagePtr& picture);
    void show(const QImage& picture);
    void place(const QRectF& where);

  private:
    struct Import {
        std::unique_ptr<NativePicture> picture;
        std::uint64_t used = 0;
    };

    void put(QSGTexture* texture, const QSize& size);

    QQuickWindow* window_ = nullptr;
    QSGImageNode* image_ = nullptr;
    /// By the number the card's side gives a picture's memory, which is used again and again.
    std::map<std::uint64_t, Import> imports_;
    /// Shown a moment ago, and so perhaps still being read.
    std::deque<lcut::ImagePtr> held_;
    std::uint64_t shown_ = 0;
};

} // namespace munkicast::ui
