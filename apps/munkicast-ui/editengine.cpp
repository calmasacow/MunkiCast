// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "editengine.hpp"

#include "edit.hpp"
#include "sharedpicture.hpp"

#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSink>
#include <QFont>
#include <QIODevice>
#include <QMediaDevices>
#include <QPainter>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QThread>
#include <QVideoFrame>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <lcut/gpu.hpp>
#include <lcut/media.hpp>
#include <lcut/render.hpp>
#include <utility>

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
/// Pictures drawn ahead of the one showing while it plays: a file opened at a cut or at the start
/// of a transition takes as long as several frames last, and this is what is shown meanwhile.
constexpr double kAheadSeconds = 0.4;
constexpr std::size_t kAheadBytes = 160ULL * 1024 * 1024;
/// How long it has to be parked for before the next few are drawn, so that Play starts at once.
constexpr std::chrono::milliseconds kSettled{150};
/// How long nobody has to be looking for the files and the card to be let go of.
constexpr std::chrono::seconds kIdle{5};

/// Have the shots that start in the next couple of seconds opened by the time they do.
void expect(lcut::MediaReader& media, const ldoc::Timeline& t, Frame at, double rate) {
    if (rate <= 0.0)
        return;
    const double fps = t.fps.hz();
    const Frame until = at + Frame(std::ceil(2.0 * fps * std::min(rate, 4.0)));
    for (const ldoc::Track& track : t.tracks) {
        if (track.kind != ldoc::TrackKind::Video || !track.enabled)
            continue;
        for (const ldoc::Clip& c : track.clips) {
            const Frame from = c.start - (c.transition.real() ? c.transition.lead() : 0);
            if (from <= at || from > until || !c.enabled || !c.is_media())
                continue;
            // A cut through a shot that goes on is read straight across.
            const double at_cut = c.media_at(from);
            if (std::ranges::any_of(track.clips, [&](const ldoc::Clip& before) {
                    return before.end() == c.start && before.source == c.source &&
                           std::abs(before.media_at(from) - at_cut) < 1.5;
                }))
                continue;
            media.expect(c.source, std::max(0.0, at_cut) / fps,
                         double(from - at) < fps * std::max(1.0, rate));
        }
    }
}

/// What is shown for a file that cannot be read: red, and saying so.
lcut::ImagePtr offline_picture(int width, int height, int box_w, int box_h) {
    const double k = std::min(double(box_w) / width, double(box_h) / height);
    const int w = std::max(2, int(std::lround(width * k)));
    const int h = std::max(2, int(std::lround(height * k)));
    auto out = std::make_shared<lcut::Image>(w, h);
    out->opaque = true;
    QImage canvas(out->px.data(), w, h, qsizetype(out->stride()),
                  QImage::Format_RGBA8888_Premultiplied);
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

QAudioDevice speaker_by_id(const QString& id) {
    if (!id.isEmpty())
        for (const QAudioDevice& there : QMediaDevices::audioOutputs())
            if (QString::fromUtf8(there.id()) == id)
                return there;
    // One that has been unplugged is not a reason for silence.
    return QMediaDevices::defaultAudioOutput();
}

/// Hands the blocks mixed to the sound card, on a thread nothing else waits on.
class EditEngine::Speaker : public QIODevice {
  public:
    explicit Speaker(EditEngine& engine) : engine_(engine) {}

    void begin() {
        if (sink_ || volume_ <= 0.0)
            return;
        const QAudioDevice device = speaker_by_id(wanted_);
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

    void setDevice(const QString& id, bool running) {
        if (id == wanted_)
            return;
        wanted_ = id;
        end();
        if (running)
            begin();
    }

    void setVolume(double volume) {
        volume_ = volume;
        if (volume_ <= 0.0)
            end();
        else if (sink_)
            sink_->setVolume(volume_);
    }

    bool isSequential() const override { return true; }

    qint64 bytesAvailable() const override { return kRate / 10 * 8 + QIODevice::bytesAvailable(); }

  protected:
    qint64 readData(char* data, qint64 size) override {
        const qint64 count = size / 8;
        auto* out = reinterpret_cast<float*>(data);
        std::fill_n(out, count * 2, 0.0F);
        const std::scoped_lock lock(engine_.mutex_);
        if (engine_.rate_ == 0.0)
            return count * 8;
        // What is put in now is heard after what the card already holds.
        const std::int64_t held = sink_ ? (sink_->bufferSize() - sink_->bytesFree()) / 8 : 0;
        const std::int64_t due = engine_.heard() + held;
        if (run_ != engine_.run_ || std::abs(due - next_) > kRate * 6 / 100) {
            run_ = engine_.run_;
            next_ = due;
        }
        for (const Block& block : engine_.ahead_) {
            const std::int64_t from = std::max(next_, block.index * kBlock);
            const std::int64_t to =
                std::min<std::int64_t>(next_ + count, (block.index + 1) * kBlock);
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
    QString wanted_;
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
        restart();
    }
    wake_.notify_all();
}

void EditEngine::restart() {
    stale_ = true;
    settled_ = false;
    ready_.clear();
    next_ = at_;
    ++drawing_;
}

void EditEngine::show(Frame at) {
    bool shown = false;
    {
        const std::scoped_lock lock(mutex_);
        if (at_ == at)
            return;
        const bool back = rate_ != 0.0 && later(at_, at);
        at_ = at;
        // Moved back while it ran: what was drawn ahead is ahead of somewhere else.
        if (rate_ == 0.0 || back)
            restart();
        // The latest that is due. Later ones wait their turn, and earlier ones have missed it.
        while (!ready_.empty() && !later(ready_.front().at, at_)) {
            picture_ = std::move(ready_.front().picture);
            picture_at_ = ready_.front().at;
            ready_.pop_front();
            shown = true;
        }
    }
    wake_.notify_all();
    if (shown)
        emit pictureReady();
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
        restart();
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
        // Coming to rest, the picture is made again as well as it can be. Setting off, the ones
        // to come are drawn from here, unless they were while it was parked.
        if (rate != 1.0 || at_ != from || !settled_) {
            if (rate != 0.0)
                at_ = from;
            restart();
        }
    }
    wake_.notify_all();
    sound_wake_.notify_all();
    QMetaObject::invokeMethod(speaker_,
                              [s = speaker_, rate] { rate != 0.0 ? s->begin() : s->end(); });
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

void EditEngine::setSpeaker(const QString& id) {
    const bool running = [&] {
        const std::scoped_lock lock(mutex_);
        return rate_ != 0.0;
    }();
    QMetaObject::invokeMethod(speaker_,
                              [s = speaker_, id, running] { s->setDevice(id, running); });
}

std::int64_t EditEngine::heard() const {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - run_began_).count() *
           (kRate / 1000) / 1'000'000;
}

bool EditEngine::later(Frame a, Frame b) const {
    return rate_ < 0.0 ? a < b : a > b;
}

bool EditEngine::room() const {
    if (!timeline_ || next_ < 0 || next_ >= std::max<Frame>(timeline_->duration(), 1))
        return false;
    const auto each = picture_ ? picture_->stride() * std::size_t(picture_->height) : 1;
    const auto most =
        std::min(std::size_t(timeline_->fps.hz() * kAheadSeconds), kAheadBytes / each);
    return ready_.size() < std::max<std::size_t>(2, most);
}

lcut::ImagePtr EditEngine::picture(Frame* at) const {
    const std::scoped_lock lock(mutex_);
    if (at)
        *at = picture_at_;
    return picture_;
}

QImage in_memory(const lcut::ImagePtr& picture) {
    if (!picture)
        return {};
    lcut::ImagePtr from = picture;
    if (from->px.empty()) {
        // For a window that cannot show what is on the card, and for whoever wants a colour.
        static std::mutex one;
        static std::shared_ptr<lcut::Gpu> reader;
        const std::scoped_lock lock(one);
        if (!reader)
            reader = lcut::Gpu::open();
        auto copy = std::make_shared<lcut::Image>(*picture);
        if (!reader || !reader->finish(*copy, true)) {
            reader.reset();
            return {};
        }
        from = std::move(copy);
    }
    // Shares `from` rather than copying it.
    auto* holder = new lcut::ImagePtr(from);
    return {from->px.data(),
            from->width,
            from->height,
            qsizetype(from->stride()),
            QImage::Format_RGBA8888_Premultiplied,
            [](void* ptr) { delete static_cast<lcut::ImagePtr*>(ptr); },
            holder};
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
    std::shared_ptr<lcut::Gpu> gpu;
    std::unique_ptr<lcut::MediaReader> media;
    bool with_card = true;
    EditPainter painter;
    while (!stop.stop_requested()) {
        std::shared_ptr<const ldoc::Timeline> timeline;
        std::shared_ptr<const NestedTimelines> nested;
        Frame at = 0;
        QSize size;
        bool moving = false;
        double rate = 0.0;
        std::uint64_t drawing = 0;
        {
            std::unique_lock lock(mutex_);
            const auto due = [&] {
                return !wanted_.empty() && (stale_ || ((rate_ != 0.0 || settled_) && room()));
            };
            const bool resting = gpu && rate_ == 0.0 && !settled_ && !wanted_.empty();
            if (!wake_.wait_for(lock, stop, resting ? kSettled : kIdle, due)) {
                if (stop.stop_requested())
                    return;
                if (resting) {
                    settled_ = true;
                } else if (wanted_.empty() && media) {
                    // Nobody has looked for a while. A show or a game may want the card's memory.
                    ready_.clear();
                    lock.unlock();
                    media.reset();
                    gpu.reset();
                }
                continue;
            }
            const bool ahead = !stale_;
            stale_ = false;
            timeline = timeline_;
            nested = nested_;
            rate = rate_;
            moving = rate != 0.0 || ahead;
            // One whose time has gone is not worth making.
            if (!moving || later(at_, next_))
                next_ = at_;
            at = next_;
            // Faster than its own speed there are more frames than can be seen. Those that will
            // not be are not drawn.
            next_ += Frame(std::copysign(std::max(1.0, std::round(std::abs(rate_))), rate_));
            drawing = drawing_;
            for (const auto& [viewer, wanted] : wanted_)
                if (wanted.width() > size.width())
                    size = wanted;
        }
        lcut::ImagePtr image;
        const auto began = Clock::now();
        if (!media) {
            gpu = with_card ? lcut::Gpu::open() : nullptr;
            media = std::make_unique<lcut::MediaReader>(gpu);
        }
        if (timeline) {
            media->next_picture();
            // Never larger than what is delivered, and always exactly its shape.
            const double k = std::min({1.0, double(size.width()) / timeline->width,
                                       double(size.height()) / timeline->height});
            const int w = std::max(2, int(std::lround(timeline->width * k)));
            const int h = std::max(2, int(std::lround(timeline->height * k)));
            const double fps = timeline->fps.hz();
            lcut::Sources sources;
            sources.media = [&](const std::string& path, double seconds, int bw, int bh) {
                auto frame = media->frame(path, seconds, bw, bh);
                // Black would be taken for a picture that is black.
                return frame ? frame : offline_picture(timeline->width, timeline->height, bw, bh);
            };
            sources.drawn = [&](const ldoc::Clip& clip, Frame into, int bw, int bh) {
                return painter.draw(clip, into, fps, bw, bh);
            };
            sources.nested = [&](const std::string& path) -> std::shared_ptr<const ldoc::Timeline> {
                const auto it = nested->find(path);
                return it == nested->end() ? nullptr : it->second;
            };
            if (moving)
                expect(*media, *timeline, at, rate == 0.0 ? 1.0 : rate);
            const auto render = [&] {
                // The card is quick enough to do effects as they will be delivered all the time.
                return lcut::render(*timeline, at, w, h, sources,
                                    {.exact_effects = !moving || gpu, .gpu = gpu.get()});
            };
            image = render();
            if (gpu && gpu->failed()) {
                // It has given up, and said why. The processor does it from here on. Pictures
                // already drawn that are only on the card are let go of with it.
                painter = {};
                media = std::make_unique<lcut::MediaReader>();
                gpu.reset();
                with_card = false;
                image = render();
            }
        }
        {
            const std::scoped_lock lock(mutex_);
            ++made_;
            took_ = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
            if (moving && timeline && later(at, at_)) {
                // Early. Kept for its time, unless what it is a picture of has changed.
                if (drawing == drawing_)
                    ready_.push_back({at, std::move(image)});
                continue;
            }
            picture_ = std::move(image);
            picture_at_ = timeline ? at : -1;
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
        connect(edit_, &Edit::transportChanged, this, [this] {
            if (edit_->playing())
                update();
        });
    }
    if (change == ItemSceneChange) {
        disconnect(refresh_);
        allow_shared_pictures(data.window);
        // The playhead is moved as each screenful is put together, not only by the clock. A timer
        // out of step with the screen puts two frames in one screenful and none in the next.
        if (data.window)
            refresh_ = connect(data.window, &QQuickWindow::afterAnimating, this, [this] {
                if (!edit_ || !isVisible() || !edit_->playing())
                    return;
                edit_->screenful();
                update();
            });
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
    return zoom_ > 0.0 ? zoom_ / ratio : std::min(width() / size.width(), height() / size.height());
}

QRectF EditViewer::pictureRect() const {
    const QSizeF size = timelineSize() * shownScale();
    return {(width() - size.width()) / 2 + pan_.x(), (height() - size.height()) / 2 + pan_.y(),
            size.width(), size.height()};
}

int EditViewer::frame() const {
    return engine_ ? int(engine_->pictureFrame()) : -1;
}

QColor EditViewer::colorAt(double x, double y) const {
    const QImage image = engine_ ? in_memory(engine_->picture()) : QImage{};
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
    auto* node = static_cast<PictureNode*>(old);
    if (fresh_ || !node) {
        Frame at = -1;
        const lcut::ImagePtr picture = engine_ ? engine_->picture(&at) : nullptr;
        if (!picture || width() <= 0 || height() <= 0) {
            delete node;
            return nullptr;
        }
        if (!node)
            node = new PictureNode(window());
        if (!picture->px.empty() || !node->show(picture)) {
            const QImage image = in_memory(picture);
            if (image.isNull()) {
                delete node;
                return nullptr;
            }
            node->show(image);
        }
        fresh_ = false;
        emit presented(int(at));
    }
    node->place(pictureRect());
    return node;
}

// ---- how fast it is really going -------------------------------------------------------------

PlaybackMeter::PlaybackMeter(QQuickItem* parent) : QQuickItem(parent) {
    timer_.setInterval(200);
    connect(&timer_, &QTimer::timeout, this, &PlaybackMeter::measure);
    connect(this, &PlaybackMeter::changed, this, [this] {
        if (watched_rate_ == rate_ && watched_target_ == target_)
            return;
        watched_rate_ = rate_;
        watched_target_ = target_;
        shown_.clear();
        lost_ = 0;
        fps_ = target();
        rate_ != 0.0 ? timer_.start() : timer_.stop();
        emit measured();
    });
}

double PlaybackMeter::target() const {
    return target_ * std::min(1.0, rate_ == 0.0 ? 1.0 : std::abs(rate_));
}

void PlaybackMeter::setViewer(EditViewer* viewer) {
    if (viewer_ == viewer)
        return;
    if (viewer_)
        disconnect(viewer_, nullptr, this, nullptr);
    viewer_ = viewer;
    if (viewer_)
        connect(viewer_, &EditViewer::presented, this, &PlaybackMeter::saw);
    emit changed();
}

void PlaybackMeter::setSink(QVideoSink* sink) {
    if (sink_ == sink)
        return;
    if (sink_)
        disconnect(sink_, nullptr, this, nullptr);
    sink_ = sink;
    if (sink_)
        connect(sink_, &QVideoSink::videoFrameChanged, this, [this](const QVideoFrame& frame) {
            if (frame.isValid() && frame.startTime() >= 0)
                came_ = int(std::lround(double(frame.startTime()) / 1e6 * target_));
        });
    emit changed();
}

void PlaybackMeter::itemChange(ItemChange change, const ItemChangeData& data) {
    QQuickItem::itemChange(change, data);
    if (change != ItemSceneChange)
        return;
    disconnect(refresh_);
    // A player says when a frame arrives, not when it is seen: two in one screenful are one.
    if (data.window)
        refresh_ = connect(data.window, &QQuickWindow::afterAnimating, this, [this] {
            if (came_ >= 0)
                saw(std::exchange(came_, -1));
        });
}

void PlaybackMeter::saw(int frame) {
    if (rate_ == 0.0 || target_ <= 0.0 || (!shown_.empty() && shown_.back().frame == frame))
        return;
    // The wrong way, or further than it could have run, is a jump and not frames lost.
    if (!shown_.empty()) {
        const double went = (frame - shown_.back().frame) / rate_;
        if (went < 0.0 || went > target_ * 2.0)
            shown_.clear();
    }
    shown_.push_back({Clock::now(), frame});
}

void PlaybackMeter::measure() {
    const auto now = Clock::now();
    while (shown_.size() > 1 && now - shown_[0].when > std::chrono::seconds(1))
        shown_.pop_front();
    if (shown_.size() < 2 && (shown_.empty() || now - shown_[0].when < std::chrono::seconds(1)))
        return;
    // How many there were to see, by their numbers and not by the clock, so that a screen that
    // is a little early or late is not a frame lost. None at all lately is the clock's to say.
    double due =
        std::abs(shown_.back().frame - shown_.front().frame) / std::max(1.0, std::abs(rate_));
    const double since = std::chrono::duration<double>(now - shown_.back().when).count() * target();
    if (since > 2.0)
        due += std::floor(since) - 1.0;
    const double seen = double(shown_.size()) - 1.0;
    lost_ = std::max(0, int(std::lround(due - seen)));
    fps_ = lost_ == 0 ? target() : target() * seen / due;
    emit measured();
}

} // namespace munkicast::ui
