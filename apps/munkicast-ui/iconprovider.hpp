// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QHash>
#include <QImage>
#include <QQuickImageProvider>
#include <QString>

#include <mutex>

namespace munkicast::ui {

/// Renders the workspace's 16x16 vector icons into cached QImages on demand.
///
/// Serving icons through an image provider instead of instantiating a QtQuick Shape per icon
/// keeps exact vector crispness at any size and device pixel ratio while avoiding thousands of
/// CurveRenderer scene-graph nodes across dense media lists and toolbars.
class EditIconProvider : public QQuickImageProvider {
public:
    EditIconProvider();

    QImage requestImage(const QString& id, QSize* size, const QSize& requestedSize) override;

private:
    std::mutex mutex_;
    QHash<QString, QImage> cache_;
};

} // namespace munkicast::ui
