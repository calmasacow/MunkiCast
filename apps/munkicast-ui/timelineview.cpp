// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelineview.hpp"

#include "clipart.hpp"
#include "edit.hpp"
#include "editconvert.hpp"
#include "theme.hpp"

#include <QCursor>
#include <QFileInfo>
#include <QHoverEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace munkicast::ui {
namespace {

using ldoc::Edge;
using ldoc::Frame;
using ldoc::Id;
using ldoc::Timeline;
using ldoc::TrackKind;

constexpr double kVideoHeight = 76.0;
constexpr double kAudioHeight = 54.0;
/// Between the picture and the sound: the bar that is dragged to give one more room.
constexpr double kSplit = 5.0;
/// The strip along the bottom of a video clip that its name is written on.
constexpr double kNameBar = 16.0;
constexpr double kEdgeSlack = 7.0;
constexpr double kMinScale = 0.002;
constexpr double kMaxScale = 60.0;

/// So much of `b` in `a`: 0 is all `a`, 1 is all `b`.
QColor mixed(const QColor& a, const QColor& b, double share) {
    const auto part = [share](int x, int y) { return int(std::lround(x + (y - x) * share)); };
    return QColor(part(a.red(), b.red()), part(a.green(), b.green()), part(a.blue(), b.blue()));
}

QColor faint(QColor colour, int alpha) {
    colour.setAlpha(alpha);
    return colour;
}

QColor rgb(std::uint32_t packed) { return QColor::fromRgb(QRgb(packed & 0xFFFFFF)); }

QColor colour_of(const TimelineView::Ink& ink, const ldoc::Clip& clip, const ldoc::Track& track) {
    if (!clip.enabled || !track.enabled)
        return ink.disabled;
    if (clip.color)
        return rgb(clip.color);
    if (track.color)
        return rgb(track.color);
    if (clip.generator == "timeline")
        return ink.compound;
    if (track.kind == TrackKind::Audio)
        return ink.audio;
    if (clip.generator == "text" || clip.generator == "graphic")
        return ink.title;
    if (clip.generator == "adjustment")
        return ink.adjustment;
    if (!clip.is_media())
        return ink.generator;
    return ink.video;
}

/// Round a clip, on whole pixels.
QRectF outline(const QRectF& whole) {
    const double left = std::round(whole.left());
    return QRectF(left, whole.top(), std::max(1.0, std::round(whole.right()) - left - 1.0),
                  whole.height() - 1.0);
}

QFont small_font(int pixels, bool bold = false) {
    QFont font;
    font.setPixelSize(pixels);
    font.setBold(bold);
    return font;
}

} // namespace

TimelineView::TimelineView(QQuickItem* parent) : QQuickPaintedItem(parent) {
    font_10_ = small_font(10);
    font_10_bold_ = small_font(10, true);
    font_9_bold_ = small_font(9, true);
    font_8_bold_ = small_font(8, true);
    setAcceptedMouseButtons(Qt::LeftButton | Qt::RightButton | Qt::MiddleButton);
    setAcceptHoverEvents(true);
    setClip(true);
    // The picture covers everything, so there is nothing behind it to be blended with.
    setOpaquePainting(true);
    edge_scroll_.setInterval(30);
    connect(&edge_scroll_, &QTimer::timeout, this, [this] {
        // Held against an edge, the timeline comes to the pointer.
        const double past = pointer_.x() < 24.0           ? pointer_.x() - 24.0
                            : pointer_.x() > width() - 24.0 ? pointer_.x() - width() + 24.0
                                                          : 0.0;
        if (past == 0.0)
            return;
        setOffset(offset_ + past / scale_ * 0.6);
        drag(pointer_, modifiers_);
    });
}

void TimelineView::componentComplete() {
    QQuickPaintedItem::componentComplete();
    QQmlEngine* engine = qmlEngine(this);
    if (!engine)
        return;
    edit_ = engine->singletonInstance<Edit*>("MunkiCast", "Edit");
    art_ = engine->singletonInstance<ClipArt*>("MunkiCast", "ClipArt");
    if (!edit_)
        return;
    if (auto* theme = engine->singletonInstance<Theme*>("MunkiCast", "Theme")) {
        const auto dip = [this, theme] {
            const QVariantMap c = theme->colors();
            const auto of = [&c](const char* role) {
                return c.value(QLatin1String(role)).value<QColor>();
            };
            ink_.ground = of("window");
            ink_.lane = of("panelBackground");
            ink_.lane_line = of("divider");
            ink_.ruler = of("panelHeader");
            ink_.text = of("text");
            ink_.dim = of("textMuted");
            ink_.tick = mixed(ink_.ruler, ink_.dim, 0.6);
            ink_.grid = mixed(ink_.lane, ink_.text, 0.06);
            ink_.picked = of("accent");
            // Not the accent alone: that is what the video clips are dyed with.
            ink_.outline = mixed(ink_.text, ink_.picked, 0.15);
            ink_.good = of("good");
            ink_.bad = of("error");
            // One of the theme's colours for each kind of thing a clip can be, let down with the
            // background so that a full timeline does not shout over the pictures in it.
            const auto cloth = [this](const QColor& dye) { return mixed(ink_.ground, dye, 0.55); };
            ink_.video = cloth(ink_.picked);
            ink_.audio = cloth(ink_.good);
            ink_.title = cloth(of("warning"));
            ink_.generator = cloth(mixed(ink_.picked, ink_.bad, 0.5));
            ink_.compound = cloth(mixed(ink_.picked, ink_.good, 0.5));
            ink_.adjustment = cloth(ink_.dim);
            ink_.disabled = mixed(ink_.ground, ink_.dim, 0.35);
            update();
        };
        connect(theme, &Theme::changed, this, dip);
        dip();
    }
    const auto redraw = [this] {
        layOut();
        update();
    };
    connect(edit_, &Edit::changed, this, redraw);
    connect(edit_, &Edit::previewChanged, this, redraw);
    connect(edit_, &Edit::selectionChanged, this, [this] { update(); });
    connect(edit_, &Edit::playheadChanged, this, [this] {
        // Playing past the edge turns the page, so the playhead is never chased off screen.
        if (edit_->playing()) {
            const double x = playheadX();
            if (x > width() || x < 0.0)
                setOffset(edit_->rate() > 0.0 ? edit_->playhead()
                                              : edit_->playhead() - width() / scale_);
        }
        emit playheadMoved();
    });
    connect(edit_, &Edit::viewRequested, this, [this](const QString& what) {
        const double x = playheadX();
        const double about = x >= 0.0 && x <= width() ? x : width() / 2.0;
        if (what == QLatin1String("zoom-in"))
            zoomAbout(1.4, about);
        else if (what == QLatin1String("zoom-out"))
            zoomAbout(1.0 / 1.4, about);
        else if (what == QLatin1String("zoom-fit"))
            zoomToFit();
        else if (what == QLatin1String("reveal"))
            reveal();
    });
    if (art_)
        connect(art_, &ClipArt::ready, this, [this] { update(); });
    layOut();
}

// ---- where things are ------------------------------------------------------------------------

double TimelineView::heightOf(const ldoc::Track& track) {
    if (track.height > 0)
        return track.height;
    return track.kind == TrackKind::Audio ? kAudioHeight : kVideoHeight;
}

void TimelineView::layOut() {
    // Compare the lane layout directly instead of allocating two QVariantLists on every drag
    // movement.
    const std::vector<Lane> before = lanes_;
    const double split = divider_;
    placeLanes();
    bool same = (divider_ == split) && (lanes_.size() == before.size());
    for (std::size_t i = 0; same && i < lanes_.size(); ++i) {
        same = lanes_[i].id == before[i].id && lanes_[i].kind == before[i].kind &&
               lanes_[i].y == before[i].y && lanes_[i].height == before[i].height &&
               lanes_[i].number == before[i].number;
    }
    if (!same)
        emit lanesChanged();
}

void TimelineView::placeLanes() {
    lanes_.clear();
    const Timeline* t = edit_ ? edit_->shown() : nullptr;
    if (!t)
        return;
    double video = 0.0;
    double audio = 0.0;
    for (const ldoc::Track& track : t->tracks)
        (track.kind == TrackKind::Audio ? audio : video) += heightOf(track);

    // Picture and sound meet at the divider and grow away from it. Until it has been moved it
    // sits so that both halves show as much of themselves as they can.
    const double room = std::max(0.0, height() - kRuler - kSplit);
    double above = divider_share_ ? *divider_share_ * room
                   : video + audio <= room ? std::max(video, room - audio - (room - video - audio) / 2)
                                           : room * std::clamp(video / (video + audio), 0.35, 0.65);
    above = std::clamp(above, std::min(24.0, room), std::max(24.0, room - 24.0));
    divider_ = kRuler + above;
    video_scroll_ = std::clamp(video_scroll_, 0.0, std::max(0.0, video - above));
    audio_scroll_ = std::clamp(audio_scroll_, 0.0, std::max(0.0, audio - (room - above)));

    double up = divider_ + video_scroll_;
    double down = divider_ + kSplit - audio_scroll_;
    int video_n = 0;
    int audio_n = 0;
    for (const ldoc::Track& track : t->tracks) {
        const double h = heightOf(track);
        if (track.kind == TrackKind::Audio) {
            lanes_.push_back({&track, track.id, track.kind, down, h, ++audio_n});
            down += h;
        } else {
            up -= h;
            lanes_.push_back({&track, track.id, track.kind, up, h, ++video_n});
        }
    }
}

QVariantList TimelineView::lanes() const {
    QVariantList out;
    for (const Lane& lane : lanes_)
        out.append(QVariantMap{
            {QStringLiteral("id"), to_qt(lane.id)},
            {QStringLiteral("y"), lane.y},
            {QStringLiteral("height"), lane.height},
            {QStringLiteral("number"), lane.number},
            {QStringLiteral("audio"), lane.kind == TrackKind::Audio}});
    return out;
}

const TimelineView::Lane* TimelineView::laneAt(double y) const {
    if (y < kRuler || (y >= divider_ && y < divider_ + kSplit))
        return nullptr;
    for (const Lane& lane : lanes_)
        if ((lane.kind == TrackKind::Audio) == (y >= divider_) && y >= lane.y &&
            y < lane.y + lane.height)
            return &lane;
    return nullptr;
}

QString TimelineView::trackAt(double y) const {
    const Lane* lane = laneAt(y);
    return lane ? to_qt(lane->id) : QString{};
}

int TimelineView::frameAt(double x) const {
    return static_cast<int>(std::max(0.0, std::floor(offset_ + x / scale_)));
}

double TimelineView::playheadX() const { return edit_ ? xOf(edit_->playhead()) : -1.0; }

double TimelineView::contentFrames() const {
    const Timeline* t = edit_ ? edit_->shown() : nullptr;
    return t ? static_cast<double>(t->duration()) : 0.0;
}

void TimelineView::setZoom(double scale) {
    scale = std::clamp(scale, kMinScale, kMaxScale);
    if (scale == scale_)
        return;
    scale_ = scale;
    emit viewChanged();
    emit playheadMoved();
    update();
}

void TimelineView::setOffset(double frame) {
    // A little way before the start, so the first cut is not hard against the headers.
    frame = std::max(frame, -8.0 / scale_);
    if (frame == offset_)
        return;
    offset_ = frame;
    emit viewChanged();
    emit playheadMoved();
    update();
}

void TimelineView::zoomAbout(double factor, double x) {
    const double under = offset_ + x / scale_;
    setZoom(scale_ * factor);
    setOffset(under - x / scale_);
}

void TimelineView::zoomToFit() {
    const double frames = contentFrames();
    if (frames <= 0.0 || width() <= 0.0)
        return;
    setZoom((width() - 16.0) / (frames * 1.02));
    setOffset(-8.0 / scale_);
}

void TimelineView::reveal() {
    const double x = playheadX();
    if (x < 0.0 || x > width())
        setOffset(offset_ + (x - width() / 2.0) / scale_);
}

void TimelineView::setThumbnails(bool on) {
    thumbnails_ = on;
    emit optionsChanged();
    update();
}

void TimelineView::setWaveforms(bool on) {
    waveforms_ = on;
    emit optionsChanged();
    update();
}

void TimelineView::geometryChange(const QRectF& now, const QRectF& before) {
    QQuickPaintedItem::geometryChange(now, before);
    layOut();
    emit playheadMoved();
    update();
}

QRectF TimelineView::rectOf(const Lane& lane, const ldoc::Clip& clip) const {
    return {xOf(double(clip.start)), lane.y + 1.0, double(clip.duration) * scale_,
            lane.height - 2.0};
}

QRectF TimelineView::clipRect(const QString& clip) const {
    const Id id = from_qt(clip);
    for (const Lane& lane : lanes_)
        if (const ldoc::Clip* c = lane.track->clip(id))
            return rectOf(lane, *c);
    return {};
}

// A clip's level line. Nothing is a third of the way down, because there is more to say about
// quieter than louder: +30 dB is the top and -60 the bottom.
double TimelineView::levelY(const QRectF& body, double db) const {
    const double share = db >= 0.0 ? 0.33 * (1.0 - db / 30.0) : 0.33 + 0.67 * (-db / 60.0);
    return body.top() + 3.0 + std::clamp(share, 0.0, 1.0) * (body.height() - 6.0);
}

double TimelineView::levelAt(const QRectF& body, double y) const {
    const double share = std::clamp((y - body.top() - 3.0) / (body.height() - 6.0), 0.0, 1.0);
    return share <= 0.33 ? 30.0 * (1.0 - share / 0.33) : -60.0 * (share - 0.33) / 0.67;
}

// ---- drawing ---------------------------------------------------------------------------------

void TimelineView::paint(QPainter* painter) {
    QPainter& p = *painter;
    p.setRenderHint(QPainter::Antialiasing, false);
    p.fillRect(QRectF(0, 0, width(), height()), ink_.ground);
    const Timeline* t = edit_ ? edit_->shown() : nullptr;
    if (!t)
        return;

    for (const bool audio : {false, true}) {
        p.save();
        p.setClipRect(audio ? QRectF(0, divider_ + kSplit, width(), height() - divider_ - kSplit)
                            : QRectF(0, kRuler, width(), divider_ - kRuler));
        for (const Lane& lane : lanes_)
            if ((lane.kind == TrackKind::Audio) == audio && lane.y < height() &&
                lane.y + lane.height > kRuler)
                paintLane(p, lane);
        p.restore();
    }
    p.fillRect(QRectF(0, divider_, width(), kSplit), ink_.lane_line);
    for (int i = 0; i < 4; ++i) // As GripDots.qml draws it on the other dividers.
        p.fillRect(QRectF(std::round(width() / 2.0) - 8.5 + i * 5, divider_ + 1.5, 2.0, 2.0), ink_.dim);
    paintRuler(p);

    if (snap_line_) {
        p.setPen(QPen(ink_.picked, 1));
        const double x = std::round(xOf(double(*snap_line_))) + 0.5;
        p.drawLine(QPointF(x, kRuler), QPointF(x, height()));
    }
    if (grab_ == Grab::Marquee && moved_) {
        p.setPen(faint(ink_.text, 200));
        p.setBrush(faint(ink_.text, 28));
        p.drawRect(marquee_.normalized());
    }
}

void TimelineView::paintRuler(QPainter& p) {
    const Timeline& t = *edit_->shown();
    p.fillRect(QRectF(0, 0, width(), kRuler), ink_.ruler);
    p.fillRect(QRectF(0, kRuler - 1, width(), 1), ink_.lane_line);

    // The marked range, as a lighter bar along the ruler.
    if (t.in_point || t.out_point) {
        const double a = std::max(0.0, t.in_point ? xOf(double(*t.in_point)) : 0.0);
        const double b = t.out_point ? xOf(double(*t.out_point)) : width();
        p.fillRect(QRectF(a, 0, b - a, kRuler - 1), faint(ink_.text, 26));
        p.setPen(Qt::NoPen);
        p.setBrush(ink_.text);
        const auto corner = [&](double x, double way) {
            const QPointF points[] = {{x, 2}, {x + way * 7, 2}, {x, 9}};
            p.drawPolygon(points, 3);
            p.drawRect(QRectF(way > 0 ? x : x - 1, 2, 1, kRuler - 4));
        };
        if (t.in_point)
            corner(a, 1.0);
        if (t.out_point)
            corner(b, -1.0);
    }

    // Labels as close as they can be without touching, at round numbers of whatever unit that
    // takes -- frames when there is room for them, hours when there is not.
    const auto per = std::max<Frame>(1, std::llround(t.fps.hz()));
    const Frame steps[] = {1,        2,         5,         10,        per / 2 ? per / 2 : 1,
                           per,      2 * per,   5 * per,   10 * per,  15 * per,
                           30 * per, 60 * per,  120 * per, 300 * per, 600 * per,
                           1800 * per, 3600 * per};
    Frame step = steps[std::size(steps) - 1];
    for (const Frame s : steps)
        if (double(s) * scale_ >= 104.0) {
            step = s;
            break;
        }
    p.setFont(font_10_);
    const double minor = double(step) / 10.0;
    const auto first = static_cast<qint64>(std::floor(offset_ / minor));
    for (qint64 i = std::max<qint64>(0, first); xOf(double(i) * minor) < width(); ++i) {
        const double x = std::round(xOf(double(i) * minor)) + 0.5;
        const bool major = i % 10 == 0;
        p.setPen(ink_.tick);
        p.drawLine(QPointF(x, major ? kRuler - 13 : i % 5 == 0 ? kRuler - 8 : kRuler - 5),
                   QPointF(x, kRuler - 2));
        if (major) {
            p.setPen(ink_.text);
            p.drawText(QPointF(x + 4, kRuler - 15),
                       edit_->timecode(static_cast<int>(std::llround(double(i) * minor))));
        }
    }

    for (const ldoc::Marker& m : t.markers) {
        const double x = xOf(double(m.at));
        const double w = double(m.duration) * scale_;
        if (x + w < -8.0 || x > width() + 8.0)
            continue;
        p.setPen(Qt::NoPen);
        p.setBrush(rgb(m.color));
        p.setRenderHint(QPainter::Antialiasing, true);
        const double y = kRuler - 13.0;
        QPainterPath path;
        path.moveTo(x - 4.5, y);
        path.lineTo(x + 4.5 + w, y);
        path.lineTo(x + 4.5 + w, y + 6.5);
        path.lineTo(x + w, y + 11.0);
        path.lineTo(x, y + 11.0);
        path.lineTo(x - 4.5, y + 6.5);
        path.closeSubpath();
        p.drawPath(path);
        p.setRenderHint(QPainter::Antialiasing, false);
    }
}

void TimelineView::paintLane(QPainter& p, const Lane& lane) {
    const ldoc::Track& track = *lane.track;
    const QRectF band(0, lane.y, width(), lane.height);
    p.fillRect(band, track.locked ? ink_.ground : ink_.lane);

    // The same grid as the ruler, faint, so a clip can be read against the time without
    // looking up.
    const auto per = std::max<Frame>(1, std::llround(edit_->fps()));
    double step = double(per);
    while (step * scale_ < 104.0)
        step *= 2.0;
    p.setPen(ink_.grid);
    for (double f = std::max(0.0, std::floor(offset_ / step) * step); xOf(f) < width(); f += step)
        p.drawLine(QPointF(std::round(xOf(f)) + 0.5, band.top()),
                   QPointF(std::round(xOf(f)) + 0.5, band.bottom()));
    p.fillRect(QRectF(0, band.bottom() - 1, width(), 1), ink_.lane_line);

    // A gap that has been picked.
    if (const auto gap = edit_->selectedGap(); gap && gap->first == track.id)
        if (const auto span = ldoc::gap_at(track, gap->second)) {
            const QRectF r(xOf(double(span->first)), band.top() + 1,
                           double(span->second - span->first) * scale_, band.height() - 2);
            p.fillRect(r, faint(ink_.text, 40));
            p.setPen(ink_.picked);
            p.drawRect(r.adjusted(0, 0, -1, -1));
        }

    // Clips on a track are ordered by start frame, so binary search skips everything left of
    // the viewport and stops as soon as clips pass the right edge.
    const double right_frame = offset_ + width() / scale_ + 1.0;
    const auto first_visible = std::ranges::lower_bound(
        track.clips, Frame(std::floor(offset_)) - 1, {}, [](const ldoc::Clip& c) { return c.end(); });
    for (auto it = first_visible; it != track.clips.end(); ++it) {
        if (double(it->start) > right_frame)
            break;
        const ldoc::Clip* prev = it != track.clips.begin() ? &*std::prev(it) : nullptr;
        paintClip(p, lane, *it, prev);
    }
    for (auto it = first_visible; it != track.clips.end(); ++it) {
        if (it->transition.real())
            paintTransition(p, lane, *it);
        if (double(it->start) > right_frame + 600.0)
            break;
    }
    // Over the transitions, which would otherwise hide the ends of it.
    p.setBrush(Qt::NoBrush);
    for (auto it = first_visible; it != track.clips.end(); ++it) {
        if (double(it->start) > right_frame)
            break;
        const ldoc::Clip& clip = *it;
        if (!edit_->isSelected(clip.id))
            continue;
        const QRectF line = outline(rectOf(lane, clip));
        if (line.right() < 0.0 || line.left() > width())
            continue;
        p.setPen(ink_.outline);
        p.drawRect(line);
        p.drawRect(line.adjusted(1, 1, -1, -1));
        // A dark line inside the bright one, so it shows against a bright picture too.
        p.setPen(faint(ink_.ground, 170));
        p.drawRect(line.adjusted(2, 2, -2, -2));
    }
    paintEdges(p, lane);

    if (track.locked) {
        p.setPen(faint(ink_.text, 22));
        for (double x = -band.height(); x < width(); x += 9.0)
            p.drawLine(QPointF(x, band.bottom() - 2), QPointF(x + band.height(), band.top()));
    }
}

void TimelineView::paintClip(QPainter& p, const Lane& lane, const ldoc::Clip& clip,
                             const ldoc::Clip* previous_clip) {
    const ldoc::Track& track = *lane.track;
    const bool audio = track.kind == TrackKind::Audio;
    const bool picked = edit_->isSelected(clip.id);
    // Picked, it is lit as well as outlined.
    const QColor colour = mixed(colour_of(ink_, clip, track), ink_.text, picked ? 0.3 : 0.0);
    const QRectF whole = rectOf(lane, clip);
    // Only the part that can be seen: a clip an hour long is a rectangle a million pixels wide
    // close up, and painting that is not the same as painting what shows of it.
    const QRectF r = whole.intersected(QRectF(-4, whole.top(), width() + 8, whole.height()));
    if (r.width() < 2.0) {
        p.fillRect(QRectF(r.left(), r.top(), std::max(1.0, r.width()), r.height()), colour);
        return;
    }

    p.save();
    p.setClipRect(r, Qt::IntersectClip);
    const bool barred = !audio && whole.height() > 34.0;
    QRectF body = whole;
    if (barred)
        body.setBottom(whole.bottom() - kNameBar);
    p.fillRect(r, audio ? colour.darker(118) : colour.darker(160));
    const bool lost = clip.is_media() && edit_->offline(QString::fromStdString(clip.source));
    if (lost) {
        p.fillRect(r.intersected(body), QColor(0x8A, 0x1F, 0x1F));
        if (body.height() > 26.0 && whole.width() > 90.0) {
            p.setFont(font_10_bold_);
            p.setPen(QColor(0xF4, 0xDC, 0xDC));
            p.drawText(r.intersected(body), Qt::AlignCenter, tr("Media Offline"));
        }
    } else if (audio) {
        if (waveforms_)
            paintWave(p, clip, body, colour);
    } else if (clip.is_media() && thumbnails_ && whole.height() > 24.0) {
        paintPictures(p, clip, body);
    } else {
        p.fillRect(r.intersected(body), colour);
    }
    if (barred)
        p.fillRect(QRectF(r.left(), body.bottom(), r.width(), kNameBar), colour);
    if (!clip.enabled || !track.enabled)
        p.fillRect(r, faint(ink_.ground, 130));

    // Fades: what the picture or the sound has not reached yet, shaded off.
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setBrush(QColor(0, 0, 0, 110));
    p.setPen(QPen(QColor(255, 255, 255, 190), 1.0));
    if (clip.fade_in > 0) {
        const double w = double(clip.fade_in) * scale_;
        const QPointF shade[] = {body.topLeft(), {body.left() + w, body.top()}, body.bottomLeft()};
        p.drawPolygon(shade, 3);
    }
    if (clip.fade_out > 0) {
        const double w = double(clip.fade_out) * scale_;
        const QPointF shade[] = {body.topRight(), {body.right() - w, body.top()},
                                 body.bottomRight()};
        p.drawPolygon(shade, 3);
    }

    // The level, as a line across the sound, bending where it is keyframed.
    if (audio && whole.height() > 30.0) {
        p.setPen(QPen(QColor(255, 255, 255, 150), 1.0));
        const auto curve = clip.params.find("volume");
        if (curve != clip.params.end() && curve->second.animated()) {
            QPainterPath path;
            const double from = std::max(r.left(), whole.left());
            for (double x = from; x <= r.right(); x += 3.0) {
                const auto at = clip.start + Frame((x - whole.left()) / scale_);
                const QPointF point(x, levelY(body, clip.gain_db + clip.param("volume", at)));
                x == from ? path.moveTo(point) : path.lineTo(point);
            }
            p.setBrush(Qt::NoBrush);
            p.drawPath(path);
            p.setBrush(Qt::white);
            for (const ldoc::Keyframe& k : curve->second.keys)
                p.drawEllipse(QPointF(whole.left() + double(k.at) * scale_,
                                      levelY(body, clip.gain_db + k.value)),
                              2.5, 2.5);
        } else {
            const double y =
                std::round(levelY(body, clip.gain_db + clip.param("volume", clip.start))) + 0.5;
            p.setRenderHint(QPainter::Antialiasing, false);
            p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
        }
    }
    p.setRenderHint(QPainter::Antialiasing, false);

    // The name, kept on screen for as long as any of the clip is.
    const double left = std::max(whole.left(), 0.0) + 4.0;
    const double right = std::min(whole.right(), width()) - 4.0;
    if (right - left > 16.0) {
        const QRectF line(left, whole.bottom() - kNameBar, right - left, kNameBar);
        const bool dark = barred && colour.lightness() > 140;
        double x = line.left();
        const auto badge = [&](const QString& text, const QColor& on) {
            const double w = 6.0 + 5.0 * double(text.size());
            if (x + w > line.right())
                return;
            p.fillRect(QRectF(x, line.top() + 3, w, 10), on);
            p.setPen(Qt::white);
            p.setFont(font_8_bold_);
            p.drawText(QRectF(x, line.top() + 2, w, 11), Qt::AlignCenter, text);
            x += w + 3.0;
        };
        for (const std::uint32_t flag : clip.flags) {
            if (x + 8 > line.right())
                break;
            p.setPen(Qt::NoPen);
            p.setBrush(rgb(flag));
            const QPointF pennant[] = {{x, line.top() + 3}, {x + 7, line.top() + 6},
                                       {x, line.top() + 9}};
            p.drawPolygon(pennant, 3);
            p.drawRect(QRectF(x, line.top() + 3, 1, 10));
            x += 10.0;
        }
        if (clip.retimed())
            badge(clip.ramp.empty() ? QStringLiteral("%1%").arg(std::lround(clip.speed * 100.0))
                                    : tr("RAMP"),
                  QColor(0, 0, 0, 110));
        if (clip.has_effects())
            badge(QStringLiteral("FX"), QColor(0, 0, 0, 110));
        p.setFont(font_10_);
        p.setPen(dark ? QColor(0x1C, 0x1C, 0x20) : QColor(0xF0, 0xF0, 0xF2));
        const QString name =
            p.fontMetrics().elidedText(QString::fromStdString(clip.name), Qt::ElideRight,
                                       int(std::max(0.0, line.right() - x - 14.0)));
        if (!barred) {
            // Over a waveform it needs something to sit on.
            const double w = p.fontMetrics().horizontalAdvance(name);
            p.fillRect(QRectF(x - 2, line.top() + 2, w + 4, kNameBar - 3), QColor(0, 0, 0, 70));
        }
        p.drawText(QRectF(x, line.top(), line.right() - x, kNameBar),
                   Qt::AlignVCenter | Qt::AlignLeft, name);
        // A diamond at the end says something on the clip moves.
        if (std::ranges::any_of(clip.params,
                                [](const auto& e) { return e.second.animated(); })) {
            p.setRenderHint(QPainter::Antialiasing, true);
            p.setPen(Qt::NoPen);
            p.setBrush(dark ? QColor(0x1C, 0x1C, 0x20) : QColor(0xF0, 0xF0, 0xF2));
            const QPointF c(line.right() - 4.0, line.center().y());
            const QPointF diamond[] = {c + QPointF(0, -3.5), c + QPointF(3.5, 0),
                                       c + QPointF(0, 3.5), c + QPointF(-3.5, 0)};
            p.drawPolygon(diamond, 4);
            p.setRenderHint(QPainter::Antialiasing, false);
        }
    }

    for (const ldoc::Marker& m : clip.markers) {
        if (m.at >= clip.duration)
            continue;
        const double x = whole.left() + double(m.at) * scale_;
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(QPen(QColor(0, 0, 0, 120), 1.0));
        p.setBrush(rgb(m.color));
        const QPointF shape[] = {{x - 4, whole.top() + 2}, {x + 4, whole.top() + 2},
                                 {x + 4, whole.top() + 8}, {x, whole.top() + 12},
                                 {x - 4, whole.top() + 8}};
        p.drawPolygon(shape, 5);
        p.setRenderHint(QPainter::Antialiasing, false);
    }
    // Where its speed changes, and what to: Resolve writes the same along the clip.
    if (!clip.ramp.empty() && whole.height() > 34.0) {
        const auto stretch = [&](Frame from, Frame to, double speed) {
            const double x = std::round(whole.left() + double(from) * scale_) + 0.5;
            const double w = double(to - from) * scale_;
            if (from > 0) {
                p.setPen(QPen(QColor(255, 255, 255, 190), 1.0, Qt::DashLine));
                p.drawLine(QPointF(x, whole.top()), QPointF(x, whole.bottom() - kNameBar));
            }
            const QString text = QStringLiteral("%1%").arg(std::lround(speed * 100.0));
            p.setFont(font_9_bold_);
            const double wide = p.fontMetrics().horizontalAdvance(text) + 8.0;
            if (w < wide + 4.0)
                return;
            const QRectF plate(x + 3.0, whole.top() + 14.0, wide, 13.0);
            p.fillRect(plate, QColor(0, 0, 0, 130));
            p.setPen(speed == 1.0 ? QColor(0xE0, 0xE0, 0xE4) : QColor(0xF2, 0xC9, 0x4C));
            p.drawText(plate, Qt::AlignCenter, text);
        };
        Frame from = 0;
        double speed = clip.speed;
        for (const ldoc::SpeedPoint& point : clip.ramp) {
            stretch(from, std::min(point.at, clip.duration), speed);
            from = point.at;
            speed = point.speed;
        }
        stretch(from, clip.duration, speed);
    }
    p.restore();

    // Only enough of an outline to tell two apart; a picked one is drawn over it afterwards.
    p.setBrush(Qt::NoBrush);
    p.setPen(QColor(0, 0, 0, 150));
    const QRectF line = outline(whole);
    p.drawRect(line);
    // A cut that changes nothing, which is one that could be joined. Because clips on a track
    // are ordered by start, only the immediate predecessor can butt against this clip.
    if (previous_clip && previous_clip->end() == clip.start && !clip.transition.real() &&
        previous_clip->source == clip.source && previous_clip->generator == clip.generator &&
        previous_clip->settings == clip.settings &&
        (previous_clip->ramp.empty() ? previous_clip->speed : previous_clip->ramp.back().speed) ==
            clip.speed &&
        (!clip.is_media() ||
         std::abs(previous_clip->media_at(previous_clip->end()) -
                  (static_cast<double>(clip.source_in) + clip.source_sub)) < 1e-3)) {
        p.setPen(QPen(QColor(255, 255, 255, 200), 1, Qt::DotLine));
        p.drawLine(line.topLeft(), line.bottomLeft());
    }

    // The handles a fade is pulled out by, on the clip the pointer is over.
    if (clip.id == hovered_ && whole.width() > 36.0 && whole.height() > 26.0) {
        p.setPen(QColor(0, 0, 0, 160));
        p.setBrush(QColor(0xF4, 0xF4, 0xF6));
        p.drawRect(QRectF(whole.left() + double(clip.fade_in) * scale_, whole.top() + 1, 6, 6));
        p.drawRect(
            QRectF(whole.right() - double(clip.fade_out) * scale_ - 7, whole.top() + 1, 6, 6));
    }
}

void TimelineView::paintPictures(QPainter& p, const ldoc::Clip& clip, const QRectF& body) {
    const QString path = QString::fromStdString(clip.source);
    if (!art_)
        return;
    art_->request(path, false);
    const QImage strip = art_->strip(path);
    const double seconds = edit_->seconds(path);
    if (strip.isNull())
        return;
    // Pictures at their own shape, side by side, each the one nearest the frame it stands on.
    // Counted from the clip's start, so they stay where they are as the timeline scrolls.
    const double cell = double(strip.width()) / ClipArt::kFrames;
    const double tile = std::max(8.0, body.height() * cell / strip.height());
    const auto from = std::max<qint64>(0, qint64(std::floor(-body.left() / tile)));
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    const double fps = edit_->fps();
    for (qint64 i = from; body.left() + double(i) * tile < std::min(body.right(), width()); ++i) {
        const QRectF at(body.left() + double(i) * tile, body.top(), tile, body.height());
        const auto frame = clip.start + Frame(double(i) * tile / scale_);
        const double into = seconds > 0.0 ? clip.media_at(frame) / fps / seconds : 0.0;
        const int which = std::clamp(int(into * ClipArt::kFrames), 0, ClipArt::kFrames - 1);
        p.drawImage(at, strip, QRectF(which * cell, 0, cell, strip.height()));
        p.setPen(QColor(0, 0, 0, 90));
        p.drawLine(at.topLeft(), at.bottomLeft());
    }
    p.setRenderHint(QPainter::SmoothPixmapTransform, false);
}

void TimelineView::paintWave(QPainter& p, const ldoc::Clip& clip, const QRectF& body,
                             const QColor& colour) {
    const QString path = QString::fromStdString(clip.source);
    if (!art_ || !clip.is_media())
        return;
    art_->request(path, true);
    const QVector<float> wave = art_->envelope(path);
    if (wave.isEmpty())
        return;
    const double fps = edit_->fps();
    const double middle = body.center().y();
    const double reach = body.height() / 2.0 - 2.0;
    const double volume = std::pow(10.0, clip.gain_db / 20.0);
    const QColor under = colour.darker(118);
    p.setPen(!clip.enabled ? ink_.dim
                           : mixed(under, under.lightness() < 128 ? Qt::white : Qt::black, 0.62));
    const int first = std::max(0, int(body.left()));
    const int last = std::min(int(width()), int(std::ceil(body.right())));
    const bool keyed = clip.params.contains("volume");
    double gain = volume;
    for (int x = first; x < last; ++x) {
        const double a = double(clip.start) + (x - body.left()) / scale_;
        const auto frame = Frame(a);
        // Between frames the media runs on at the speed it has there.
        const double here = clip.media_at(frame);
        const double next = clip.media_at(frame + 1);
        const double part = a - double(frame);
        const double from = (here + (next - here) * part) / fps * ClipArt::kEnvelopeRate;
        const double to = from + (next - here) / scale_ / fps * ClipArt::kEnvelopeRate;
        auto lo = qsizetype(std::floor(std::min(from, to)));
        const auto hi = std::min(qsizetype(std::ceil(std::max(from, to))), wave.size());
        lo = std::max<qsizetype>(0, lo);
        // Far enough out a pixel is minutes of sound; a few hundred samples of it say the same.
        const qsizetype stride = std::max<qsizetype>(1, (hi - lo) / 256);
        float peak = 0.0F;
        for (qsizetype i = lo; i < hi; i += stride)
            peak = std::max(peak, wave[i]);
        if (keyed && x % 4 == 0)
            gain = volume * std::pow(10.0, clip.param("volume", frame) / 20.0);
        const double h = std::min(1.0, double(peak) * gain) * reach;
        p.drawLine(QPointF(x, middle - h), QPointF(x, middle + h));
    }
}

void TimelineView::paintTransition(QPainter& p, const Lane& lane, const ldoc::Clip& clip) {
    const QRectF whole = rectOf(lane, clip);
    const double w = double(clip.transition.duration) * scale_;
    const QRectF r(whole.left() - double(clip.transition.lead()) * scale_, whole.top(), w,
                   whole.height() - 1);
    if (r.right() < 0.0 || r.left() > width() || w < 2.0)
        return;
    const bool picked = edit_->selectedTransition() == clip.id;
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 0, 0, 70));
    p.drawRect(r);
    // Half and half along the diagonal: one shot giving way to the other.
    p.setBrush(QColor(255, 255, 255, 95));
    const QPointF half[] = {r.bottomLeft(), r.topRight(), r.bottomRight()};
    p.drawPolygon(half, 3);
    p.setPen(QPen(picked ? ink_.outline : QColor(255, 255, 255, 190), 1.0));
    p.setBrush(Qt::NoBrush);
    p.drawLine(r.bottomLeft(), r.topRight());
    p.setRenderHint(QPainter::Antialiasing, false);
    p.drawRect(r);
    if (picked)
        p.drawRect(r.adjusted(1, 1, -1, -1));
    p.restore();
}

void TimelineView::paintEdges(QPainter& p, const Lane& lane) {
    const ldoc::MediaLength media = edit_->mediaLength();
    for (const ldoc::ClipEdge& e : edit_->edges()) {
        const ldoc::Clip* clip = lane.track->clip(e.clip);
        if (!clip)
            continue;
        const QRectF r = rectOf(lane, *clip);
        const bool head = e.edge == Edge::Head;
        // Green with media to spare and red without, which is the question a trim starts with.
        const Frame room = head ? ldoc::head_room(*clip, media) : ldoc::tail_room(*clip, media);
        const QColor on = room > 0 ? ink_.good : ink_.bad;
        const double x = std::round(head ? r.left() : r.right() - 3.0);
        p.fillRect(QRectF(x, r.top(), 3, r.height() - 1), on);
        const double arm = head ? x : x - 4.0;
        p.fillRect(QRectF(arm, r.top(), 7, 2), on);
        p.fillRect(QRectF(arm, r.bottom() - 3, 7, 2), on);
    }
}

// ---- what is under the pointer ---------------------------------------------------------------

TimelineView::Hit TimelineView::hit(const QPointF& at) const {
    Hit h;
    if (at.y() < kRuler) {
        h.grab = Grab::Scrub;
        return h;
    }
    if (at.y() >= divider_ - 1 && at.y() < divider_ + kSplit + 1) {
        h.grab = Grab::Divider;
        return h;
    }
    h.lane = laneAt(at.y());
    if (!h.lane) {
        h.grab = Grab::Marquee;
        return h;
    }
    const ldoc::Track& track = *h.lane->track;
    const QString& tool = edit_->tool();
    if (tool == QLatin1String("range")) {
        h.grab = Grab::Range;
        return h;
    }

    // Transitions lie over the clips, so they are asked about first.
    if (tool != QLatin1String("blade"))
        for (const ldoc::Clip& c : track.clips) {
            if (!c.transition.real())
                continue;
            const double left = xOf(double(c.start - c.transition.lead()));
            const double right = left + double(c.transition.duration) * scale_;
            if (at.x() < left - 3 || at.x() > right + 3 || right - left < 6.0)
                continue;
            h.transition = c.id;
            h.side = std::abs(at.x() - left) < 5.0 ? -1 : std::abs(at.x() - right) < 5.0 ? 1 : 0;
            // The cut itself can still be reached, in the middle third of its height.
            const bool cut = std::abs(at.x() - xOf(double(c.start))) < 4.0;
            if (!cut || h.side != 0) {
                h.grab = h.side != 0 ? Grab::TransitionLength : Grab::None;
                return h;
            }
            h.transition = {};
        }

    for (const ldoc::Clip& c : track.clips) {
        const QRectF r = rectOf(*h.lane, c);
        if (at.x() < r.left() - kEdgeSlack || at.x() > r.right() + kEdgeSlack)
            continue;
        const double slack = std::min(kEdgeSlack, std::max(2.0, r.width() / 4.0));
        const double from_head = at.x() - r.left();
        const double from_tail = r.right() - at.x();
        const bool inside = from_head >= 0.0 && from_tail >= 0.0;
        if (inside)
            h.clip = &c;
        if (tool == QLatin1String("blade")) {
            if (inside) {
                h.grab = Grab::None;
                return h;
            }
            continue;
        }
        // A fade is pulled out of the top corner, inside the edge a trim takes.
        if (inside && r.width() > 36.0 && r.height() > 26.0 && at.y() < r.top() + 9.0) {
            const double in = r.left() + double(c.fade_in) * scale_;
            const double out = r.right() - double(c.fade_out) * scale_;
            if (at.x() >= in && at.x() < in + 9.0) {
                h.grab = Grab::FadeIn;
                return h;
            }
            if (at.x() <= out && at.x() > out - 9.0) {
                h.grab = Grab::FadeOut;
                return h;
            }
        }
        const bool head = std::abs(from_head) <= slack && from_tail > from_head;
        const bool tail = std::abs(from_tail) <= slack && !head;
        if ((head || tail) && (inside || !h.clip)) {
            h.clip = &c;
            h.grab = Grab::Edges;
            h.cut = head ? c.start : c.end();
            const bool butted = std::ranges::any_of(track.clips, [&](const ldoc::Clip& other) {
                return head ? other.end() == h.cut : other.start == h.cut;
            });
            // Right on a cut takes both sides; to one side of it, that side.
            const double from_cut = at.x() - xOf(double(h.cut));
            // Which clip was found first says nothing: just past a cut is within reach of the end
            // of the clip before it as well.
            h.outgoing = butted ? from_cut <= 2.5 : tail;
            h.incoming = butted ? from_cut >= -2.5 : head;
            return h;
        }
        if (inside) {
            const bool audio = track.kind == TrackKind::Audio;
            if (tool == QLatin1String("trim")) {
                h.grab = c.is_media() && at.y() < r.bottom() - kNameBar ? Grab::Slip : Grab::Slide;
                return h;
            }
            if (audio && r.height() > 30.0 &&
                std::abs(at.y() - levelY(r, c.gain_db + c.param("volume",
                                                                clipFrame(at.x())))) < 3.5) {
                h.grab = Grab::Volume;
                return h;
            }
            h.grab = Grab::Clips;
            return h;
        }
    }
    h.grab = Grab::Marquee;
    return h;
}

void TimelineView::setCursorFor(const Hit& h, Qt::KeyboardModifiers modifiers) {
    Q_UNUSED(modifiers)
    if (edit_->tool() == QLatin1String("blade") && h.clip) {
        setCursor(Qt::SplitHCursor);
        return;
    }
    switch (h.grab) {
    case Grab::Edges:            setCursor(h.outgoing && h.incoming ? Qt::SplitHCursor
                                                                   : Qt::SizeHorCursor); break;
    case Grab::TransitionLength: setCursor(Qt::SizeHorCursor); break;
    case Grab::FadeIn:
    case Grab::FadeOut:          setCursor(Qt::PointingHandCursor); break;
    case Grab::Volume:
    case Grab::Divider:          setCursor(Qt::SizeVerCursor); break;
    case Grab::Slip:
    case Grab::Slide:            setCursor(Qt::OpenHandCursor); break;
    case Grab::Range:            setCursor(Qt::IBeamCursor); break;
    default:                     setCursor(Qt::ArrowCursor); break;
    }
}

/// How near is near enough to be pulled in, in pixels.
static constexpr double kSnap = 12.0;

ldoc::Frame TimelineView::snapped(double frame, const std::vector<Id>& moving, bool playhead) {
    snap_line_.reset();
    const auto plain = static_cast<Frame>(std::llround(frame));
    if (!edit_->snapping())
        return plain;
    const Timeline& t = *edit_->current();
    double best = kSnap / scale_;
    Frame found = plain;
    const auto consider = [&](Frame at) {
        const double off = std::abs(double(at) - frame);
        if (off < best) {
            best = off;
            found = at;
            snap_line_ = at;
        }
    };
    if (playhead)
        consider(t.playhead);
    if (t.in_point)
        consider(*t.in_point);
    if (t.out_point)
        consider(*t.out_point);
    consider(0);
    for (const ldoc::Marker& m : t.markers)
        consider(m.at);
    for (const ldoc::Track& track : t.tracks)
        for (const ldoc::Clip& c : track.clips) {
            if (std::ranges::find(moving, c.id) != moving.end())
                continue;
            consider(c.start);
            consider(c.end());
            for (const ldoc::Marker& m : c.markers)
                consider(c.start + m.at);
        }
    return found;
}

// ---- gestures --------------------------------------------------------------------------------

void TimelineView::mousePressEvent(QMouseEvent* event) {
    event->accept();
    // So that Escape comes here, and out of whatever field was being typed in.
    forceActiveFocus(Qt::MouseFocusReason);
    if (!edit_ || !edit_->current())
        return;
    pressed_ = pointer_ = event->position();
    modifiers_ = event->modifiers();
    moved_ = false;
    grab_offset_ = offset_;
    reduce_on_release_ = false;
    if (event->button() == Qt::MiddleButton) {
        grab_ = Grab::Pan;
        grab_scroll_ = pressed_.y() < divider_ ? video_scroll_ : audio_scroll_;
        setCursor(Qt::ClosedHandCursor);
        return;
    }
    const Hit h = hit(pressed_);
    if (event->button() == Qt::RightButton) {
        QString what = QStringLiteral("ruler");
        QString id;
        if (!h.transition.is_nil()) {
            edit_->selectTransition(h.transition);
            what = QStringLiteral("transition");
            id = to_qt(h.transition);
        } else if (h.clip) {
            if (!edit_->isSelected(h.clip->id))
                edit_->setSelection(edit_->withLinked({h.clip->id}));
            what = QStringLiteral("clip");
            id = to_qt(h.clip->id);
        } else if (h.lane) {
            const Frame at = frameAt(pressed_.x());
            const bool gap = ldoc::gap_at(*h.lane->track, at).has_value();
            if (gap)
                edit_->setGap(h.lane->id, at);
            what = gap ? QStringLiteral("gap") : QStringLiteral("track");
            id = to_qt(h.lane->id);
        }
        emit menuRequested(what, id, pressed_.x(), pressed_.y());
        return;
    }
    begin(h, event);
}

void TimelineView::begin(const Hit& h, QMouseEvent* event) {
    const Qt::KeyboardModifiers mods = event->modifiers();
    grab_ = h.grab;
    grab_frame_ = frameAt(pressed_.x());
    grab_selection_ = edit_->selected();
    grab_marker_.clear();
    copies_.clear();
    if (h.lane) {
        grab_track_ = h.lane->id;
        grab_kind_ = h.lane->kind;
        grab_lane_ = h.lane->number;
    }
    if (h.clip)
        grab_clip_ = h.clip->id;

    if (edit_->tool() == QLatin1String("blade") && h.lane) {
        grab_ = Grab::None;
        const Frame at = snapped(offset_ + pressed_.x() / scale_, {});
        snap_line_.reset();
        // Shift cuts through everything; otherwise the clip and what is linked to it.
        std::vector<Id> clips;
        if (!(mods & Qt::ShiftModifier)) {
            if (!h.clip)
                return;
            clips = edit_->withLinked({h.clip->id});
        }
        edit_->apply("Blade", [&](Timeline& t) { return ldoc::split(t, at, clips); });
        return;
    }

    switch (grab_) {
    case Grab::Scrub: {
        for (const QVariant& v : edit_->markers()) {
            const QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("clip")).toString().isEmpty() &&
                pressed_.y() > kRuler - 14 &&
                std::abs(xOf(m.value(QStringLiteral("at")).toDouble()) - pressed_.x()) < 6.0) {
                grab_ = Grab::Marker;
                grab_marker_ = m.value(QStringLiteral("id")).toString();
                return;
            }
        }
        edit_->pause();
        edit_->setPlayhead(static_cast<int>(snapped(offset_ + pressed_.x() / scale_, {}, false)));
        snap_line_.reset();
        return;
    }
    case Grab::Divider:
        grab_value_ = divider_ - pressed_.y();
        return;
    case Grab::Range:
        grab_frame_ = snapped(offset_ + pressed_.x() / scale_, {});
        return;
    case Grab::Marquee:
        marquee_ = QRectF(pressed_, pressed_);
        if (!(mods & (Qt::ShiftModifier | Qt::ControlModifier))) {
            grab_selection_.clear();
            const Frame at = frameAt(pressed_.x());
            if (h.lane && ldoc::gap_at(*h.lane->track, at))
                edit_->setGap(h.lane->id, at);
            else
                edit_->setSelection({});
        }
        return;
    case Grab::Edges: {
        const ldoc::Track& track = *edit_->current()->track(grab_track_);
        auto edges = edit_->edgesAt(track, h.cut, h.outgoing, h.incoming);
        if (mods & Qt::ControlModifier) {
            // More than one cut at a time.
            auto all = edit_->edges();
            all.insert(all.end(), edges.begin(), edges.end());
            edges = std::move(all);
        }
        edit_->setEdges(std::move(edges));
        grab_frame_ = h.cut;
        return;
    }
    case Grab::TransitionLength:
        edit_->selectTransition(h.transition);
        grab_clip_ = h.transition;
        grab_side_ = h.side;
        return;
    case Grab::None:
        if (!h.transition.is_nil())
            edit_->selectTransition(h.transition);
        return;
    case Grab::Volume: {
        const QRectF body = clipRect(to_qt(grab_clip_));
        grab_value_ = levelAt(body, pressed_.y());
        break;
    }
    default: break;
    }

    if (grab_ == Grab::FadeIn || grab_ == Grab::FadeOut)
        return;

    // Choosing, before anything moves. Alt takes the one clip and leaves its other half.
    const std::vector<Id> these = mods & Qt::AltModifier && !edit_->isSelected(grab_clip_)
                                      ? std::vector<Id>{grab_clip_}
                                      : edit_->withLinked({grab_clip_});
    if (mods & Qt::ControlModifier && !(mods & Qt::ShiftModifier)) {
        std::vector<Id> next = edit_->selected();
        if (edit_->isSelected(grab_clip_))
            std::erase_if(next, [&](const Id& id) {
                return std::ranges::find(these, id) != these.end();
            });
        else
            next.insert(next.end(), these.begin(), these.end());
        edit_->setSelection(std::move(next));
    } else if (mods == Qt::ShiftModifier && !edit_->selected().empty()) {
        // Everything between what was picked and this, on the tracks between them.
        const Timeline& t = *edit_->current();
        const ldoc::Clip* to = ldoc::track_of(t, grab_clip_)->clip(grab_clip_);
        Frame from = to->start;
        Frame until = to->end();
        std::set<Id> tracks{grab_track_};
        for (const Id& id : edit_->selected()) {
            const ldoc::Track* on = ldoc::track_of(t, id);
            from = std::min(from, on->clip(id)->start);
            until = std::max(until, on->clip(id)->end());
            tracks.insert(on->id);
        }
        std::vector<Id> next;
        for (const ldoc::Track& track : t.tracks)
            if (tracks.contains(track.id) && !track.locked)
                for (const ldoc::Clip& c : track.clips)
                    if (c.start >= from && c.end() <= until)
                        next.push_back(c.id);
        edit_->setSelection(edit_->withLinked(next));
    } else if (!edit_->isSelected(grab_clip_)) {
        edit_->setSelection(these);
    } else {
        // Already picked with others: a drag moves them all, and a click means just this.
        reduce_on_release_ = true;
    }
    grab_selection_ = edit_->selected();
    if (!edit_->isSelected(grab_clip_))
        grab_ = Grab::None;
}

void TimelineView::mouseMoveEvent(QMouseEvent* event) {
    if (!edit_ || !edit_->current())
        return;
    pointer_ = event->position();
    modifiers_ = event->modifiers();
    // A hand is never quite still, and a click that slides a clip by a frame is a bug the
    // operator finds a week later.
    if (!moved_ && (pointer_ - pressed_).manhattanLength() < 4.0)
        return;
    if (!moved_ && grab_ != Grab::Pan && grab_ != Grab::Divider && grab_ != Grab::None)
        edge_scroll_.start();
    moved_ = true;
    drag(pointer_, modifiers_);
}

void TimelineView::drag(const QPointF& at, Qt::KeyboardModifiers mods) {
    const double frame = offset_ + at.x() / scale_;
    const double travelled = frame - (grab_offset_ + pressed_.x() / scale_);
    const auto signed_time = [this](Frame by) {
        return (by < 0 ? QStringLiteral("-") : QStringLiteral("+")) +
               edit_->durationCode(static_cast<int>(std::abs(by)));
    };

    switch (grab_) {
    case Grab::None: return;
    case Grab::Pan: {
        setOffset(grab_offset_ - (at.x() - pressed_.x()) / scale_);
        const double by = at.y() - pressed_.y();
        (pressed_.y() < divider_ ? video_scroll_ : audio_scroll_) =
            grab_scroll_ + (pressed_.y() < divider_ ? by : -by);
        layOut();
        update();
        return;
    }
    case Grab::Divider: setDivider(at.y() + grab_value_); return;
    case Grab::Scrub:
        edit_->setPlayhead(
            static_cast<int>(std::max<Frame>(0, snapped(frame, {}, false))));
        snap_line_.reset();
        return;
    case Grab::Marker:
        edit_->moveMarker(grab_marker_, static_cast<int>(std::max<Frame>(0, snapped(frame, {}))));
        break;
    case Grab::Range: {
        const Frame to = std::max<Frame>(0, snapped(frame, {}));
        edit_->setRange(static_cast<int>(std::min(grab_frame_, to)),
                        static_cast<int>(std::max(grab_frame_, to)));
        break;
    }
    case Grab::Marquee: {
        marquee_ = QRectF(QPointF(xOf(grab_offset_ + pressed_.x() / scale_), pressed_.y()), at);
        const QRectF box = marquee_.normalized();
        std::vector<Id> next = grab_selection_;
        for (const Lane& lane : lanes_) {
            if (lane.track->locked)
                continue;
            for (const ldoc::Clip& c : lane.track->clips)
                if (rectOf(lane, c).intersects(box) &&
                    std::ranges::find(next, c.id) == next.end())
                    next.push_back(c.id);
        }
        edit_->setSelection(edit_->withLinked(next));
        break;
    }
    case Grab::Clips: {
        const Timeline& t = *edit_->current();
        // Whichever end of whichever clip lands nearest something pulls the rest with it.
        Frame by = std::llround(travelled);
        double best = 1e18;
        std::optional<Frame> line;
        for (const Id& id : grab_selection_) {
            const ldoc::Clip* c = ldoc::track_of(t, id)->clip(id);
            for (const Frame end : {c->start, c->end()}) {
                const double wanted = double(end) + travelled;
                const Frame to = snapped(wanted, grab_selection_);
                if (snap_line_ && std::abs(double(to) - wanted) < best) {
                    best = std::abs(double(to) - wanted);
                    by = to - end;
                    line = snap_line_;
                }
            }
        }
        snap_line_ = line;
        // How many tracks it has crossed, counting past the top one as asking for another.
        int lanes = 0;
        if (const Lane* over = laneAt(at.y()); over && over->kind == grab_kind_) {
            lanes = over->number - grab_lane_;
        } else if (grab_kind_ == TrackKind::Video && at.y() < divider_) {
            int top = 0;
            for (const Lane& lane : lanes_)
                if (lane.kind == TrackKind::Video)
                    top = std::max(top, lane.number);
            const auto real = std::ranges::count(t.tracks, TrackKind::Video, &ldoc::Track::kind);
            lanes = std::min<int>(top + 1, static_cast<int>(real) + 1) - grab_lane_;
        }
        const bool copying = mods & Qt::AltModifier;
        const bool inserting = (mods & Qt::ControlModifier) && (mods & Qt::ShiftModifier);
        edit_->preview(copying ? "Duplicate" : "Move", [&](Timeline& n) -> ldoc::Edited {
            const auto count = std::ranges::count(n.tracks, grab_kind_, &ldoc::Track::kind);
            if (grab_kind_ == TrackKind::Video && grab_lane_ + lanes > count)
                edit_->appendTrack(n, TrackKind::Video);
            if (!copying)
                return ldoc::move_clips(n, grab_selection_, by, lanes, grab_kind_, inserting);
            // The originals stay. Copies are moved off them and laid down as anything is.
            Timeline moved = n;
            if (const auto r = ldoc::move_clips(moved, grab_selection_, by, lanes, grab_kind_);
                !r)
                return r;
            std::map<Id, Id> links;
            std::vector<ldoc::Placement> clips;
            copies_.clear();
            for (const Id& id : grab_selection_) {
                const ldoc::Track* on = ldoc::track_of(moved, id);
                ldoc::Clip c = *on->clip(id);
                c.id = Id::generate();
                c.transition = {};
                if (!c.link.is_nil())
                    c.link = links.try_emplace(c.link, Id::generate()).first->second;
                copies_.push_back(c.id);
                clips.push_back({on->id, std::move(c)});
            }
            return ldoc::overwrite(n, std::move(clips));
        });
        setStatus(signed_time(by));
        break;
    }
    case Grab::Edges: {
        const Frame to = snapped(double(grab_frame_) + travelled, edgeClips());
        const Frame by = to - grab_frame_;
        edit_->preview("Trim", [&](Timeline& n) {
            return edit_->moveEdges(n, edit_->edges(), by, edit_->tool() == QLatin1String("trim"));
        });
        setStatus(signed_time(by));
        break;
    }
    case Grab::Slip:
    case Grab::Slide: {
        const bool slipping = grab_ == Grab::Slip;
        const Frame by = std::llround(travelled);
        Frame went = 0;
        edit_->preview(slipping ? "Slip" : "Slide", [&](Timeline& n) -> ldoc::Edited {
            // Pulled to the right, the picture under the clip comes from earlier.
            const auto r = slipping ? ldoc::slip(n, grab_selection_, -by, edit_->mediaLength())
                                    : ldoc::slide(n, grab_selection_, by, edit_->mediaLength());
            if (!r)
                return std::unexpected(r.error());
            went = *r;
            return {};
        });
        setStatus(signed_time(went));
        break;
    }
    case Grab::FadeIn:
    case Grab::FadeOut: {
        const bool in = grab_ == Grab::FadeIn;
        Frame length = 0;
        edit_->preview("Fade", [&](Timeline& n) -> ldoc::Edited {
            const ldoc::ClipPlace place = ldoc::find_clip(n, grab_clip_);
            if (!place.clip)
                return std::unexpected("there is no such clip");
            ldoc::Clip& c = *place.clip;
            const auto edge = static_cast<Frame>(std::llround(frame));
            length = std::clamp<Frame>(in ? edge - c.start : c.end() - edge, 0,
                                       c.duration - (in ? c.fade_out : c.fade_in));
            (in ? c.fade_in : c.fade_out) = length;
            return {};
        });
        setStatus(edit_->durationCode(static_cast<int>(length)));
        break;
    }
    case Grab::Volume: {
        double level = 0.0;
        edit_->preview("Clip volume", [&](Timeline& n) -> ldoc::Edited {
            const double by = levelAt(clipRect(to_qt(grab_clip_)), at.y()) - grab_value_;
            for (const Id& id : grab_selection_) {
                const ldoc::ClipPlace place = ldoc::find_clip(n, id);
                if (!place.clip || place.track->kind != TrackKind::Audio)
                    continue;
                ldoc::Channel& volume = place.clip->params["volume"];
                volume.constant = std::clamp(volume.constant + by, -100.0, 30.0);
                for (ldoc::Keyframe& k : volume.keys)
                    k.value = std::clamp(k.value + by, -100.0, 30.0);
                if (id == grab_clip_)
                    level = place.clip->gain_db + volume.constant;
                if (volume.keys.empty() && volume.constant == 0.0)
                    place.clip->params.erase("volume");
            }
            return {};
        });
        setStatus(QStringLiteral("%1 dB").arg(level, 0, 'f', 1));
        break;
    }
    case Grab::TransitionLength: {
        Frame length = 0;
        edit_->preview("Transition length", [&](Timeline& n) -> ldoc::Edited {
            const ldoc::ClipPlace place = ldoc::find_clip(n, grab_clip_);
            if (!place.clip)
                return std::unexpected("there is no such clip");
            ldoc::Transition& tr = place.clip->transition;
            const Frame reach = std::abs(std::llround(frame) - place.clip->start);
            // Centred, both ends move: pulling one out by a frame makes it two longer.
            length = std::max<Frame>(
                1, tr.align == ldoc::TransitionAlign::Centre ? reach * 2 : reach);
            tr.duration = length;
            ldoc::tidy(n);
            length = place.clip->transition.duration;
            return {};
        });
        setStatus(edit_->durationCode(static_cast<int>(length)));
        break;
    }
    }
    update();
}

std::vector<Id> TimelineView::edgeClips() const {
    std::vector<Id> out;
    for (const ldoc::ClipEdge& e : edit_->edges())
        out.push_back(e.clip);
    return out;
}

void TimelineView::mouseReleaseEvent(QMouseEvent* event) {
    event->accept();
    pointer_ = event->position();
    finish();
    if (edit_ && edit_->current())
        setCursorFor(hit(pointer_), event->modifiers());
}

void TimelineView::finish() {
    edge_scroll_.stop();
    snap_line_.reset();
    const Grab was = grab_;
    grab_ = Grab::None;
    setStatus({});
    if (!edit_)
        return;
    if (edit_->previewing()) {
        const std::vector<Id> made = copies_;
        edit_->commitPreview();
        if (!made.empty())
            edit_->setSelection(made);
    } else if (was == Grab::Marker) {
        moved_ ? edit_->endGesture()
               : edit_->setPlayhead(edit_->marker(grab_marker_)
                                        .value(QStringLiteral("at"))
                                        .toInt());
    } else if (was == Grab::Range) {
        edit_->endGesture();
    } else if (!moved_ && reduce_on_release_) {
        edit_->setSelection(edit_->withLinked({grab_clip_}));
    }
    copies_.clear();
    moved_ = false;
    update();
}

void TimelineView::mouseUngrabEvent() {
    // Taken away in the middle -- a dialog, a tab change. Nothing was let go, so nothing is made.
    if (grab_ == Grab::None)
        return;
    edge_scroll_.stop();
    grab_ = Grab::None;
    snap_line_.reset();
    copies_.clear();
    setStatus({});
    if (edit_)
        edit_->cancelPreview();
    update();
}

void TimelineView::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape && grab_ != Grab::None) {
        // Thought better of: as it was, and the button that is still down does nothing more.
        mouseUngrabEvent();
        return;
    }
    QQuickPaintedItem::keyPressEvent(event);
}

void TimelineView::mouseDoubleClickEvent(QMouseEvent* event) {
    event->accept();
    if (!edit_ || !edit_->current() || event->button() != Qt::LeftButton)
        return;
    const Hit h = hit(event->position());
    if (event->position().y() < kRuler) {
        for (const QVariant& v : edit_->markers()) {
            const QVariantMap m = v.toMap();
            if (std::abs(xOf(m.value(QStringLiteral("at")).toDouble()) - event->position().x()) <
                6.0) {
                emit edit_->dialogRequested(QStringLiteral("marker"),
                                            m.value(QStringLiteral("id")).toString());
                return;
            }
        }
        return;
    }
    if (h.clip)
        emit clipDoubleClicked(to_qt(h.clip->id));
}

void TimelineView::hoverMoveEvent(QHoverEvent* event) {
    if (!edit_ || !edit_->current() || grab_ != Grab::None)
        return;
    const Hit h = hit(event->position());
    setCursorFor(h, event->modifiers());
    const Id over = h.clip ? h.clip->id : Id{};
    if (over != hovered_) {
        hovered_ = over;
        update();
    }
}

void TimelineView::hoverLeaveEvent(QHoverEvent*) {
    if (hovered_.is_nil())
        return;
    hovered_ = {};
    update();
}

void TimelineView::wheelEvent(QWheelEvent* event) {
    event->accept();
    const Qt::KeyboardModifiers mods = event->modifiers();
    // Alt turns a wheel sideways before it gets here.
    const double turned = event->angleDelta().y() ? event->angleDelta().y()
                                                  : event->angleDelta().x();
    if (mods & Qt::AltModifier) {
        zoomAbout(std::pow(1.0015, turned), event->position().x());
        return;
    }
    const bool upper = event->position().y() < divider_;
    if (mods & Qt::ShiftModifier && edit_) {
        // Taller or shorter lanes, all of the kind under the pointer.
        const Lane* lane = laneAt(event->position().y());
        if (lane)
            edit_->setTrackHeights(upper ? QStringLiteral("video") : QStringLiteral("audio"),
                                   static_cast<int>(lane->height + (turned > 0 ? 6 : -6)));
        return;
    }
    if (mods & Qt::ControlModifier || event->angleDelta().y() == 0) {
        setOffset(offset_ - turned / scale_);
        return;
    }
    const double before = upper ? video_scroll_ : audio_scroll_;
    (upper ? video_scroll_ : audio_scroll_) += upper ? turned / 4.0 : -turned / 4.0;
    layOut();
    // With every track already in view there is nothing to scroll up and down through, and a
    // wheel that does nothing is a wheel that seems broken.
    if ((upper ? video_scroll_ : audio_scroll_) == before)
        setOffset(offset_ - turned / scale_);
    update();
}

void TimelineView::setDivider(double y) {
    const double room = std::max(1.0, height() - kRuler - kSplit);
    divider_share_ = std::clamp((y - kRuler) / room, 0.0, 1.0);
    layOut();
    update();
}

void TimelineView::setStatus(const QString& text) {
    status_ = text;
    emit statusChanged();
}

ldoc::Frame TimelineView::clipFrame(double x) const {
    return static_cast<Frame>(std::max(0.0, std::floor(offset_ + x / scale_)));
}

// ---- things carried in -----------------------------------------------------------------------

ldoc::Frame TimelineView::dropFrame(double x, Frame length) {
    // Either end of it, whichever is nearer something, as when a clip is moved.
    const double wanted = offset_ + x / scale_;
    const Frame head = snapped(wanted, {});
    const auto line = snap_line_;
    if (length > 0) {
        const Frame tail = snapped(wanted + double(length), {}) - length;
        if (snap_line_ && (!line || std::abs(double(tail) - wanted) < std::abs(double(head) - wanted)))
            return std::max<Frame>(0, tail);
        snap_line_ = line;
    }
    return std::max<Frame>(0, head);
}

void TimelineView::hoverDrop(double x, double y, const QVariantMap& payload, bool inserting) {
    if (!edit_ || !edit_->current())
        return;
    pointer_ = {x, y};
    const Lane* lane = laneAt(y);
    const QString kind = payload.value(QStringLiteral("kind")).toString();
    const bool placed = kind.isEmpty() || kind == QLatin1String("title") ||
                        kind == QLatin1String("generator") || kind == QLatin1String("graphic");
    if (!placed || !kind.isEmpty() || !lane || lane->track->locked) {
        // An effect or a transition lands on something that is already there: say which.
        edit_->cancelPreview();
        const Frame at = frameAt(x);
        const ldoc::Clip* under = lane ? lane->track->clip_at(at) : nullptr;
        hovered_ = under ? under->id : Id{};
        if (placed)
            static_cast<void>(snapped(offset_ + x / scale_, {}));
        update();
        return;
    }
    const Frame at = dropFrame(x, edit_->dragLength());
    const Id track = lane->id;
    edit_->preview("Drop", [&](Timeline& n) -> ldoc::Edited {
        auto clips = edit_->dragPlacements(n, track, at);
        if (clips.empty())
            return std::unexpected("that cannot go there");
        const Frame length = edit_->dragLength();
        return inserting ? ldoc::insert(n, at, length, std::move(clips))
                         : ldoc::overwrite(n, std::move(clips));
    });
    setStatus(edit_->timecode(static_cast<int>(at)));
}

bool TimelineView::drop(double x, double y, const QVariantMap& payload, bool inserting) {
    if (!edit_ || !edit_->current())
        return false;
    edit_->cancelPreview();
    const Lane* lane = laneAt(y);
    const QString track = lane ? to_qt(lane->id) : QString{};
    const QString kind = payload.value(QStringLiteral("kind")).toString();
    const Frame at = dropFrame(x, kind.isEmpty() ? edit_->dragLength() : 0);
    leaveDrop();
    if (kind.isEmpty()) {
        if (track.isEmpty()) {
            edit_->finishDrag();
            return false;
        }
        return edit_->dropOnTimeline(track, static_cast<int>(at), !inserting);
    }
    return edit_->addFromLibrary(kind, payload.value(QStringLiteral("type")).toString(), track,
                                 kind == QLatin1String("effect") ? frameAt(x)
                                                                 : static_cast<int>(at));
}

void TimelineView::leaveDrop() {
    if (edit_)
        edit_->cancelPreview();
    snap_line_.reset();
    hovered_ = {};
    setStatus({});
    update();
}

} // namespace munkicast::ui
