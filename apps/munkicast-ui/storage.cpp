// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "storage.hpp"

#include "media.hpp"
#include "preferences.hpp"

#include <QCollator>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QLocale>
#include <QPointer>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>

namespace munkicast::ui {

Storage* Storage::create(QQmlEngine* engine, QJSEngine*) {
    auto* s = new Storage;
    if (engine)
        s->preferences_ = engine->singletonInstance<Preferences*>("MunkiCast", "Preferences");
    return s;
}

QStringList Storage::favourites() const {
    return preferences_ ? preferences_->editPage().value(QStringLiteral("storage")).toStringList()
                        : QStringList{};
}

void Storage::setFavourite(const QString& folder, bool on) {
    QStringList all = favourites();
    all.removeAll(folder);
    if (on)
        all << folder;
    if (preferences_)
        preferences_->setEditPage(QStringLiteral("storage"), all);
    emit favouritesChanged();
}

void Storage::open(const QString& folder) {
    folder_ = folder.isEmpty() ? QString{} : QDir::cleanPath(folder);
    entries_.clear();
    read();
}

void Storage::up() {
    QDir dir(folder_);
    open(folder_.isEmpty() || !dir.cdUp() ? QString{} : dir.absolutePath());
}

void Storage::reveal(const QString& path) const {
    const QFileInfo info(path);
    QDesktopServices::openUrl(
        QUrl::fromLocalFile(info.isDir() ? path : info.dir().absolutePath()));
}

void Storage::read() {
    const int asking = ++asked_;
    loading_ = !folder_.isEmpty();
    emit changed();
    if (folder_.isEmpty())
        return;
    QThreadPool::globalInstance()->start([self = QPointer<Storage>(this), asking,
                                          folder = folder_] {
        QFileInfoList found =
            QDir(folder).entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot);
        QCollator words;
        words.setNumericMode(true);
        words.setCaseSensitivity(Qt::CaseInsensitive);
        std::ranges::sort(found, [&](const QFileInfo& a, const QFileInfo& b) {
            return a.isDir() != b.isDir() ? a.isDir()
                                          : words.compare(a.fileName(), b.fileName()) < 0;
        });
        QVariantList rows;
        for (const QFileInfo& info : std::as_const(found)) {
            const QString kind = info.isDir() ? QString{} : Media::kindOf(info.fileName());
            if (!info.isDir() && kind.isEmpty())
                continue;
            rows.append(QVariantMap{
                {QStringLiteral("path"), info.absoluteFilePath()},
                {QStringLiteral("name"), info.fileName()},
                {QStringLiteral("dir"), info.isDir()},
                {QStringLiteral("kind"), kind},
                {QStringLiteral("size"),
                 info.isDir() ? QString{} : QLocale().formattedDataSize(info.size())}});
        }
        QMetaObject::invokeMethod(
            qApp,
            [self, asking, rows] {
                // Another folder was opened while this one was being read.
                if (!self || self->asked_ != asking)
                    return;
                self->entries_ = rows;
                self->loading_ = false;
                emit self->changed();
            },
            Qt::QueuedConnection);
    });
}

} // namespace munkicast::ui
