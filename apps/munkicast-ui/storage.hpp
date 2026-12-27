// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QStringList>
#include <QVariantList>

namespace munkicast::ui {

/// The disks, looked through for media that is not in the project yet.
///
/// A folder is read off the page's own thread: a card reader or a server can take seconds to say
/// what it has, and the window goes on answering meanwhile.
class Storage : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(QString folder READ folder NOTIFY changed)
    /// [{path, name, dir, kind, size}]: the folders and then the media, by name.
    Q_PROPERTY(QVariantList entries READ entries NOTIFY changed)
    Q_PROPERTY(bool loading READ loading NOTIFY changed)
    /// Folders kept to hand, in every project.
    Q_PROPERTY(QStringList favourites READ favourites NOTIFY favouritesChanged)

public:
    static Storage* create(QQmlEngine* engine, QJSEngine*);

    [[nodiscard]] QString folder() const { return folder_; }
    [[nodiscard]] QVariantList entries() const { return entries_; }
    [[nodiscard]] bool loading() const { return loading_; }
    [[nodiscard]] QStringList favourites() const;

    /// Empty for the list of places.
    Q_INVOKABLE void open(const QString& folder);
    Q_INVOKABLE void up();
    Q_INVOKABLE void refresh() { read(); }
    Q_INVOKABLE void setFavourite(const QString& folder, bool on);
    /// Open the folder a file is in, in the desktop's own file manager.
    Q_INVOKABLE void reveal(const QString& path) const;

signals:
    void changed();
    void favouritesChanged();

private:
    explicit Storage(QObject* parent = nullptr) : QObject(parent) {}
    void read();

    class Preferences* preferences_ = nullptr;
    QString folder_;
    QVariantList entries_;
    bool loading_ = false;
    int asked_ = 0;
};

} // namespace munkicast::ui
