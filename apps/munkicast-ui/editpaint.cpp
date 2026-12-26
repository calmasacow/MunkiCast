// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "editpaint.hpp"

#include <lcore/atomic_file.hpp>
#include <ldoc/json.hpp>

#include <QColor>
#include <QConicalGradient>
#include <QFont>
#include <QFontMetricsF>
#include <QImage>
#include <QImageReader>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QTextLayout>
#include <QTextOption>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace munkicast::ui {

using ldoc::Clip;
using ldoc::Frame;

namespace {

double number(const ldoc::ParamMap& s, const char* key, double otherwise) {
    const auto it = s.find(key);
    if (it == s.end())
        return otherwise;
    if (const auto* d = std::get_if<double>(&it->second))
        return *d;
    if (const auto* i = std::get_if<std::int64_t>(&it->second))
        return double(*i);
    return otherwise;
}
QString words(const ldoc::ParamMap& s, const char* key, const char* otherwise = "") {
    const auto it = s.find(key);
    const auto* text = it == s.end() ? nullptr : std::get_if<std::string>(&it->second);
    return text ? QString::fromStdString(*text) : QString::fromLatin1(otherwise);
}
bool flag(const ldoc::ParamMap& s, const char* key) {
    const auto it = s.find(key);
    const auto* on = it == s.end() ? nullptr : std::get_if<bool>(&it->second);
    return on && *on;
}
QColor colour(const ldoc::ParamMap& s, const char* key, const char* otherwise) {
    const QColor c(words(s, key, otherwise));
    return c.isValid() ? c : QColor(QLatin1String(otherwise));
}
QColor packed(std::uint32_t rgb, double alpha = 1.0) {
    QColor c = QColor::fromRgb(rgb & 0xFFFFFFU);
    c.setAlphaF(float(std::clamp(alpha, 0.0, 1.0)));
    return c;
}

QImage blank(int w, int h) {
    QImage image(w, h, QImage::Format_RGBA8888_Premultiplied);
    image.fill(Qt::transparent);
    return image;
}

lcut::ImagePtr taken(const QImage& image) {
    auto out = std::make_shared<lcut::Image>(image.width(), image.height());
    out->opaque = true;
    for (int y = 0; y < image.height(); ++y) {
        std::memcpy(out->row(y), image.constScanLine(y), out->stride());
        for (int x = 0; x < image.width() && out->opaque; ++x)
            out->opaque = out->row(y)[x * 4 + 3] == 255;
    }
    return out;
}

/// Three passes of an average is as near a bell curve as an eye can tell.
void soften(QImage& image, double radius) {
    const int r = int(std::lround(radius / 2.0));
    if (r < 1)
        return;
    const auto smear = [r](std::uint8_t* at, int count, int step) {
        std::vector<std::uint8_t> line(std::size_t(count) * 4);
        for (int i = 0; i < count; ++i)
            std::memcpy(&line[std::size_t(i) * 4], at + i * step, 4);
        for (int c = 0; c < 4; ++c) {
            int sum = 0;
            const auto pick = [&](int i) {
                return i < 0 || i >= count ? 0 : int(line[std::size_t(i) * 4 + std::size_t(c)]);
            };
            for (int i = -r; i <= r; ++i)
                sum += pick(i);
            for (int i = 0; i < count; ++i) {
                at[i * step + c] = std::uint8_t(sum / (2 * r + 1));
                sum += pick(i + r + 1) - pick(i - r);
            }
        }
    };
    for (int pass = 0; pass < 3; ++pass) {
        for (int y = 0; y < image.height(); ++y)
            smear(image.scanLine(y), image.width(), 4);
        for (int x = 0; x < image.width(); ++x)
            smear(image.bits() + x * 4, image.height(), int(image.bytesPerLine()));
    }
}

// ---- titles ----------------------------------------------------------------------------------

QImage title(const Clip& clip, Frame into, int w, int h) {
    QImage image = blank(w, h);
    QPainter p(&image);
    p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing |
                     QPainter::SmoothPixmapTransform);
    const ldoc::ParamMap& s = clip.settings;
    // Sizes are pixels of a frame 1080 lines high, so a title looks the same on any.
    const double unit = h / 1080.0;
    QFont font(words(s, "font", "Inter"));
    font.setPixelSize(std::max(1, int(std::lround(number(s, "size", 96.0) * unit))));
    font.setWeight(flag(s, "bold") ? QFont::Bold : QFont::Medium);
    font.setItalic(flag(s, "italic"));
    font.setUnderline(flag(s, "underline"));
    font.setLetterSpacing(QFont::AbsoluteSpacing, number(s, "tracking", 0.0) * unit);
    const QFontMetricsF metrics(font);
    const QStringList lines = words(s, "text").split(QLatin1Char('\n'));
    const double leading = metrics.height() * number(s, "leading", 1.0);
    const double tall = leading * double(lines.size());
    double wide = 0.0;
    for (const QString& line : lines)
        wide = std::max(wide, metrics.horizontalAdvance(line));

    const QString align = words(s, "align", "center");
    const double share = align == QLatin1String("left")    ? 0.0
                         : align == QLatin1String("right") ? 1.0
                                                           : 0.5;
    const double x = number(s, "x", 0.5) * w;
    double y = number(s, "y", 0.5) * h - tall / 2.0;
    if (flag(s, "scroll"))
        // From just under the frame to just over it in the length of the clip.
        y = h - (h + tall) * (double(into) + 0.5) / double(std::max<Frame>(1, clip.duration));

    const double box = number(s, "background", 0.0);
    if (box > 0.0) {
        QColor fill = colour(s, "background_color", "#000000");
        fill.setAlphaF(float(std::clamp(box, 0.0, 1.0)));
        const double pad = metrics.height() * 0.3;
        p.setPen(Qt::NoPen);
        p.setBrush(fill);
        p.drawRoundedRect(QRectF(x - wide * share - pad, y - pad * 0.5, wide + pad * 2,
                                 tall + pad),
                          number(s, "corner", 0.0) * unit, number(s, "corner", 0.0) * unit);
    }

    QPainterPath letters;
    for (qsizetype i = 0; i < lines.size(); ++i) {
        const double length = metrics.horizontalAdvance(lines[i]);
        letters.addText(QPointF(x - length * share,
                                y + leading * double(i) + (leading - metrics.height()) / 2 +
                                    metrics.ascent()),
                        font, lines[i]);
    }
    letters.setFillRule(Qt::WindingFill);
    if (const double shadow = number(s, "shadow", 0.0); shadow > 0.0) {
        QImage under = blank(w, h);
        QPainter q(&under);
        q.setRenderHint(QPainter::Antialiasing);
        const double off = number(s, "shadow_offset", 4.0) * unit;
        q.translate(off, off);
        QColor fill = colour(s, "shadow_color", "#000000");
        fill.setAlphaF(float(std::clamp(shadow, 0.0, 1.0)));
        q.fillPath(letters, fill);
        q.end();
        soften(under, number(s, "shadow_blur", 8.0) * unit);
        p.drawImage(0, 0, under);
    }
    if (const double stroke = number(s, "stroke", 0.0) * unit; stroke > 0.0)
        p.strokePath(letters, QPen(colour(s, "stroke_color", "#000000"), stroke * 2.0,
                                   Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.fillPath(letters, colour(s, "color", "#ffffff"));
    return image;
}

// ---- generators ------------------------------------------------------------------------------

QImage four_colours(const ldoc::ParamMap& s, int w, int h) {
    const std::array corners = {colour(s, "color", "#000000"), colour(s, "color2", "#ffffff"),
                                colour(s, "color3", "#000000"), colour(s, "color4", "#ffffff")};
    QImage image = blank(w, h);
    for (int y = 0; y < h; ++y) {
        const double v = h > 1 ? double(y) / (h - 1) : 0.0;
        std::uint8_t* px = image.scanLine(y);
        for (int x = 0; x < w; ++x, px += 4) {
            const double u = w > 1 ? double(x) / (w - 1) : 0.0;
            const auto mix = [&](auto channel) {
                const double top = (corners[0].*channel)() * (1 - u) + (corners[1].*channel)() * u;
                const double low = (corners[2].*channel)() * (1 - u) + (corners[3].*channel)() * u;
                return std::uint8_t(std::lround(top * (1 - v) + low * v));
            };
            px[0] = mix(&QColor::red);
            px[1] = mix(&QColor::green);
            px[2] = mix(&QColor::blue);
            px[3] = 255;
        }
    }
    return image;
}

/// The standard-definition test pattern: seven bars at three quarters, the reversed blues, and
/// the row that black level is set by.
QImage bars(int w, int h) {
    QImage image = blank(w, h);
    QPainter p(&image);
    const auto fill = [&](double x, double y, double wide, double tall, int rgb) {
        const int x0 = int(std::lround(x * w));
        const int y0 = int(std::lround(y * h));
        p.fillRect(QRect(x0, y0, int(std::lround((x + wide) * w)) - x0,
                         int(std::lround((y + tall) * h)) - y0),
                   QColor::fromRgb(QRgb(rgb)));
    };
    const std::array top = {0xbfbfbf, 0xbfbf00, 0x00bfbf, 0x00bf00, 0xbf00bf, 0xbf0000, 0x0000bf};
    const std::array mid = {0x0000bf, 0x131313, 0xbf00bf, 0x131313, 0x00bfbf, 0x131313, 0xbfbfbf};
    for (std::size_t i = 0; i < 7; ++i) {
        fill(double(i) / 7, 0, 1.0 / 7, 0.67, top[i]);
        fill(double(i) / 7, 0.67, 1.0 / 7, 0.08, mid[i]);
    }
    const double sixth = 5.0 / 28;
    fill(0, 0.75, sixth, 0.25, 0x00214c);
    fill(sixth, 0.75, sixth, 0.25, 0xffffff);
    fill(sixth * 2, 0.75, sixth, 0.25, 0x32006a);
    fill(sixth * 3, 0.75, sixth, 0.25, 0x131313);
    fill(5.0 / 7, 0.75, 1.0 / 21, 0.25, 0x090909);
    fill(5.0 / 7 + 1.0 / 21, 0.75, 1.0 / 21, 0.25, 0x131313);
    fill(5.0 / 7 + 2.0 / 21, 0.75, 1.0 / 21, 0.25, 0x1d1d1d);
    fill(6.0 / 7, 0.75, 1.0 / 7, 0.25, 0x131313);
    return image;
}

// ---- the project's graphics ------------------------------------------------------------------

using Find = std::function<std::shared_ptr<const ldoc::Graphic>(const std::string&)>;

/// Paint a graphic as its page would, as far as a painter can: its layers, their keyframes and
/// their looks. Its script is not run.
void paint(QPainter& p, const ldoc::Graphic& g, double at, const Find& find, int depth);

void paint_layer(QPainter& p, const ldoc::Layer& l, double at, const Find& find, int depth) {
    const auto value = [&](const ldoc::Channel& c) {
        // Between two frames too: a timeline seldom runs at the rate a graphic was drawn at.
        const auto frame = Frame(std::floor(at));
        const double a = c.value_at(frame);
        return a + (c.value_at(frame + 1) - a) * (at - double(frame));
    };
    const double w = value(l.width);
    const double h = value(l.height);
    const double opacity = std::clamp(value(l.opacity), 0.0, 1.0);
    if (w <= 0.0 || h <= 0.0 || opacity <= 0.0)
        return;
    const ldoc::Look& look = l.look;
    p.save();
    p.translate(value(l.x) + w / 2, value(l.y) + h / 2);
    p.rotate(value(l.rotation));
    p.translate(-w / 2, -h / 2);
    p.setOpacity(p.opacity() * opacity);

    const QRectF box(0, 0, w, h);
    QBrush brush(packed(l.color));
    if (look.gradient) {
        // CSS's angle: the line through the middle, long enough to reach the corners.
        const double a = look.gradient_angle * std::numbers::pi / 180.0;
        const double reach = (std::abs(w * std::sin(a)) + std::abs(h * std::cos(a))) / 2;
        const QPointF dir(std::sin(a) * reach, -std::cos(a) * reach);
        QLinearGradient sweep(box.center() - dir, box.center() + dir);
        sweep.setColorAt(0, packed(l.color));
        sweep.setColorAt(1, packed(look.color2));
        brush = sweep;
    }

    QPainterPath shape;
    switch (l.kind) {
    case ldoc::LayerKind::Rect:
        shape.addRoundedRect(box, std::min({look.radius, w / 2, h / 2}),
                             std::min({look.radius, w / 2, h / 2}));
        break;
    case ldoc::LayerKind::Ellipse:
        shape.addEllipse(box);
        break;
    case ldoc::LayerKind::Text: {
        QFont font(look.font.empty() ? QStringLiteral("Inter")
                                     : QString::fromStdString(look.font));
        font.setPixelSize(std::max(1, int(std::lround(l.font_size))));
        font.setWeight(QFont::Weight(std::clamp(look.weight, 1, 1000)));
        font.setItalic(look.italic);
        font.setLetterSpacing(QFont::AbsoluteSpacing, look.letter_spacing);
        const QFontMetricsF metrics(font);
        const double line = l.font_size * 1.2 * look.line_height;
        QStringList lines;
        for (const QString& paragraph : QString::fromStdString(l.text).split(QLatin1Char('\n'))) {
            if (!look.wrap) {
                lines << paragraph;
                continue;
            }
            QString held;
            for (const QString& word : paragraph.split(QLatin1Char(' '))) {
                const QString longer = held.isEmpty() ? word : held + QLatin1Char(' ') + word;
                if (!held.isEmpty() && metrics.horizontalAdvance(longer) > w) {
                    lines << held;
                    held = word;
                } else {
                    held = longer;
                }
            }
            lines << held;
        }
        double y = (h - line * double(lines.size())) / 2;
        for (const QString& text : lines) {
            const double length = metrics.horizontalAdvance(text);
            const double k = look.fit && length > w ? w / length : 1.0;
            const double x = look.align == "center"  ? (w - length * k) / 2
                             : look.align == "right" ? w - length * k
                                                     : 0.0;
            QPainterPath one;
            one.addText(0, 0, font, text);
            shape.addPath(QTransform()
                              .translate(x, y + (line - metrics.height()) / 2 + metrics.ascent())
                              .scale(k, 1)
                              .map(one));
            y += line;
        }
        shape.setFillRule(Qt::WindingFill);
        break;
    }
    case ldoc::LayerKind::Image: {
        const QImage still(QString::fromStdString(l.source));
        if (!still.isNull()) {
            const double kx = w / still.width();
            const double ky = h / still.height();
            const double k = look.image_fit == "cover" ? std::max(kx, ky) : std::min(kx, ky);
            QRectF to = box;
            if (look.image_fit != "fill")
                to = QRectF((w - still.width() * k) / 2, (h - still.height() * k) / 2,
                            still.width() * k, still.height() * k);
            p.setClipRect(box);
            p.drawImage(to, still);
        }
        p.restore();
        return;
    }
    case ldoc::LayerKind::Composition:
        if (const auto inner = depth < 8 ? find(l.source) : nullptr) {
            p.scale(w / inner->width, h / inner->height);
            paint(p, *inner, at - double(l.in), find, depth + 1);
        }
        p.restore();
        return;
    }

    if (look.shadow_opacity > 0.0) {
        // Softened on a picture of its own, a little bigger than the shape.
        const double pad = look.shadow_blur * 1.5 + 2;
        const QRectF around = shape.boundingRect().adjusted(-pad, -pad, pad, pad);
        const double k = std::hypot(p.worldTransform().m11(), p.worldTransform().m12());
        QImage under = blank(std::max(1, int(around.width() * k)),
                             std::max(1, int(around.height() * k)));
        QPainter q(&under);
        q.setRenderHint(QPainter::Antialiasing);
        q.scale(under.width() / around.width(), under.height() / around.height());
        q.translate(-around.topLeft());
        q.fillPath(shape, packed(look.shadow_color, look.shadow_opacity));
        q.end();
        soften(under, look.shadow_blur * k);
        p.drawImage(around.translated(look.shadow_x, look.shadow_y), under);
    }
    p.fillPath(shape, brush);
    if (look.border > 0.0 && l.kind != ldoc::LayerKind::Text)
        p.strokePath(shape, QPen(packed(look.border_color), look.border));
    p.restore();
}

void paint(QPainter& p, const ldoc::Graphic& g, double at, const Find& find, int depth) {
    const auto on = [&](const ldoc::Layer& l) {
        return l.visible && at >= double(l.in) && at < double(l.out.value_or(g.duration + 1));
    };
    for (const ldoc::Layer& l : g.layers) {
        // A layer something else is cut out by is that something's shape and not itself seen.
        const bool cutter = std::ranges::any_of(
            g.layers, [&](const ldoc::Layer& o) { return !o.mask.is_nil() && o.mask == l.id; });
        if (!on(l) || cutter)
            continue;
        const ldoc::Layer* mask = l.mask.is_nil() ? nullptr : g.layer(l.mask);
        if (!mask && l.look.blur <= 0.0) {
            paint_layer(p, l, at, find, depth);
            continue;
        }
        const QTransform t = p.worldTransform();
        QImage apart = blank(p.device()->width(), p.device()->height());
        QPainter q(&apart);
        q.setRenderHints(p.renderHints());
        q.setWorldTransform(t);
        paint_layer(q, l, at, find, depth);
        q.end();
        if (l.look.blur > 0.0)
            soften(apart, l.look.blur * std::hypot(t.m11(), t.m12()));
        if (mask) {
            QImage hole = blank(apart.width(), apart.height());
            QPainter r(&hole);
            r.setRenderHints(p.renderHints());
            r.setWorldTransform(t);
            paint_layer(r, *mask, at, find, depth);
            r.end();
            QPainter cut(&apart);
            cut.setCompositionMode(QPainter::CompositionMode_DestinationIn);
            cut.drawImage(0, 0, hole);
        }
        p.save();
        p.resetTransform();
        p.drawImage(0, 0, apart);
        p.restore();
    }
}

} // namespace

std::shared_ptr<const ldoc::Graphic> EditPainter::graphic(const std::string& path) {
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(path, ec).time_since_epoch().count();
    if (ec)
        return nullptr;
    auto& [when, held] = graphics_[path];
    if (held && when == stamp)
        return held;
    held.reset();
    if (const auto text = lc::read_file(path))
        if (auto loaded = ldoc::graphic_from_json(*text))
            held = std::make_shared<const ldoc::Graphic>(std::move(loaded->document));
    when = stamp;
    return held;
}

lcut::ImagePtr EditPainter::draw(const Clip& clip, Frame into, double fps, int w, int h) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384)
        return nullptr;
    if (clip.generator == "graphic") {
        const auto g = graphic(clip.source);
        if (!g)
            return nullptr;
        // Fitted to the box and no bigger, like a file's frame would be.
        const double k = std::min(double(w) / g->width, double(h) / g->height);
        QImage image = blank(std::max(1, int(std::lround(g->width * k))),
                             std::max(1, int(std::lround(g->height * k))));
        QPainter p(&image);
        p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing |
                         QPainter::SmoothPixmapTransform);
        p.scale(k, k);
        const auto folder = std::filesystem::path(clip.source).parent_path();
        const Find find = [&](const std::string& id) -> std::shared_ptr<const ldoc::Graphic> {
            std::error_code ec;
            for (const auto& file : std::filesystem::directory_iterator(folder, ec))
                if (file.path().extension() == ".manim")
                    if (auto other = graphic(file.path().string());
                        other && other->id.to_string() == id)
                        return other;
            return nullptr;
        };
        const double at = clip.media_at(clip.start + into) / std::max(1.0, fps) * g->fps.hz();
        paint(p, *g, std::clamp(at, 0.0, double(std::max<Frame>(0, g->duration - 1))), find, 0);
        p.end();
        return taken(image);
    }

    const bool moving = clip.generator == "text" && flag(clip.settings, "scroll");
    std::string key = clip.generator + ' ' + std::to_string(w) + 'x' + std::to_string(h);
    for (const auto& [name, value] : clip.settings) {
        key += '\n' + name + '=';
        if (const auto* s = std::get_if<std::string>(&value))
            key += *s;
        else if (const auto* d = std::get_if<double>(&value))
            key += std::to_string(*d);
        else if (const auto* i = std::get_if<std::int64_t>(&value))
            key += std::to_string(*i);
        else if (const auto* b = std::get_if<bool>(&value))
            key += *b ? '1' : '0';
    }
    if (!moving)
        if (const auto it = drawn_.find(key); it != drawn_.end())
            return it->second;

    lcut::ImagePtr made;
    if (clip.generator == "text") {
        made = taken(title(clip, into, w, h));
    } else if (clip.generator == "solid") {
        QImage image = blank(w, h);
        image.fill(colour(clip.settings, "color", "#000000"));
        made = taken(image);
    } else if (clip.generator == "gradient") {
        made = taken(four_colours(clip.settings, w, h));
    } else if (clip.generator == "bars") {
        made = taken(bars(w, h));
    }
    if (made && !moving) {
        if (drawn_.size() > 16)
            drawn_.clear();
        drawn_[key] = made;
    }
    return made;
}

} // namespace munkicast::ui
