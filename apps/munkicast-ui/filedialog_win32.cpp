// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "filedialog.hpp"

#include <QFileDialog>

namespace munkicast::ui {
QString FileDialog::pick(const QString& title, const QString& path, bool images) {
    return choose(title, path, images, false, false);
}

QString FileDialog::directory(const QString& title, const QString& path) {
    return choose(title, path, false, true, false);
}

QString FileDialog::saveFile(const QString& title, const QString& path) {
    return choose(title, path, false, false, true);
}

QString FileDialog::choose(const QString& title, const QString& path, bool images, bool directory,
                           bool save) {
    last_error_.clear();
    if (directory)
        return QFileDialog::getExistingDirectory(nullptr, title, path);
    const auto filter =
        images ? tr("Images (*.png *.jpg *.jpeg *.webp);;All files (*)") : QString{};
    return save ? QFileDialog::getSaveFileName(nullptr, title, path, filter)
                : QFileDialog::getOpenFileName(nullptr, title, path, filter);
}
} // namespace munkicast::ui
