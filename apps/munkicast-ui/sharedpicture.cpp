// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sharedpicture.hpp"

#include <QImage>
#include <QQuickWindow>
#include <QSGImageNode>

namespace munkicast::ui {

PictureNode::PictureNode(QQuickWindow* window) : window_(window) {}

PictureNode::~PictureNode() {
    // Nothing may be reading them when they go, and this is not a time anyone is watching.
    if (!imports_.empty())
        imports_.begin()->second.picture->settle();
}

void PictureNode::put(QSGTexture* texture, const QSize& size) {
    if (!image_) {
        image_ = window_->createImageNode();
        image_->setOwnsTexture(true);
        image_->setFiltering(QSGTexture::Linear);
        image_->setTexture(texture);
        appendChildNode(image_);
    } else {
        image_->setTexture(texture);
    }
    image_->setSourceRect(QRectF(QPointF(0, 0), QSizeF(size)));
}

bool PictureNode::show(const lcut::ImagePtr& picture) {
    if (!held_.empty() && held_.back() == picture)
        return true;
    const lcut::Gpu::Shared* const from = lcut::Gpu::shared(*picture);
    if (!from)
        return false;
    auto it = imports_.find(from->id);
    if (it == imports_.end()) {
        auto made = native_picture(window_, *from);
        if (!made)
            return false;
        it = imports_.emplace(from->id, Import{std::move(made)}).first;
    }
    const QSize size(picture->width, picture->height);
    QSGTexture* const texture = it->second.picture->texture(window_, size);
    if (!texture)
        return false;
    it->second.used = ++shown_;
    put(texture, size);
    // Three screenfuls can be on their way at once. After that it may be drawn over.
    held_.push_back(picture);
    if (held_.size() > 5)
        held_.pop_front();
    // Another size of viewer is another set of pictures; the last set goes once it is unused.
    if (imports_.size() > 40)
        std::erase_if(imports_, [&](const auto& i) { return i.second.used + 20 < shown_; });
    return true;
}

void PictureNode::show(const QImage& picture) {
    held_.clear();
    put(window_->createTextureFromImage(picture, QQuickWindow::TextureIsOpaque), picture.size());
}

void PictureNode::place(const QRectF& where) {
    if (image_)
        image_->setRect(where);
}

} // namespace munkicast::ui
