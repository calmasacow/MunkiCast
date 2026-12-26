// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "clipart.hpp"

#include "assetcache.hpp"

#include <lcut/media.hpp>

#include <QPainter>
#include <QProcess>
#include <QThread>

#include <algorithm>
#include <cmath>

namespace munkicast::ui {
namespace {

/// How tall the artwork is built. Clips are drawn at whatever height the track is, and the
/// image is stretched; building at the tallest a track is likely to be keeps one copy usable
/// everywhere rather than one per track height.
constexpr int kStripHeight = 64;
constexpr int kWaveHeight = 64;

/// How many frames go into a filmstrip. Enough that a long clip zoomed in still shows motion,
/// few enough that building one is quick.
constexpr int kStripFrames = ClipArt::kFrames;

/// The width of a waveform image. A clip wider than this on screen is drawn from a stretched
/// copy, which is honest: the shape is right even where the samples are not.
constexpr int kWaveWidth = 1600;

QString key_for(const QString& path, bool audio) {
    return (audio ? QStringLiteral("a:") : QStringLiteral("v:")) + path;
}

/// Wait for a child process, giving up promptly when the thread is being shut down.
///
/// `waitForFinished(60000)` blocks the worker's event loop for up to a minute, so a `quit()`
/// sent while ffmpeg is running is not seen until it finishes -- and `~QThread` aborts the
/// whole application when its `wait()` then times out. That is not hypothetical: it is what
/// closing the window during a build did, with a core dump naming this.
///
/// Polling in slices instead means shutdown costs a fraction of a second, and the child is
/// killed rather than left running after the window has gone.
bool wait_or_abandon(QProcess& process, int timeout_ms) {
    constexpr int kSlice = 100;
    for (int waited = 0; waited < timeout_ms; waited += kSlice) {
        if (process.waitForFinished(kSlice))
            return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
        if (QThread::currentThread()->isInterruptionRequested())
            break;
    }
    process.kill();
    process.waitForFinished(1000);
    return false;
}

} // namespace

/// Builds artwork off the UI thread, one file at a time. There are two, one for pictures and
/// one for sound: a waveform is what a cut is placed by, and should not wait its turn behind
/// every filmstrip in the bin.
class ClipArt::Worker : public QObject {
    Q_OBJECT

public slots:
    void build(const QString& path, bool audio) {
        // How long it is comes along with it: the panel cannot place a filmstrip otherwise.
        double seconds = 0.0;
        QVector<float> envelope;
        QImage out;
        if (audio) {
            seconds = probe_asset(path).duration;
            out = waveform(path, envelope);
        } else {
            out = filmstrip(path, seconds);
        }
        emit built(key_for(path, audio), out, path, seconds, envelope);
    }

signals:
    void built(const QString& key, const QImage& image, const QString& path, double seconds,
               const QVector<float>& envelope);

private:
    /// A row of frames taken across the file.
    ///
    /// The file is opened once and gone through by seeking. Reading straight across it decodes
    /// every frame to throw almost all of them away, and a process for each picture spends most
    /// of its time starting: this is neither, and a clip has its pictures in a blink.
    QImage filmstrip(const QString& path, double& seconds) {
        const std::string file = path.toStdString();
        seconds = media_.seconds(file);
        if (seconds <= 0.0)
            return {};
        // Far enough apart, the nearest picture that stands on its own is near enough, and
        // reading up to the exact one in a long recording is most of a minute.
        const double apart = seconds / kStripFrames;
        QImage strip;
        int cell = 0;
        for (int i = 0; i < kStripFrames; ++i) {
            if (QThread::currentThread()->isInterruptionRequested())
                break;
            const double at = apart * i;
            const lcut::ImagePtr frame =
                apart > 4.0 ? media_.glance(file, at, kStripHeight * 8, kStripHeight)
                            : media_.frame(file, at, kStripHeight * 8, kStripHeight);
            if (!frame)
                continue;
            if (strip.isNull()) {
                cell = frame->width;
                strip = QImage(cell * kStripFrames, kStripHeight, QImage::Format_RGB32);
                strip.fill(Qt::black);
            }
            const QImage picture(frame->px.data(), frame->width, frame->height, qsizetype(frame->stride()),
                                 QImage::Format_RGBA8888_Premultiplied);
            QPainter(&strip).drawImage(
                QPoint(i * cell + (cell - picture.width()) / 2,
                       (kStripHeight - picture.height()) / 2), picture);
        }
        media_.close();
        return strip;
    }

    lcut::MediaReader media_;

    /// The envelope of the audio, drawn symmetrically about the centre line.
    ///
    /// Decoded to raw mono 8-bit through ffmpeg rather than parsed here: the UI has no decoder,
    /// and a peak envelope is the one thing that has to be right for an editor to cut on sound.
    static QImage waveform(const QString& path, QVector<float>& envelope) {
        QProcess ffmpeg;
        ffmpeg.start(QStringLiteral("ffmpeg"),
                     {QStringLiteral("-hide_banner"), QStringLiteral("-v"),
                      QStringLiteral("error"), QStringLiteral("-i"), path,
                      QStringLiteral("-ac"), QStringLiteral("1"),
                      // 8 kHz is far below the audio's own rate and far above what a few
                      // thousand pixels of envelope can show.
                      QStringLiteral("-ar"), QStringLiteral("8000"),
                      QStringLiteral("-f"), QStringLiteral("u8"),
                      QStringLiteral("-")});
        if (!wait_or_abandon(ffmpeg, 60000))
            return {};
        const QByteArray pcm = ffmpeg.readAllStandardOutput();
        if (pcm.isEmpty())
            return {};

        // The numbers as well as a picture of them: a hundredth of a second each, which is
        // finer than a frame, so a waveform drawn from them stays sharp however far in it is
        // zoomed, and the meters read the same ones.
        constexpr qsizetype kBucket = 8000 / kEnvelopeRate;
        envelope.reserve(pcm.size() / kBucket + 1);
        for (qsizetype at = 0; at < pcm.size(); at += kBucket) {
            int loudest = 0;
            for (qsizetype i = at; i < std::min(at + kBucket, pcm.size()); ++i)
                loudest = std::max(loudest, std::abs(static_cast<int>(static_cast<std::uint8_t>(
                                                         pcm[i])) - 128));
            envelope.push_back(static_cast<float>(loudest) / 128.0F);
        }

        QImage wave(kWaveWidth, kWaveHeight, QImage::Format_ARGB32_Premultiplied);
        wave.fill(Qt::transparent);
        QPainter painter(&wave);
        painter.setPen(QColor(210, 232, 255));

        const auto samples = static_cast<double>(pcm.size());
        const double per = samples / kWaveWidth;
        const double mid = kWaveHeight / 2.0;
        for (int x = 0; x < kWaveWidth; ++x) {
            const auto from = static_cast<qsizetype>(x * per);
            const auto to = std::min<qsizetype>(static_cast<qsizetype>((x + 1) * per),
                                                pcm.size());
            // The peak over the column, not the mean: a mean envelope flattens transients,
            // which are exactly the marks an editor cuts against.
            int peak = 0;
            for (qsizetype i = from; i < to; ++i)
                peak = std::max(peak, std::abs(static_cast<int>(static_cast<std::uint8_t>(
                                                   pcm[i])) - 128));
            const double height = (peak / 128.0) * mid;
            painter.drawLine(QPointF(x, mid - height), QPointF(x, mid + height));
        }
        return wave;
    }
};

ClipArt* ClipArt::create(QQmlEngine* engine, QJSEngine*) {
    auto* art = new ClipArt;
    if (engine)
        engine->addImageProvider(QLatin1String("clipart"), new ClipArtProvider(art));
    return art;
}

ClipArt::ClipArt(QObject* parent) : QObject(parent) {
    for (std::size_t i = 0; i < workers_.size(); ++i) {
        workers_[i] = new Worker;
        workers_[i]->moveToThread(&threads_[i]);
        connect(&threads_[i], &QThread::finished, workers_[i], &QObject::deleteLater);
        connect(workers_[i], &Worker::built, this, &ClipArt::store);
        threads_[i].start();
    }
}

ClipArt::~ClipArt() {
    // Interrupt first: the worker may be inside an ffmpeg run, and `quit()` alone is not seen
    // until that returns. `~QThread` aborts the process if its wait times out, so this order
    // is what keeps closing the window from being a crash.
    for (QThread& thread : threads_) {
        thread.requestInterruption();
        thread.quit();
    }
    for (QThread& thread : threads_) {
        if (!thread.wait(5000))
            thread.terminate();
        thread.wait(1000);
    }
}

void ClipArt::request(const QString& path, bool audio) {
    if (path.isEmpty())
        return;
    const QString key = key_for(path, audio);
    // Called from paint, so asking again has to be free: a repaint during a scrub would
    // otherwise queue the same file once per frame.
    if (cache_.contains(key) || pending_.contains(key))
        return;
    pending_.insert(key);
    QMetaObject::invokeMethod(workers_[audio ? 1 : 0], "build", Qt::QueuedConnection, Q_ARG(QString, path),
                              Q_ARG(bool, audio));
}

void ClipArt::store(const QString& key, const QImage& image, const QString& path,
                    double seconds, const QVector<float>& envelope) {
    pending_.remove(key);
    if (seconds > 0.0)
        durations_.insert(path, seconds);
    if (!envelope.isEmpty())
        envelopes_.insert(path, envelope);
    // A file that could not be read is cached as a null image rather than retried: without
    // that, every repaint starts another ffmpeg against a file that will fail again.
    cache_.insert(key, image);
    emit ready();
}

QString ClipArt::source(const QString& path, bool audio) const {
    const QString key = key_for(path, audio);
    const auto it = cache_.constFind(key);
    if (it == cache_.constEnd() || it->isNull())
        return {};
    // No generation in the URL. One was there to defeat Qt's own caching, but an answer is
    // only ever handed out once the picture is final -- `source` returns nothing until the
    // image is cached, and a cached image is never rebuilt -- so there is nothing to defeat.
    // A changing URL was actively wrong: `Canvas.loadImage` is asynchronous, so every new
    // clip's artwork renamed every other clip's image out from under a load that had not
    // finished, and none of them ever drew.
    return QStringLiteral("image://clipart/%1").arg(QString::fromUtf8(
        key.toUtf8().toBase64(QByteArray::Base64UrlEncoding)));
}

double ClipArt::duration(const QString& path) const {
    return durations_.value(path, 0.0);
}

double ClipArt::peakAt(const QString& path, double seconds) const {
    const auto it = envelopes_.constFind(path);
    if (it == envelopes_.constEnd() || it->isEmpty())
        return 0.0;
    const auto at = static_cast<qsizetype>(seconds * kEnvelopeRate);
    if (at < 0 || at >= it->size())
        return 0.0;
    return static_cast<double>(it->at(at));
}

QVector<float> ClipArt::envelope(const QString& path) const { return envelopes_.value(path); }

QImage ClipArt::strip(const QString& path) const { return cache_.value(key_for(path, false)); }

QImage ClipArt::image(const QString& key) const {
    return cache_.value(key);
}

QImage ClipArtProvider::requestImage(const QString& id, QSize* size, const QSize&) {
    // "<generation>/<base64 key>": the generation is only there to defeat Qt's own caching.
    const auto slash = id.indexOf(QLatin1Char('/'));
    const QString encoded = slash < 0 ? id : id.mid(slash + 1);
    const QString key = QString::fromUtf8(
        QByteArray::fromBase64(encoded.toUtf8(), QByteArray::Base64UrlEncoding));

    QImage out = art_ ? art_->image(key) : QImage{};
    if (size)
        *size = out.size();
    return out;
}

} // namespace munkicast::ui

#include "clipart.moc"
