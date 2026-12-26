// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "editengine.hpp"

#include "edit.hpp"

#include <lcut/media.hpp>
#include <lcut/render.hpp>

#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSink>
#include <QIODevice>
#include <QFont>
#include <QPainter>
#include <QMediaDevices>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QSGImageNode>
#include <QThread>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace munkicast::ui {

using ldoc::Frame;

namespace {

constexpr int kRate = lcut::kSampleRate;
constexpr int kBlock = lcut::Mixer::kBlock;
/// Blocks mixed ahead of what is being heard: long enough to ride out a slow file, short enough
/// that a fader moved is a fader heard.
constexpr std::int64_t kAhead = 14;
/// Faster than this nothing said can be made out, and reading it all is a good deal of work.
constexpr double kFastestHeard = 8.0;

/// What is shown for a file that cannot be read: red, and saying so.
lcut::ImagePtr offline_picture(int width, int height, int box_w, int box_h) {
    const double k = std::min(double(box_w) / width, double(box_h) / height);
    const int w = std::max(2, int(std::lround(width * k)));
    const int h = std::max(2, int(std::lround(height * k)));
    auto out = std::make_shared<lcut::Image>(w, h);
    out->opaque = true;
    QImage canvas(out->px.data(), w, h, qsizetype(out->stride()), QImage::Format_RGBA8888_Premultiplied);
    canvas.fill(QColor(0x8A, 0x1F, 0x1F));
    QPainter p(&canvas);
    p.setRenderHint(QPainter::TextAntialiasing);
    QFont font;
    font.setPixelSize(std::max(8, h / 12));
    font.setWeight(QFont::DemiBold);
    p.setFont(font);
    p.setPen(QColor(0xF4, 0xDC, 0xDC));
    p.drawText(canvas.rect(), Qt::AlignCenter, QObject::tr("Media Offline"));
    return out;
}

} // namespace

/// Hands the blocks mixed to the sound card, on a thread nothing else waits on.
class EditEngine::Speaker : public QIODevice {
public:
    explicit Speaker(EditEngine& engine) : engine_(engine) {}

    void begin() {
        if (sink_ || volume_ <= 0.0)
            return;
        const QAudioDevice device = QMediaDevices::defaultAudioOutput();
        if (device.isNull())
            return;
        QAudioFormat format;
        format.setSampleRate(kRate);
        format.setChannelCount(2);
        format.setSampleFormat(QAudioFormat::Float);
        if (!device.isFormatSupported(format))
            return;
        open(QIODevice::ReadOnly);
        sink_ = std::make_unique<QAudioSink>(device, format);
        sink_->setBufferSize(qsizetype(kRate / 20 * 8));
        sink_->setVolume(volume_);
        sink_->start(this);
    }
    void end() {
        if (sink_)
            sink_->stop();
        sink_.reset();
        close();
    }
    void setVolume(double volume) {
        volume_ = volume;
        if (volume_ <= 0.0)
            end();
        else if (sink_)
            sink_->setVolume(volume_);
    }

    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override {
        return kRate / 10 * 8 + QIODevice::bytesAvailable();
    }

protected:
    qint64 readData(char* data, qint64 size) override {
        const qint64 count = size / 8;
        auto* out = reinterpret_cast<float*>(data);
        std::fill_n(out, count * 2, 0.0F);
        const std::scoped_lock lock(engine_.mutex_);
        if (engine_.rate_ == 0.0)
            return count * 8;
        // What is put in now is heard after what the card already holds.
        const std::int64_t held =
            sink_ ? (sink_->bufferSize() - sink_->bytesFree()) / 8 : 0;
        const std::int64_t due = engine_.heard() + held;
        if (run_ != engine_.run_ || std::abs(due - next_) > kRate * 6 / 100) {
            run_ = engine_.run_;
            next_ = due;
        }
        for (const Block& block : engine_.ahead_) {
            const std::int64_t from = std::max(next_, block.index * kBlock);
            const std::int64_t to = std::min<std::int64_t>(next_ + count, (block.index + 1) * kBlock);
            if (to > from)
                std::memcpy(out + (from - next_) * 2,
                            block.samples.data() + (from - block.index * kBlock) * 2,
                            std::size_t(to - from) * 8);
        }
        next_ += count;
        return count * 8;
    }
    qint64 writeData(const char*, qint64) override { return -1; }

private:
    EditEngine& engine_;
    std::unique_ptr<QAudioSink> sink_;
    double volume_ = 1.0;
    std::uint64_t run_ = 0;
    std::int64_t next_ = 0;
};

EditEngine::EditEngine(QObject* parent) : QObject(parent) {
    sound_ = new QThread(this);
    sound_->setObjectName(QStringLiteral("edit-sound"));
    speaker_ = new Speaker(*this);
    speaker_->moveToThread(sound_);
    sound_->start();
    painter_ = std::jthread([this](const std::stop_token& stop) { draw(stop); });
    mixer_ = std::jthread([this](const std::stop_token& stop) { play(stop); });
}

EditEngine::~EditEngine() {
    QMetaObject::invokeMethod(
        speaker_,
        [s = speaker_] {
            s->end();
            delete s;
        },
        Qt::BlockingQueuedConnection);
    sound_->quit();
    sound_->wait();
    painter_.request_stop();
    mixer_.request_stop();
}

void EditEngine::setTimeline(std::shared_ptr<const ldoc::Timeline> timeline,
                             NestedTimelines nested) {
    {
        const std::scoped_lock lock(mutex_);
        timeline_ = std::move(timeline);
        nested_ = std::make_shared<const NestedTimelines>(std::move(nested));
        stale_ = true;
    }
    wake_.notify_all();
}

void EditEngine::show(Frame at) {
    {
        const std::scoped_lock lock(mutex_);
        if (at_ == at)
            return;
        at_ = at;
        stale_ = true;
    }
    wake_.notify_all();
}

void EditEngine::want(const QObject* viewer, const QSize& size) {
    {
        const std::scoped_lock lock(mutex_);
        if (size.isEmpty()) {
            wanted_.erase(viewer);
        } else {
            if (const auto it = wanted_.find(viewer); it != wanted_.end() && it->second == size)
                return;
            wanted_[viewer] = size;
        }
        stale_ = true;
    }
    wake_.notify_all();
}

void EditEngine::run(Frame from, double rate) {
    {
        const std::scoped_lock lock(mutex_);
        if (rate == 0.0 && rate_ == 0.0)
            return;
        rate_ = rate;
        run_from_ = double(from);
        run_began_ = Clock::now();
        ++run_;
        ahead_.clear();
        metered_ = 0;
        // Coming to rest, the picture is made again as well as it can be.
        if (rate == 0.0)
            stale_ = true;
    }
    wake_.notify_all();
    sound_wake_.notify_all();
    QMetaObject::invokeMethod(speaker_, [s = speaker_, rate] {
        rate != 0.0 ? s->begin() : s->end();
    });
}

void EditEngine::setVolume(double volume) {
    const bool running = [&] {
        const std::scoped_lock lock(mutex_);
        return rate_ != 0.0;
    }();
    QMetaObject::invokeMethod(speaker_, [s = speaker_, volume, running] {
        s->setVolume(volume);
        if (running)
            s->begin();
    });
}

std::int64_t EditEngine::heard() const {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - run_began_).count() *
           (kRate / 1000) / 1'000'000;
}

QImage EditEngine::picture() const {
    const std::scoped_lock lock(mutex_);
    return picture_;
}
Frame EditEngine::pictureFrame() const {
    const std::scoped_lock lock(mutex_);
    return picture_at_;
}
int EditEngine::made() const {
    const std::scoped_lock lock(mutex_);
    return made_;
}
double EditEngine::milliseconds() const {
    const std::scoped_lock lock(mutex_);
    return took_;
}

std::vector<lcut::Level> EditEngine::levels() {
    const std::scoped_lock lock(mutex_);
    std::vector<lcut::Level> out;
    if (rate_ == 0.0)
        return out;
    const std::int64_t now = heard() / kBlock;
    for (const Block& block : ahead_) {
        if (block.index < metered_ || block.index > now)
            continue;
        out.resize(std::max(out.size(), block.levels.size()));
        for (std::size_t i = 0; i < block.levels.size(); ++i) {
            out[i].left = std::max(out[i].left, block.levels[i].left);
            out[i].right = std::max(out[i].right, block.levels[i].right);
        }
    }
    metered_ = now;
    return out;
}

void EditEngine::draw(const std::stop_token& stop) {
    lcut::MediaReader media;
    EditPainter painter;
    while (!stop.stop_requested()) {
        std::shared_ptr<const ldoc::Timeline> timeline;
        std::shared_ptr<const NestedTimelines> nested;
        Frame at = 0;
        QSize size;
        bool moving = false;
        {
            std::unique_lock lock(mutex_);
            if (!wake_.wait(lock, stop, [this] { return stale_ && !wanted_.empty(); }))
                return;
            stale_ = false;
            timeline = timeline_;
            nested = nested_;
            at = at_;
            moving = rate_ != 0.0;
            for (const auto& [viewer, wanted] : wanted_)
                if (wanted.width() > size.width())
                    size = wanted;
        }
        QImage image;
        const auto began = Clock::now();
        if (timeline) {
            // Never larger than what is delivered, and always exactly its shape.
            const double k = std::min({1.0, double(size.width()) / timeline->width,
                                       double(size.height()) / timeline->height});
            const int w = std::max(2, int(std::lround(timeline->width * k)));
            const int h = std::max(2, int(std::lround(timeline->height * k)));
            const double fps = timeline->fps.hz();
            lcut::Sources sources;
            sources.media = [&](const std::string& path, double seconds, int bw, int bh) {
                auto frame = media.frame(path, seconds, bw, bh);
                // Black would be taken for a picture that is black.
                return frame ? frame : offline_picture(timeline->width, timeline->height, bw, bh);
            };
            sources.drawn = [&](const ldoc::Clip& clip, Frame into, int bw, int bh) {
                return painter.draw(clip, into, fps, bw, bh);
            };
            sources.nested =
                [&](const std::string& path) -> std::shared_ptr<const ldoc::Timeline> {
                const auto it = nested->find(path);
                return it == nested->end() ? nullptr : it->second;
            };
            if (const auto made = lcut::render(*timeline, at, w, h, sources,
                                               {.exact_effects = !moving, .over_black = true}))
                image = QImage(made->px.data(), w, h, qsizetype(made->stride()),
                               QImage::Format_RGBA8888_Premultiplied)
                            .copy();
        }
        {
            const std::scoped_lock lock(mutex_);
            picture_ = std::move(image);
            picture_at_ = timeline ? at : -1;
            ++made_;
            took_ = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
        }
        emit pictureReady();
    }
}

void EditEngine::play(const std::stop_token& stop) {
    lcut::MediaReader media;
    lcut::Mixer mixer;
    std::uint64_t run = 0;
    std::int64_t next = 0;
    while (!stop.stop_requested()) {
        std::shared_ptr<const ldoc::Timeline> timeline;
        std::shared_ptr<const NestedTimelines> nested;
        double from = 0.0;
        double rate = 0.0;
        {
            std::unique_lock lock(mutex_);
            const auto due = [&] {
                if (rate_ == 0.0 || !timeline_ || std::abs(rate_) > kFastestHeard)
                    return false;
                return run != run_ || next <= heard() / kBlock + kAhead;
            };
            // Woken when the transport moves, and otherwise often enough to stay ahead.
            sound_wake_.wait_for(lock, stop, std::chrono::milliseconds(rate_ == 0.0 ? 500 : 5),
                                 due);
            if (stop.stop_requested())
                return;
            if (!due())
                continue;
            if (run != run_) {
                run = run_;
                next = heard() / kBlock;
                mixer.reset();
            }
            // Fallen behind: what should have been heard already is not worth making.
            next = std::max(next, heard() / kBlock);
            timeline = timeline_;
            nested = nested_;
            from = run_from_;
            rate = rate_;
        }
        lcut::Sources sources;
        sources.nested = [&](const std::string& path) -> std::shared_ptr<const ldoc::Timeline> {
            const auto it = nested->find(path);
            return it == nested->end() ? nullptr : it->second;
        };
        const double step = timeline->fps.hz() * rate / kRate;
        Block block;
        block.index = next;
        block.samples.resize(std::size_t(kBlock) * 2);
        mixer.mix(*timeline, from + double(next * kBlock) * step, step, block.samples, media,
                  sources, &block.levels);
        const std::scoped_lock lock(mutex_);
        if (run != run_)
            continue;
        ++next;
        ahead_.push_back(std::move(block));
        // Kept a little after it is heard, for the meters and for a card that runs late.
        while (!ahead_.empty() && ahead_.front().index < heard() / kBlock - 20)
            ahead_.pop_front();
    }
}

// ---- the viewer ------------------------------------------------------------------------------

EditViewer::EditViewer(QQuickItem* parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
}

EditViewer::~EditViewer() {
    if (engine_)
        engine_->want(this, {});
}

void EditViewer::itemChange(ItemChange change, const ItemChangeData& data) {
    QQuickItem::itemChange(change, data);
    if (change == ItemSceneChange && data.window && !edit_) {
        if (QQmlEngine* qml = qmlEngine(this))
            edit_ = qml->singletonInstance<Edit*>("MunkiCast", "Edit");
        if (!edit_)
            return;
        engine_ = edit_->engine();
        connect(engine_, &EditEngine::pictureReady, this, [this] {
            fresh_ = true;
            update();
            emit pictureChanged();
        });
        connect(edit_, &Edit::changed, this, [this] {
            ask();
            emit viewChanged();
        });
        connect(engine_, &QObject::destroyed, this, [this] { engine_ = nullptr; });
    }
    if (change == ItemVisibleHasChanged || change == ItemSceneChange)
        ask();
}

void EditViewer::geometryChange(const QRectF& now, const QRectF& was) {
    QQuickItem::geometryChange(now, was);
    ask();
    update();
    emit viewChanged();
}

void EditViewer::setZoom(double zoom) {
    if (zoom_ == zoom)
        return;
    zoom_ = zoom;
    if (zoom_ <= 0.0)
        pan_ = {};
    ask();
    update();
    emit viewChanged();
}

void EditViewer::setPan(const QPointF& pan) {
    if (pan_ == pan)
        return;
    pan_ = pan;
    update();
    emit viewChanged();
}

QSizeF EditViewer::timelineSize() const {
    const ldoc::Timeline* t = edit_ ? edit_->shown() : nullptr;
    return t ? QSizeF(t->width, t->height) : QSizeF(1920, 1080);
}

double EditViewer::shownScale() const {
    const QSizeF size = timelineSize();
    const double ratio = window() ? window()->effectiveDevicePixelRatio() : 1.0;
    return zoom_ > 0.0 ? zoom_ / ratio
                       : std::min(width() / size.width(), height() / size.height());
}

QRectF EditViewer::pictureRect() const {
    const QSizeF size = timelineSize() * shownScale();
    return {(width() - size.width()) / 2 + pan_.x(), (height() - size.height()) / 2 + pan_.y(),
            size.width(), size.height()};
}

int EditViewer::frame() const { return engine_ ? int(engine_->pictureFrame()) : -1; }

QColor EditViewer::colorAt(double x, double y) const {
    const QImage image = engine_ ? engine_->picture() : QImage{};
    if (image.isNull())
        return {};
    return image.pixelColor(std::clamp(int(x * image.width()), 0, image.width() - 1),
                            std::clamp(int(y * image.height()), 0, image.height() - 1));
}

void EditViewer::ask() {
    if (!engine_)
        return;
    const double ratio = window() ? window()->effectiveDevicePixelRatio() : 1.0;
    const QSizeF size = pictureRect().size() * ratio;
    // Nobody looking is nobody to draw for.
    engine_->want(this, isVisible() && window() ? size.toSize() : QSize{});
}

QSGNode* EditViewer::updatePaintNode(QSGNode* old, UpdatePaintNodeData*) {
    auto* node = static_cast<QSGImageNode*>(old);
    if (fresh_ || !node) {
        const QImage image = engine_ ? engine_->picture() : QImage{};
        if (image.isNull() || width() <= 0 || height() <= 0) {
            delete node;
            return nullptr;
        }
        if (!node) {
            node = window()->createImageNode();
            node->setOwnsTexture(true);
            node->setFiltering(QSGTexture::Linear);
        }
        node->setTexture(
            window()->createTextureFromImage(image, QQuickWindow::TextureIsOpaque));
        node->setSourceRect(QRectF(QPointF(0, 0), QSizeF(image.size())));
        fresh_ = false;
    }
    node->setRect(pictureRect());
    return node;
}

} // namespace munkicast::ui
