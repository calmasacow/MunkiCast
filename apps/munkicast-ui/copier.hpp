// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QDir>
#include <QElapsedTimer>
#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QVariantList>

#include <atomic>
#include <functional>
#include <memory>

namespace munkicast::ui {

/// Copies files, and proves it did.
///
/// A camera card is about to be wiped on the strength of the copy, so each file is read back
/// from every place it was written and compared with what was read off the card. What it found
/// is left beside the files in the form `sha256sum -c` reads, so anybody can ask again later.
///
/// One job at a time, on a thread of its own: two copies off one card are slower than one after
/// the other.
class Copier : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    /// [{id, name, to, state, progress, detail}], the newest last. `state` is "Queued",
    /// "Copying", "Checking", "Done", "Failed" or "Cancelled".
    Q_PROPERTY(QVariantList jobs READ jobs NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)

public:
    static Copier* create(QQmlEngine* engine, QJSEngine*);
    ~Copier() override;

    [[nodiscard]] QVariantList jobs() const;
    [[nodiscard]] bool busy() const;

    /// The disks there are to look on: [{name, path, free, removable}].
    Q_INVOKABLE [[nodiscard]] QVariantList volumes() const;

    /// Copy a folder, everything in it, into a new folder of its name in each of these places.
    /// False, with a notice, if it cannot be.
    Q_INVOKABLE bool copyFolder(const QString& source, const QStringList& destinations);
    Q_INVOKABLE void cancel(const QString& id);
    Q_INVOKABLE void clearFinished();

    /// Copy files into one folder under names that are free there, and say where they landed.
    void bring(const QStringList& files, const QString& into,
               std::function<void(const QStringList&)> then);

    /// A path for `name` in `dir` that nothing has.
    [[nodiscard]] static QString freeName(const QDir& dir, const QString& name);

signals:
    void changed();
    void notice(const QString& text);

private:
    explicit Copier(QObject* parent = nullptr);

    struct Job {
        QString id;
        QString name;
        QString state;
        QString detail;
        double progress = 0.0;
        /// Each file, and everywhere it goes.
        QVector<QPair<QString, QStringList>> files;
        /// The folders it makes, where a list of what was copied is left.
        QStringList roots;
        QStringList folders; ///< Empty ones too, relative to a root.
        std::function<void(const QStringList&)> then;
        std::shared_ptr<std::atomic<bool>> stop = std::make_shared<std::atomic<bool>>(false);
    };

    void startNext();
    /// The work, on the thread. Nothing when it went well, and what was wrong when it did not.
    QString work(const Job& job);
    void tell(const QString& id, const QString& state, double progress, const QString& detail);

    QVector<Job> jobs_;
    QThread thread_;
    QObject* worker_ = nullptr;
    mutable QVariantList volumes_cache_;
    mutable QElapsedTimer volumes_clock_;
};

} // namespace munkicast::ui
