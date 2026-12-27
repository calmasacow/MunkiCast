// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QSGNode>
#include <deque>
#include <lcut/image.hpp>
#include <map>
#include <memory>

class QQuickWindow;
class QSGImageNode;
class QSGTexture;

namespace munkicast::ui {

/// Lets a window show pictures that are on the graphics card without copying them. Asked of a
/// window before anything is drawn in it.
void allow_shared_pictures(QQuickWindow* window);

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
    struct Import;
    void put(QSGTexture* texture, const QSize& size);
    Import* import(const lcut::Image& picture);

    QQuickWindow* window_ = nullptr;
    QSGImageNode* image_ = nullptr;
    /// By the number the card's side gives a picture's memory, which is used again and again.
    std::map<std::uint64_t, std::unique_ptr<Import>> imports_;
    /// Shown a moment ago, and so perhaps still being read.
    std::deque<lcut::ImagePtr> held_;
    std::uint64_t shown_ = 0;
};

} // namespace munkicast::ui
