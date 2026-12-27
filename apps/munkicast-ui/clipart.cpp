// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "clipart.hpp"

#include <lcut/media.hpp>

#include <QMetaObject>
#include <QPainter>
#include <QPointer>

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

/// The width of a waveform image. Wide enough for any Media Pool tile while keeping memory
/// and draw time compact; timeline waveforms draw straight from the 100 Hz peak envelope.
constexpr int kWaveWidth = 512;

/// Keep artwork memory bounded on large projects while holding enough filmstrips and waveforms
/// to avoid evicting clips that are still on screen.
constexpr std::size_t kMaxImageBytes = 384ULL * 1024 * 1024;
constexpr std::size_t kMaxEnvelopeBytes = 64ULL * 1024 * 1024;

QString key_for(const QString& path, bool audio) {
    return (audio ? QStringLiteral("a:") : QStringLiteral("v:")) + path;
}

/// Build a filmstrip of `kStripFrames` frames evenly spaced across the file.
QImage build_filmstrip(lcut::MediaReader& media, const QString& path, double& seconds,
                       const std::atomic<bool>& stopping) {
    const std::string file = path.toStdString();
    seconds = media.seconds(file);
    if (seconds <= 0.0)
        return {};
    // Far enough apart, the nearest picture that stands on its own is near enough, and reading
    // up to the exact one in a long recording is most of a minute.
    const double apart = seconds / kStripFrames;
    QImage strip;
    int cell = 0;
    for (int i = 0; i < kStripFrames; ++i) {
        if (stopping.load(std::memory_order_relaxed))
            break;
        const double at = apart * i;
        const lcut::ImagePtr frame =
            apart > 4.0 ? media.glance(file, at, kStripHeight * 8, kStripHeight)
                        : media.frame(file, at, kStripHeight * 8, kStripHeight);
        if (!frame)
            continue;
        if (strip.isNull()) {
            cell = frame->width;
            strip = QImage(cell * kStripFrames, kStripHeight, QImage::Format_RGB32);
            strip.fill(Qt::black);
        }
        const QImage picture(frame->px.data(), frame->width, frame->height,
                             qsizetype(frame->stride()), QImage::Format_RGBA8888_Premultiplied);
        QPainter(&strip).drawImage(
            QPoint(i * cell + (cell - picture.width()) / 2,
                   (kStripHeight - picture.height()) / 2),
            picture);
    }
    media.close();
    return strip;
}

/// Build a peak envelope and symmetric waveform picture in-process through libavcodec.
QImage build_waveform(const QString& path, double& seconds, QVector<float>& envelope,
                      const std::atomic<bool>& stopping) {
    const std::vector<float> raw =
        lcut::audio_envelope(path.toStdString(), ClipArt::kEnvelopeRate, &seconds, &stopping);
    if (raw.empty() || stopping.load(std::memory_order_relaxed))
        return {};
    envelope.assign(raw.begin(), raw.end());

    QImage wave(kWaveWidth, kWaveHeight, QImage::Format_ARGB32_Premultiplied);
    wave.fill(Qt::transparent);
    QPainter painter(&wave);
    painter.setPen(QColor(210, 232, 255));

    const auto buckets = static_cast<double>(envelope.size());
    const double per = buckets / kWaveWidth;
    const double mid = kWaveHeight / 2.0;
    for (int x = 0; x < kWaveWidth; ++x) {
        const auto from = static_cast<qsizetype>(x * per);
        const auto to =
            std::min<qsizetype>(std::max<qsizetype>(from + 1, static_cast<qsizetype>((x + 1) * per)),
                                envelope.size());
        // The peak over the column, not the mean: a mean envelope flattens transients, which
        // are exactly the marks an editor cuts against.
        float peak = 0.0F;
        for (qsizetype i = from; i < to; ++i)
            peak = std::max(peak, envelope[i]);
        const double height = double(peak) * mid;
        painter.drawLine(QPointF(x, mid - height), QPointF(x, mid + height));
    }
    return wave;
}

} // namespace

ClipArt* ClipArt::create(QQmlEngine* engine, QJSEngine*) {
    auto* art = new ClipArt;
    if (engine)
        engine->addImageProvider(QLatin1String("clipart"), new ClipArtProvider(art));
    return art;
}

ClipArt::ClipArt(QObject* parent) : QObject(parent) {
    // Two video workers and two audio workers keep thumbnails and waveforms responsive without
    // saturating a machine that may also be compositing or encoding.
    for (int i = 0; i < 2; ++i)
        workers_.emplace_back([this] { runWorker(false); });
    for (int i = 0; i < 2; ++i)
        workers_.emplace_back([this] { runWorker(true); });
}

ClipArt::~ClipArt() {
    stopping_.store(true, std::memory_order_relaxed);
    video_queue_.cv.notify_all();
    audio_queue_.cv.notify_all();
    for (std::thread& worker : workers_) {
        if (worker.joinable())
            worker.join();
    }
}

void ClipArt::runWorker(bool audio) {
    lcut::MediaReader media;
    Queue& queue = audio ? audio_queue_ : video_queue_;
    for (;;) {
        QString path;
        {
            std::unique_lock lock(queue.mutex);
            queue.cv.wait(lock, [&] {
                return stopping_.load(std::memory_order_relaxed) || !queue.stack.empty();
            });
            if (stopping_.load(std::memory_order_relaxed))
                return;
            // Most recently requested first, so clips currently on screen never wait behind
            // hundreds of rows that were scrolled past.
            path = std::move(queue.stack.back());
            queue.stack.pop_back();
        }
        double seconds = 0.0;
        QVector<float> envelope;
        QImage out = audio ? build_waveform(path, seconds, envelope, stopping_)
                           : build_filmstrip(media, path, seconds, stopping_);
        if (stopping_.load(std::memory_order_relaxed))
            return;
        const QString key = key_for(path, audio);
        QMetaObject::invokeMethod(
            this,
            [this, key, out = std::move(out), path, audio, seconds,
             envelope = std::move(envelope)]() mutable {
                store(key, out, path, audio, seconds, envelope);
            },
            Qt::QueuedConnection);
    }
}

void ClipArt::request(const QString& path, bool audio) {
    if (path.isEmpty())
        return;
    const QString key = key_for(path, audio);
    // Called from paint, so asking again has to be free: a repaint during a scrub would
    // otherwise queue the same file once per frame.
    {
        const std::scoped_lock lock(cache_mutex_);
        if (cache_.contains(key)) {
            touchImageLocked(key);
            return;
        }
    }
    if (pending_.contains(key))
        return;
    pending_.insert(key);
    Queue& queue = audio ? audio_queue_ : video_queue_;
    {
        const std::scoped_lock lock(queue.mutex);
        queue.stack.push_back(path);
    }
    queue.cv.notify_one();
}

void ClipArt::touchImageLocked(const QString& key) const {
    const auto it = cache_.find(key);
    if (it != cache_.end())
        image_lru_.splice(image_lru_.begin(), image_lru_, it->second);
}

void ClipArt::evictImagesLocked() {
    while (image_bytes_ > kMaxImageBytes && image_lru_.size() > 16) {
        const QString oldest = image_lru_.back();
        image_lru_.pop_back();
        const auto it = cache_.find(oldest);
        if (it != cache_.end()) {
            image_bytes_ -= static_cast<std::size_t>(it->first.sizeInBytes());
            cache_.erase(it);
        }
    }
}

void ClipArt::evictEnvelopesLocked() {
    while (envelope_bytes_ > kMaxEnvelopeBytes && envelope_lru_.size() > 16) {
        const QString oldest = envelope_lru_.back();
        envelope_lru_.pop_back();
        const auto it = envelopes_.find(oldest);
        if (it != envelopes_.end()) {
            envelope_bytes_ -= static_cast<std::size_t>(it->first.size()) * sizeof(float);
            envelopes_.erase(it);
        }
    }
}

void ClipArt::store(const QString& key, const QImage& image, const QString& path, bool audio,
                    double seconds, const QVector<float>& envelope) {
    pending_.remove(key);
    {
        const std::scoped_lock lock(cache_mutex_);
        if (seconds > 0.0)
            durations_.insert(path, seconds);
        if (!envelope.isEmpty()) {
            if (const auto existing = envelopes_.find(path); existing != envelopes_.end()) {
                envelope_bytes_ -=
                    static_cast<std::size_t>(existing->first.size()) * sizeof(float);
                envelope_lru_.erase(existing->second);
                envelopes_.erase(existing);
            }
            envelope_lru_.push_front(path);
            envelope_bytes_ += static_cast<std::size_t>(envelope.size()) * sizeof(float);
            envelopes_.insert(path, {envelope, envelope_lru_.begin()});
            evictEnvelopesLocked();
        }
        // A file that could not be read is cached as a null image rather than retried: without
        // that, every repaint starts another decode against a file that will fail again.
        if (const auto existing = cache_.find(key); existing != cache_.end()) {
            image_bytes_ -= static_cast<std::size_t>(existing->first.sizeInBytes());
            image_lru_.erase(existing->second);
            cache_.erase(existing);
        }
        image_lru_.push_front(key);
        image_bytes_ += static_cast<std::size_t>(image.sizeInBytes());
        cache_.insert(key, {image, image_lru_.begin()});
        evictImagesLocked();
    }
    emit readyFor(path, audio);
    emit ready();
}

bool ClipArt::built(const QString& path, bool audio) const {
    const std::scoped_lock lock(cache_mutex_);
    return cache_.contains(key_for(path, audio));
}

QString ClipArt::source(const QString& path, bool audio) const {
    const QString key = key_for(path, audio);
    {
        const std::scoped_lock lock(cache_mutex_);
        const auto it = cache_.constFind(key);
        if (it == cache_.constEnd() || it->first.isNull())
            return {};
        touchImageLocked(key);
    }
    // No generation in the URL. One was there to defeat Qt's own caching, but an answer is
    // only ever handed out once the picture is final -- `source` returns nothing until the
    // image is cached, and a cached image is never rebuilt -- so there is nothing to defeat.
    // A changing URL was actively wrong: `Canvas.loadImage` is asynchronous, so every new
    // clip's artwork renamed every other clip's image out from under a load that had not
    // finished, and none of them ever drew.
    return QStringLiteral("image://clipart/%1")
        .arg(QString::fromUtf8(key.toUtf8().toBase64(QByteArray::Base64UrlEncoding)));
}

double ClipArt::duration(const QString& path) const {
    const std::scoped_lock lock(cache_mutex_);
    return durations_.value(path, 0.0);
}

double ClipArt::peakAt(const QString& path, double seconds) const {
    const std::scoped_lock lock(cache_mutex_);
    const auto it = envelopes_.constFind(path);
    if (it == envelopes_.constEnd() || it->first.isEmpty())
        return 0.0;
    const auto at = static_cast<qsizetype>(seconds * kEnvelopeRate);
    if (at < 0 || at >= it->first.size())
        return 0.0;
    return static_cast<double>(it->first.at(at));
}

QVector<float> ClipArt::envelope(const QString& path) const {
    const std::scoped_lock lock(cache_mutex_);
    const auto it = envelopes_.constFind(path);
    if (it == envelopes_.constEnd())
        return {};
    envelope_lru_.splice(envelope_lru_.begin(), envelope_lru_, it->second);
    return it->first;
}

QImage ClipArt::strip(const QString& path) const { return image(key_for(path, false)); }

QImage ClipArt::image(const QString& key) const {
    const std::scoped_lock lock(cache_mutex_);
    const auto it = cache_.constFind(key);
    if (it == cache_.constEnd())
        return {};
    touchImageLocked(key);
    return it->first;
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
