// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "editpaint.hpp"

#include <lcut/mix.hpp>
#include <ldoc/subdocument.hpp>

#include <QImage>
#include <QObject>
#include <QQuickItem>
#include <QSize>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

class QThread;

namespace munkicast::ui {

/// The picture and the sound under the Edit page's playhead.
///
/// `Edit` says where it is and how fast it is going; this keeps up. Pictures are made on a
/// thread of their own, and only the newest one asked for is ever made: a playhead dragged
/// faster than a frame can be drawn skips frames rather than falling behind. Sound is mixed a
/// tenth of a second ahead on another, and thrown away when the transport does something else.
class EditEngine : public QObject {
    Q_OBJECT
public:
    using Clock = std::chrono::steady_clock;

    explicit EditEngine(QObject* parent = nullptr);
    ~EditEngine() override;

    /// What is being looked at. `nested` holds the timelines inside its compound clips.
    void setTimeline(std::shared_ptr<const ldoc::Timeline> timeline, NestedTimelines nested);
    /// Show the picture at a frame.
    void show(ldoc::Frame at);

    /// Sound from a place on the timeline, `rate` times its speed, as of now. Zero stops it.
    void run(ldoc::Frame from, double rate);
    void setVolume(double volume);

    /// How large a viewer wants its pictures. The largest asked for is what is made.
    void want(const QObject* viewer, const QSize& size);

    [[nodiscard]] QImage picture() const;
    [[nodiscard]] ldoc::Frame pictureFrame() const;
    /// How many pictures have been made, for a check to see that they are being.
    [[nodiscard]] int made() const;
    /// How long the last took.
    [[nodiscard]] double milliseconds() const;

    /// The loudest each track, and then the master, has been since this was last asked. In the
    /// order of the timeline's tracks; empty when nothing is running.
    [[nodiscard]] std::vector<lcut::Level> levels();

signals:
    void pictureReady();

private:
    struct Block {
        std::int64_t index = 0;
        std::vector<float> samples;
        std::vector<lcut::Level> levels;
    };
    class Speaker;
    friend class Speaker;

    void draw(const std::stop_token& stop);
    void play(const std::stop_token& stop);
    /// The sample that ought to be heard now, counted from where the run began.
    [[nodiscard]] std::int64_t heard() const;

    mutable std::mutex mutex_;
    std::condition_variable_any wake_;
    std::shared_ptr<const ldoc::Timeline> timeline_;
    std::shared_ptr<const NestedTimelines> nested_;
    ldoc::Frame at_ = 0;
    bool stale_ = false;
    std::map<const QObject*, QSize> wanted_;
    QImage picture_;
    ldoc::Frame picture_at_ = -1;
    int made_ = 0;
    double took_ = 0.0;

    double rate_ = 0.0;
    double run_from_ = 0.0;
    std::uint64_t run_ = 0;
    Clock::time_point run_began_;
    std::deque<Block> ahead_;
    std::int64_t metered_ = 0;
    std::condition_variable_any sound_wake_;

    QThread* sound_ = nullptr;
    Speaker* speaker_ = nullptr;
    std::jthread painter_;
    std::jthread mixer_;
};

/// A viewer: the engine's picture, fitted or at a scale, in the middle of itself.
class EditViewer : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    /// 0 fits the picture to the viewer; anything else is that many screen pixels to a
    /// timeline pixel.
    Q_PROPERTY(double zoom MEMBER zoom_ WRITE setZoom NOTIFY viewChanged)
    Q_PROPERTY(QPointF pan MEMBER pan_ WRITE setPan NOTIFY viewChanged)
    /// Where the picture is, in this item.
    Q_PROPERTY(QRectF pictureRect READ pictureRect NOTIFY viewChanged)
    /// The scale it is shown at: 1 is a screen pixel to a timeline pixel.
    Q_PROPERTY(double shownScale READ shownScale NOTIFY viewChanged)
    /// The timeline frame of the picture on screen, or -1.
    Q_PROPERTY(int frame READ frame NOTIFY pictureChanged)
public:
    explicit EditViewer(QQuickItem* parent = nullptr);
    ~EditViewer() override;

    void setZoom(double zoom);
    void setPan(const QPointF& pan);
    [[nodiscard]] QRectF pictureRect() const;
    [[nodiscard]] double shownScale() const;
    [[nodiscard]] int frame() const;
    /// The colour of a pixel of the picture, both 0 to 1, for a check.
    Q_INVOKABLE [[nodiscard]] QColor colorAt(double x, double y) const;

signals:
    void viewChanged();
    void pictureChanged();

protected:
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override;
    void geometryChange(const QRectF& now, const QRectF& was) override;
    void itemChange(ItemChange change, const ItemChangeData& data) override;

private:
    void ask();
    [[nodiscard]] QSizeF timelineSize() const;

    class Edit* edit_ = nullptr;
    EditEngine* engine_ = nullptr;
    double zoom_ = 0.0;
    QPointF pan_;
    bool fresh_ = true;
};

} // namespace munkicast::ui
