// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "copier.hpp"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QScopeGuard>
#include <QStorageInfo>

#include <lcore/ulid.hpp>

#include <algorithm>
#include <memory>
#include <vector>

#ifdef Q_OS_WIN
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace munkicast::ui {
namespace {

constexpr qint64 kBlock = 4 * 1024 * 1024;

/// Out of the machine's memory and onto the disk, so that reading it back reads the disk.
bool settle(QFile& file) {
    if (!file.flush())
        return false;
#ifdef Q_OS_WIN
    return _commit(file.handle()) == 0;
#else
    if (::fsync(file.handle()) != 0)
        return false;
#ifdef Q_OS_LINUX
    ::posix_fadvise(file.handle(), 0, 0, POSIX_FADV_DONTNEED);
#endif
    return true;
#endif
}

bool inside(const QString& path, const QString& folder) {
    return path == folder || path.startsWith(folder.endsWith(QLatin1Char('/'))
                                                 ? folder
                                                 : folder + QLatin1Char('/'));
}

/// Where a path really is, links and all, whether or not all of it is there yet.
QString real(const QString& path) {
    const QString at = QFileInfo(path).canonicalFilePath();
    return at.isEmpty() ? QFileInfo(path).absoluteFilePath() : at;
}

} // namespace

Copier* Copier::create(QQmlEngine*, QJSEngine*) { return new Copier; }

Copier::Copier(QObject* parent) : QObject(parent), worker_(new QObject) {
    worker_->moveToThread(&thread_);
    connect(&thread_, &QThread::finished, worker_, &QObject::deleteLater);
    thread_.start();
}

Copier::~Copier() {
    for (const Job& job : jobs_)
        *job.stop = true;
    thread_.quit();
    thread_.wait();
}

QVariantList Copier::jobs() const {
    QVariantList out;
    for (const Job& job : jobs_)
        out.append(QVariantMap{{QStringLiteral("id"), job.id},
                               {QStringLiteral("name"), job.name},
                               {QStringLiteral("to"), job.roots},
                               {QStringLiteral("state"), job.state},
                               {QStringLiteral("progress"), job.progress},
                               {QStringLiteral("detail"), job.detail}});
    return out;
}

bool Copier::busy() const {
    return std::ranges::any_of(jobs_, [](const Job& j) {
        return j.state == QLatin1String("Copying") || j.state == QLatin1String("Checking");
    });
}

QVariantList Copier::volumes() const {
    // Reuse a fresh listing for two seconds so page switches and panel re-evaluations do not
    // repeat mounted-volume syscalls on the UI thread, while the 3 s polling timer still sees
    // newly inserted cards.
    if (volumes_clock_.isValid() && volumes_clock_.elapsed() < 2000)
        return volumes_cache_;
    QVariantList out;
    const auto add = [&](const QString& name, const QString& path, const QString& free) {
        out.append(QVariantMap{{QStringLiteral("name"), name},
                               {QStringLiteral("path"), path},
                               {QStringLiteral("free"), free}});
    };
    const QString home = QDir::homePath();
    add(tr("Home"), home, QLocale().formattedDataSize(QStorageInfo(home).bytesAvailable()));
    QList<QByteArray> seen;
    for (const QStorageInfo& v : QStorageInfo::mountedVolumes()) {
        const QString at = v.rootPath();
        // Not the system's own: what is under /boot and /run is no place to look for footage.
        // Removable disks are mounted under /run/media, /media or /mnt; a Mac's in /Volumes.
        const bool plugged = at.startsWith(QLatin1String("/run/media/")) ||
                             at.startsWith(QLatin1String("/media/")) ||
                             at.startsWith(QLatin1String("/mnt/")) ||
                             at.startsWith(QLatin1String("/Volumes/")) || at == QLatin1String("/mnt");
#ifdef Q_OS_WIN
        const bool wanted = v.isReady();
#else
        // Filter the path before calling isReady(), which stats the mount point and can stall on
        // unrelated virtual or network mounts.
        const bool wanted = (plugged || at == QLatin1String("/")) && v.isReady();
#endif
        if (!wanted || seen.contains(v.device() + v.subvolume()))
            continue;
        seen << v.device() + v.subvolume();
        const QString name = at == QLatin1String("/") ? tr("Computer")
                             : v.name().isEmpty()     ? QFileInfo(at).fileName()
                                                      : v.name();
        add(name.isEmpty() ? at : name, at, QLocale().formattedDataSize(v.bytesAvailable()));
    }
    volumes_cache_ = out;
    volumes_clock_.restart();
    return volumes_cache_;
}

QString Copier::freeName(const QDir& dir, const QString& name) {
    const QFileInfo info(name);
    QString free = name;
    for (int n = 2; dir.exists(free); ++n)
        free = info.suffix().isEmpty()
                   ? QStringLiteral("%1 (%2)").arg(name).arg(n)
                   : QStringLiteral("%1 (%2).%3").arg(info.completeBaseName()).arg(n).arg(info.suffix());
    return dir.filePath(free);
}

bool Copier::copyFolder(const QString& source, const QStringList& destinations) {
    const QFileInfo from(source);
    if (!from.isDir() || destinations.isEmpty()) {
        emit notice(tr("Choose a folder to copy and somewhere to copy it to."));
        return false;
    }
    Job job;
    job.name = from.fileName().isEmpty() ? QStorageInfo(source).displayName() : from.fileName();
    job.name.remove(QLatin1Char('/'));
    if (job.name.isEmpty())
        job.name = tr("Card");
    QStringList places;
    for (const QString& to : destinations) {
        if (!QFileInfo(to).isDir() || !QFileInfo(to).isWritable()) {
            emit notice(tr("%1 cannot be written to.").arg(to));
            return false;
        }
        if (inside(real(to), real(source))) {
            emit notice(tr("%1 is inside what is being copied.").arg(to));
            return false;
        }
        if (!places.contains(real(to))) {
            places << real(to);
            // A folder of its own each time: what is there from before is never written into.
            job.roots << freeName(QDir(to), job.name);
        }
    }
    const QDir top(from.absoluteFilePath());
    qint64 bytes = 0;
    // Everything, hidden or not: a card is more than its clips. Links are followed nowhere.
    for (QDirIterator it(top.path(),
                         QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot |
                             QDir::NoSymLinks,
                         QDirIterator::Subdirectories);
         it.hasNext();) {
        const QString path = it.next();
        const QString relative = top.relativeFilePath(path);
        if (it.fileInfo().isDir()) {
            job.folders << relative;
            continue;
        }
        if (!it.fileInfo().isFile())
            continue;
        QStringList to;
        for (const QString& root : std::as_const(job.roots))
            to << root + QLatin1Char('/') + relative;
        job.files.append({path, to});
        bytes += it.fileInfo().size();
    }
    if (job.files.isEmpty()) {
        emit notice(tr("There is nothing in %1.").arg(source));
        return false;
    }
    QHash<QByteArray, qint64> wanted; // Two destinations on one disk need room for both.
    for (const QString& to : std::as_const(places))
        wanted[QStorageInfo(to).device()] += bytes;
    for (const QString& to : std::as_const(places))
        if (const QStorageInfo disk(to); disk.bytesAvailable() < wanted[disk.device()]) {
            emit notice(tr("%1 does not have room: %2 is needed and %3 is free.")
                            .arg(to, QLocale().formattedDataSize(wanted[disk.device()]),
                                 QLocale().formattedDataSize(disk.bytesAvailable())));
            return false;
        }
    jobs_.push_back(std::move(job));
    jobs_.back().id = QString::fromStdString(lc::Ulid::generate().to_string());
    jobs_.back().state = QStringLiteral("Queued");
    emit changed();
    startNext();
    return true;
}

void Copier::bring(const QStringList& files, const QString& into,
                   std::function<void(const QStringList&)> then) {
    Job job;
    const QDir dir(into);
    if (!QDir().mkpath(into)) {
        emit notice(tr("Could not make %1.").arg(into));
        return;
    }
    QStringList taken;
    for (const QString& file : files) {
        QString to = freeName(dir, QFileInfo(file).fileName());
        for (int n = 2; taken.contains(to); ++n)
            to = freeName(dir, QStringLiteral("%1 (%2).%3")
                                   .arg(QFileInfo(file).completeBaseName())
                                   .arg(n)
                                   .arg(QFileInfo(file).suffix()));
        taken << to;
        job.files.append({file, {to}});
    }
    if (job.files.isEmpty())
        return;
    job.name = tr("Import %n file(s)", nullptr, static_cast<int>(job.files.size()));
    job.id = QString::fromStdString(lc::Ulid::generate().to_string());
    job.state = QStringLiteral("Queued");
    job.then = std::move(then);
    jobs_.push_back(std::move(job));
    emit changed();
    startNext();
}

void Copier::cancel(const QString& id) {
    for (Job& job : jobs_)
        if (job.id == id) {
            *job.stop = true;
            if (job.state == QLatin1String("Queued"))
                job.state = QStringLiteral("Cancelled");
        }
    emit changed();
}

void Copier::clearFinished() {
    jobs_.removeIf([](const Job& j) {
        return j.state == QLatin1String("Done") || j.state == QLatin1String("Failed") ||
               j.state == QLatin1String("Cancelled");
    });
    emit changed();
}

void Copier::tell(const QString& id, const QString& state, double progress, const QString& detail) {
    QMetaObject::invokeMethod(
        this,
        [=, this] {
            for (Job& job : jobs_)
                if (job.id == id) {
                    job.state = state;
                    job.progress = progress;
                    job.detail = detail;
                }
            emit changed();
        },
        Qt::QueuedConnection);
}

void Copier::startNext() {
    if (busy())
        return;
    const auto next = std::ranges::find(jobs_, QStringLiteral("Queued"), &Job::state);
    if (next == jobs_.end())
        return;
    next->state = QStringLiteral("Copying");
    emit changed();
    QMetaObject::invokeMethod(
        worker_,
        [this, job = *next] {
            const QString wrong = work(job);
            QMetaObject::invokeMethod(
                this,
                [this, job, wrong] {
                    const bool stopped = *job.stop;
                    for (Job& j : jobs_)
                        if (j.id == job.id) {
                            j.state = stopped           ? QStringLiteral("Cancelled")
                                      : wrong.isEmpty() ? QStringLiteral("Done")
                                                        : QStringLiteral("Failed");
                            j.progress = stopped || !wrong.isEmpty() ? j.progress : 1.0;
                            j.detail = stopped           ? tr("Not a complete copy")
                                       : wrong.isEmpty() ? tr("%n file(s) copied and checked", nullptr,
                                                              static_cast<int>(job.files.size()))
                                                         : wrong;
                        }
                    if (!wrong.isEmpty() && !stopped)
                        emit notice(tr("Copy failed: %1").arg(wrong));
                    emit changed();
                    if (job.then && wrong.isEmpty() && !stopped) {
                        QStringList landed;
                        for (const auto& [file, to] : job.files)
                            landed << to;
                        job.then(landed);
                    }
                    startNext();
                },
                Qt::QueuedConnection);
        },
        Qt::QueuedConnection);
}

QString Copier::work(const Job& job) {
    for (const QString& root : job.roots) {
        if (!QDir().mkpath(root))
            return tr("could not make %1").arg(root);
        for (const QString& folder : job.folders)
            if (!QDir(root).mkpath(folder))
                return tr("could not make %1").arg(folder);
    }
    qint64 total = 0;
    for (const auto& [file, to] : job.files)
        total += QFileInfo(file).size() * (1 + to.size());
    total = std::max<qint64>(total, 1);
    qint64 done = 0;
    QElapsedTimer told;
    told.start();
    const auto moving = [&](const QString& state, const QString& file) {
        if (told.elapsed() < 150)
            return;
        told.restart();
        tell(job.id, state, double(done) / double(total), QFileInfo(file).fileName());
    };

    std::vector<char> block(kBlock);
    QByteArray sums;
    for (const auto& [file, to] : job.files) {
        // What was being written when it stopped is not left to look like a file.
        std::vector<std::unique_ptr<QFile>> out;
        bool good = false;
        const auto tidy = qScopeGuard([&] {
            if (!good)
                for (const auto& f : out)
                    f->remove();
        });
        QFile in(file);
        if (!in.open(QIODevice::ReadOnly))
            return tr("%1 could not be read").arg(file);
        for (const QString& path : to) {
            auto f = std::make_unique<QFile>(path);
            // Never over something: the name was free when the job was made, and may not be now.
            if (!f->open(QIODevice::WriteOnly | QIODevice::NewOnly))
                return tr("%1 could not be written: %2").arg(path, f->errorString());
            out.push_back(std::move(f));
        }
        QCryptographicHash read(QCryptographicHash::Sha256);
        for (;;) {
            if (*job.stop)
                return tr("stopped");
            const qint64 n = in.read(block.data(), kBlock);
            if (n < 0)
                return tr("%1 could not be read: %2").arg(file, in.errorString());
            if (n == 0)
                break;
            read.addData(QByteArrayView(block.data(), n));
            for (const auto& f : out)
                if (f->write(block.data(), n) != n)
                    return tr("%1 could not be written: %2").arg(f->fileName(), f->errorString());
            done += n;
            moving(QStringLiteral("Copying"), file);
        }
        for (const auto& f : out)
            if (!settle(*f))
                return tr("%1 could not be written: %2").arg(f->fileName(), f->errorString());
        for (const auto& f : out)
            f->close();
        const QByteArray want = read.result();
        for (const auto& f : out) {
            QCryptographicHash written(QCryptographicHash::Sha256);
            if (!f->open(QIODevice::ReadOnly))
                return tr("%1 could not be read back").arg(f->fileName());
            while (!f->atEnd()) {
                if (*job.stop)
                    return tr("stopped");
                const qint64 n = f->read(block.data(), kBlock);
                if (n < 0)
                    return tr("%1 could not be read back").arg(f->fileName());
                written.addData(QByteArrayView(block.data(), n));
                done += n;
                moving(QStringLiteral("Checking"), file);
            }
            if (written.result() != want)
                return tr("%1 is not the same as the original").arg(f->fileName());
            // When it was shot is often only in the file's date.
            const QDateTime shot = QFileInfo(file).lastModified();
            f->close();
            if (f->open(QIODevice::ReadWrite)) {
                f->setFileTime(shot, QFileDevice::FileModificationTime);
                f->close();
            }
        }
        good = true;
        if (!job.roots.isEmpty())
            sums += want.toHex() + "  " +
                    QDir(job.roots.front()).relativeFilePath(to.front()).toUtf8() + '\n';
    }
    for (const QString& root : job.roots) {
        QFile list(freeName(QDir(root), QStringLiteral("checksums.sha256")));
        if (!list.open(QIODevice::WriteOnly) || list.write(sums) != sums.size() || !list.flush())
            return tr("the list of checksums could not be written in %1").arg(root);
    }
    return {};
}

} // namespace munkicast::ui
