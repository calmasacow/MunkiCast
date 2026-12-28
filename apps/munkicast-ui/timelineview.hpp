// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QColor>
#include <QFont>
#include <QPointF>
#include <QQuickPaintedItem>
#include <QRectF>
#include <QTimer>
#include <QVariantList>

#include <ldoc/edits.hpp>

#include <optional>
#include <vector>

namespace munkicast::ui {

class ClipArt;
class Edit;

/// The lanes of the timeline: the ruler, the clips, and every gesture made on them.
///
/// Painted as one picture rather than an item per clip. A sequence is thousands of clips and a
/// zoom is a continuous gesture over all of them; an item tree that size is rebuilt on every
/// wheel notch, which is what makes a timeline feel heavy. The playhead is not in the picture:
/// it is an item over it, so playing moves one line and repaints nothing.
///
/// A gesture never edits. It asks `Edit` to show what would happen, on every movement, and to
/// make it happen on release -- see `Edit::preview`.
class TimelineView : public QQuickPaintedItem {
    Q_OBJECT
    QML_ELEMENT

    /// Pixels per frame.
    Q_PROPERTY(double scale READ zoom WRITE setZoom NOTIFY viewChanged)
    /// The frame at the left edge.
    Q_PROPERTY(double offset READ offset WRITE setOffset NOTIFY viewChanged)
    /// Where the playhead is, in this item's coordinates.
    Q_PROPERTY(double playheadX READ playheadX NOTIFY playheadMoved)
    /// How far the lanes reach, in frames: what the scroll bar scrolls over.
    Q_PROPERTY(double contentFrames READ contentFrames NOTIFY viewChanged)
    /// One entry per track for the headers beside the lanes: `{id, y, height, kind}`.
    Q_PROPERTY(QVariantList lanes READ lanes NOTIFY lanesChanged)
    /// Where the video tracks end and the audio tracks begin.
    Q_PROPERTY(double divider READ divider NOTIFY lanesChanged)
    Q_PROPERTY(int rulerHeight READ rulerHeight CONSTANT)
    /// What a drag is doing, to show beside the pointer: "+00:12".
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    Q_PROPERTY(QPointF pointer READ pointer NOTIFY statusChanged)
    Q_PROPERTY(bool showThumbnails MEMBER thumbnails_ WRITE setThumbnails NOTIFY optionsChanged)
    Q_PROPERTY(bool showWaveforms MEMBER waveforms_ WRITE setWaveforms NOTIFY optionsChanged)

public:
    /// What it is painted in, all of it out of the theme.
    struct Ink {
        QColor ground, lane, lane_line, grid, ruler, tick, text, dim, picked, outline, good, bad;
        QColor video, audio, title, generator, adjustment, compound, disabled;
    };

    explicit TimelineView(QQuickItem* parent = nullptr);

    void paint(QPainter* painter) override;
    void componentComplete() override;

    [[nodiscard]] double zoom() const { return scale_; }
    void setZoom(double scale);
    [[nodiscard]] double offset() const { return offset_; }
    void setOffset(double frame);
    [[nodiscard]] double playheadX() const;
    [[nodiscard]] double contentFrames() const;
    [[nodiscard]] QVariantList lanes() const;
    [[nodiscard]] double divider() const { return divider_; }
    [[nodiscard]] int rulerHeight() const { return kRuler; }
    [[nodiscard]] QString status() const { return status_; }
    [[nodiscard]] QPointF pointer() const { return pointer_; }
    void setThumbnails(bool on);
    void setWaveforms(bool on);

    /// Zoom about a point, keeping what is under it where it is.
    Q_INVOKABLE void zoomAbout(double factor, double x);
    Q_INVOKABLE void zoomToFit();
    /// Bring the playhead onto the screen if it is off it.
    Q_INVOKABLE void reveal();
    Q_INVOKABLE [[nodiscard]] double xOf(double frame) const { return (frame - offset_) * scale_; }
    Q_INVOKABLE [[nodiscard]] int frameAt(double x) const;
    /// Where a clip is drawn, for a menu, an editor over it, or a check to click on.
    Q_INVOKABLE [[nodiscard]] QRectF clipRect(const QString& clip) const;
    /// The track under a height, or an empty string.
    Q_INVOKABLE [[nodiscard]] QString trackAt(double y) const;

    // ---- things carried in from another panel --------------------------------------------

    /// Show what letting go here would do. `payload` is empty for a clip out of the pool or
    /// the Source viewer, or a row of the effects library.
    Q_INVOKABLE void hoverDrop(double x, double y, const QVariantMap& payload, bool inserting);
    Q_INVOKABLE bool drop(double x, double y, const QVariantMap& payload, bool inserting);
    Q_INVOKABLE void leaveDrop();

    static constexpr int kRuler = 36;

signals:
    void viewChanged();
    void lanesChanged();
    void playheadMoved();
    void statusChanged();
    void optionsChanged();
    /// The right button: `what` is "clip", "transition", "gap", "track", "marker" or "ruler".
    void menuRequested(const QString& what, const QString& id, double x, double y);
    void clipDoubleClicked(const QString& id);

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void mouseUngrabEvent() override;
    void keyPressEvent(QKeyEvent* event) override;
    void hoverMoveEvent(QHoverEvent* event) override;
    void hoverLeaveEvent(QHoverEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void geometryChange(const QRectF& now, const QRectF& before) override;

private:
    struct Lane {
        /// Good only until the document changes; `id` and `kind` are good for longer, which is
        /// what telling whether anything moved needs.
        const ldoc::Track* track = nullptr;
        ldoc::Id id;
        ldoc::TrackKind kind = ldoc::TrackKind::Video;
        double y = 0.0;
        double height = 0.0;
        /// Counted from one within its kind.
        int number = 0;
    };
    enum class Grab {
        None, Scrub, Pan, Divider, Clips, Edges, Slip, Slide, Marquee, Range,
        FadeIn, FadeOut, Volume, Marker, TransitionLength,
    };
    struct Hit {
        const Lane* lane = nullptr;
        const ldoc::Clip* clip = nullptr;
        Grab grab = Grab::None;
        /// The edges a trim here would take hold of.
        bool outgoing = false;
        bool incoming = false;
        ldoc::Frame cut = 0;
        /// The clip whose transition is under the pointer.
        ldoc::Id transition;
        /// Which end of it: -1, +1, or 0 for its middle.
        int side = 0;
    };

    void layOut();
    void placeLanes();
    [[nodiscard]] Hit hit(const QPointF& at) const;
    [[nodiscard]] const Lane* laneAt(double y) const;
    [[nodiscard]] static double heightOf(const ldoc::Track& track);
    /// The nearest thing worth lining up with, or the frame itself. `moving` are the clips
    /// that are on the move, which nothing lines up with.
    /// Where a thing `length` long goes when it is let go at `x`.
    [[nodiscard]] ldoc::Frame dropFrame(double x, ldoc::Frame length);
    [[nodiscard]] ldoc::Frame snapped(double frame, const std::vector<ldoc::Id>& moving,
                                      bool playhead = true);
    void setCursorFor(const Hit& hit, Qt::KeyboardModifiers modifiers);
    [[nodiscard]] std::vector<ldoc::Id> edgeClips() const;
    [[nodiscard]] ldoc::Frame clipFrame(double x) const;
    void begin(const Hit& hit, QMouseEvent* event);
    void drag(const QPointF& at, Qt::KeyboardModifiers modifiers);
    void finish();
    void setStatus(const QString& text);
    void setDivider(double y);
    [[nodiscard]] QRectF rectOf(const Lane& lane, const ldoc::Clip& clip) const;
    [[nodiscard]] double levelY(const QRectF& body, double db) const;
    [[nodiscard]] double levelAt(const QRectF& body, double y) const;

    void paintRuler(QPainter& p);
    void paintLane(QPainter& p, const Lane& lane);
    void paintClip(QPainter& p, const Lane& lane, const ldoc::Clip& clip,
                   const ldoc::Clip* previous_clip);
    void paintPictures(QPainter& p, const ldoc::Clip& clip, const QRectF& body);
    void paintWave(QPainter& p, const ldoc::Clip& clip, const QRectF& body,
                   const QColor& colour);
    void paintTransition(QPainter& p, const Lane& lane, const ldoc::Clip& clip);
    void paintEdges(QPainter& p, const Lane& lane);

    Edit* edit_ = nullptr;
    ClipArt* art_ = nullptr;
    double scale_ = 2.0;
    double offset_ = 0.0;
    double divider_ = 0.0;
    /// Where the operator put the divider, as a share of the height, once they have.
    std::optional<double> divider_share_;
    double video_scroll_ = 0.0;
    double audio_scroll_ = 0.0;
    Ink ink_;
    std::vector<Lane> lanes_;
    bool thumbnails_ = true;
    bool waveforms_ = true;

    Grab grab_ = Grab::None;
    QPointF pressed_;
    QPointF pointer_;
    Qt::KeyboardModifiers modifiers_;
    bool moved_ = false;
    double grab_offset_ = 0.0;
    double grab_scroll_ = 0.0;
    ldoc::Frame grab_frame_ = 0;
    ldoc::Id grab_clip_;
    ldoc::Id grab_track_;
    int grab_lane_ = 0;
    ldoc::TrackKind grab_kind_ = ldoc::TrackKind::Video;
    double grab_value_ = 0.0;
    int grab_side_ = 0;
    bool reduce_on_release_ = false;
    std::vector<ldoc::Id> grab_selection_;
    std::vector<ldoc::Id> copies_;
    QString grab_marker_;
    QRectF marquee_;
    std::optional<ldoc::Frame> snap_line_;
    ldoc::Id hovered_;
    QString status_;
    QTimer edge_scroll_;
    QFont font_10_;
    QFont font_10_bold_;
    QFont font_9_bold_;
    QFont font_8_bold_;
};

} // namespace munkicast::ui
