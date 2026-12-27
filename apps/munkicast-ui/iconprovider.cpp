// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "iconprovider.hpp"

#include <QColor>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <numbers>
#include <string_view>

namespace munkicast::ui {
namespace {

struct IconSpec {
    const char* name;
    const char* line;
    const char* fill;
    double weight;
};

constexpr IconSpec kIcons[] = {
    {"pointer", nullptr, "M4 2 L12.5 9 L8.6 9.4 L10.8 13.6 L8.9 14.5 L6.8 10.3 L4 13 Z", 1.3},
    {"trim", "M5.5 3 L3 3 L3 13 L5.5 13 M10.5 3 L13 3 L13 13 L10.5 13 M8 4.5 L8 11.5",
     "M7 8 L4.6 6 L4.6 10 Z M9 8 L11.4 6 L11.4 10 Z", 1.3},
    {"dynamic-trim", "M6 3 L4 3 L4 13 L6 13 M10 3 L12 3 L12 13 L10 13",
     "M7.2 5.6 L10 8 L7.2 10.4 Z M1 8 L2.8 6.4 L2.8 9.6 Z M15 8 L13.2 6.4 L13.2 9.6 Z", 1.3},
    {"blade", "M2 5.5 L14 5.5 L14 10.5 L2 10.5 Z M5 8 L6 8 M10 8 L11 8",
     "M7.3 7.2 L8.7 7.2 L8.7 8.8 L7.3 8.8 Z", 1.3},
    {"range",
     "M4 3 L4 13 M12 3 L12 13 M5.5 8 L10.5 8 M5.5 8 L7 6.6 M5.5 8 L7 9.4 M10.5 8 L9 6.6 M10.5 8 "
     "L9 9.4",
     nullptr, 1.3},
    {"insert", "M1.5 9 L5 9 L5 13 L1.5 13 M14.5 9 L11 9 L11 13 L14.5 13 M8 13 L8 7",
     "M5.5 2 L10.5 2 L10.5 6 L5.5 6 Z M8 14 L6.2 11.4 L9.8 11.4 Z", 1.3},
    {"overwrite", "M1.5 9 L14.5 9 L14.5 13 L1.5 13",
     "M4.5 2 L11.5 2 L11.5 5.5 L4.5 5.5 Z M8 9.6 L5.8 7 L10.2 7 Z M5 10.4 L11 10.4 L11 12 L5 12 "
     "Z",
     1.3},
    {"replace", "M5 13 L2 13 L2 8 L9 8 L9 13 L8 13 M12 9.5 A4 4 0 0 0 8.5 4 M7 4 L7 4",
     "M5 2.6 L9 1 L9 6 Z", 1.3},
    {"fit-fill",
     "M2 3 L2 13 M14 3 L14 13 M4 8 L12 8 M4 8 L6 6 M4 8 L6 10 M12 8 L10 6 M12 8 L10 10", nullptr,
     1.3},
    {"place-on-top", "M1.5 10 L14.5 10 L14.5 13.5 L1.5 13.5 Z M8 9 L8 7",
     "M4.5 2 L11.5 2 L11.5 6 L4.5 6 Z", 1.3},
    {"append", "M1.5 6 L7 6 L7 10 L1.5 10 Z", "M9 6 L14.5 6 L14.5 10 L9 10 Z", 1.3},
    {"ripple-overwrite", "M1.5 9 L14.5 9 L14.5 13 L1.5 13 M11 4 L14 4",
     "M3 2 L9 2 L9 5.5 L3 5.5 Z M15.6 4 L13 2.2 L13 5.8 Z M6 9.6 L4.2 7 L7.8 7 Z", 1.3},
    {"magnet", "M4 2.5 L4 8 A4 4 0 0 0 12 8 L12 2.5 M2.6 5.4 L5.4 5.4 M10.6 5.4 L13.4 5.4", nullptr,
     2.2},
    {"link",
     "M6.6 9.4 L9.4 6.6 M7.4 4.8 L9 3.2 A2.7 2.7 0 0 1 12.8 7 L11.2 8.6 M8.6 11.2 L7 12.8 A2.7 "
     "2.7 0 0 1 3.2 9 L4.8 7.4",
     nullptr, 1.3},
    {"lock", "M5.2 7 L5.2 5 A2.8 2.8 0 0 1 10.8 5 L10.8 7",
     "M3.6 7 L12.4 7 L12.4 13.4 L3.6 13.4 Z", 1.3},
    {"unlock", "M5.2 7 L5.2 4.4 A2.8 2.8 0 0 1 10.6 3.6 M3.8 7 L12.2 7 L12.2 13.2 L3.8 13.2 Z",
     nullptr, 1.3},
    {"flag", "M4 2 L4 14", "M4.6 2.5 L13 5.3 L4.6 8.6 Z", 1.3},
    {"marker", nullptr, "M4 2.5 L12 2.5 L12 9 L8 13.5 L4 9 Z", 1.3},
    {"zoom-fit",
     "M1.5 4.5 L1.5 11.5 M14.5 4.5 L14.5 11.5 M4 8 L12 8 M4 8 L5.8 6.4 M4 8 L5.8 9.6 M12 8 L10.2 "
     "6.4 M12 8 L10.2 9.6",
     nullptr, 1.3},
    {"zoom-detail", "M10.2 10.2 L14 14 M6.8 2.4 A4.4 4.4 0 1 0 6.81 2.4 M6.8 4.9 L6.8 8.7 M4.9 6.8 L8.7 6.8",
     nullptr, 1.3},
    {"minus", "M4 8 L12 8", nullptr, 1.3},
    {"plus", "M4 8 L12 8 M8 4 L8 12", nullptr, 1.3},
    {"speaker", "M10.4 5.6 A3.4 3.4 0 0 1 10.4 10.4 M12 3.8 A6 6 0 0 1 12 12.2",
     "M2 6 L4.6 6 L8.4 3 L8.4 13 L4.6 10 L2 10 Z", 1.3},
    {"speaker-off", "M10.6 6 L14 10 M14 6 L10.6 10",
     "M2 6 L4.6 6 L8.4 3 L8.4 13 L4.6 10 L2 10 Z", 1.3},
    {"picture", "M2 4 L14 4 L14 12 L2 12 Z", nullptr, 1.3},
    {"picture-off", "M2 4 L14 4 L14 12 L2 12 Z M2 13.5 L14 2.5", nullptr, 1.3},
    {"auto-select", "M2 4 L14 4 L14 12 L2 12 Z M6.6 6 L4.6 8 L6.6 10 M9.4 6 L11.4 8 L9.4 10",
     nullptr, 1.3},
    {"view", "M2 3.5 L14 3.5 L14 12.5 L2 12.5 Z M2 8 L14 8 M5.5 3.5 L5.5 8 M9.5 8 L9.5 12.5",
     nullptr, 1.3},
    {"play", nullptr, "M4.5 2.5 L13 8 L4.5 13.5 Z", 1.3},
    {"reverse", nullptr, "M11.5 2.5 L3 8 L11.5 13.5 Z", 1.3},
    {"stop", nullptr, "M3.5 3.5 L12.5 3.5 L12.5 12.5 L3.5 12.5 Z", 1.3},
    {"first", nullptr,
     "M2 3.5 L3.8 3.5 L3.8 12.5 L2 12.5 Z M9 3.5 L4.4 8 L9 12.5 Z M14 3.5 L9.4 8 L14 12.5 Z", 1.3},
    {"last", nullptr,
     "M14 3.5 L12.2 3.5 L12.2 12.5 L14 12.5 Z M7 3.5 L11.6 8 L7 12.5 Z M2 3.5 L6.6 8 L2 12.5 Z",
     1.3},
    {"loop", "M5 4 L11 4 A4 4 0 0 1 11 12 L5 12 A4 4 0 0 1 3 4.6", "M5.6 1.6 L5.6 6.4 L2 4 Z",
     1.3},
    {"match-frame", "M2 3.5 L14 3.5 L14 12.5 L2 12.5 Z", "M6 5.5 L10 5.5 L10 10.5 L6 10.5 Z", 1.3},
    {"mark-in", "M12 3 L12 13", "M11 3.4 L11 12.6 L4 8 Z", 1.3},
    {"mark-out", "M4 3 L4 13", "M5 3.4 L5 12.6 L12 8 Z", 1.3},
    {"next-edit", "M12.5 3 L12.5 13", "M4 3.5 L11 8 L4 12.5 Z", 1.3},
    {"previous-edit", "M3.5 3 L3.5 13", "M12 3.5 L5 8 L12 12.5 Z", 1.3},
    {"keyframe", nullptr, "M8 3 L13 8 L8 13 L3 8 Z", 1.3},
    {"keyframe-empty", "M8 3.5 L12.5 8 L8 12.5 L3.5 8 Z", nullptr, 1.3},
    {"reset", "M4 5 A5 5 0 1 1 3.2 9.4", "M6.4 1.6 L6.8 6.6 L2.2 4.6 Z", 1.3},
    {"right", "M6 4 L10 8 L6 12", nullptr, 1.3},
    {"left", "M10 4 L6 8 L10 12", nullptr, 1.3},
    {"down", "M4 6 L8 10 L12 6", nullptr, 1.3},
    {"up", "M4 10 L8 6 L12 10", nullptr, 1.3},
    {"grid", nullptr,
     "M2.5 2.5 L7 2.5 L7 7 L2.5 7 Z M9 2.5 L13.5 2.5 L13.5 7 L9 7 Z M2.5 9 L7 9 L7 13.5 L2.5 13.5 "
     "Z M9 9 L13.5 9 L13.5 13.5 L9 13.5 Z",
     1.3},
    {"list", "M2.5 4 L13.5 4 M2.5 8 L13.5 8 M2.5 12 L13.5 12", nullptr, 1.3},
    {"search", "M10.2 10.2 L14 14 M6.8 2.4 A4.4 4.4 0 1 0 6.81 2.4", nullptr, 1.3},
    {"mixer", "M4 2.5 L4 13.5 M8 2.5 L8 13.5 M12 2.5 L12 13.5",
     "M2.4 9 L5.6 9 L5.6 11 L2.4 11 Z M6.4 4 L9.6 4 L9.6 6 L6.4 6 Z M10.4 7 L13.6 7 L13.6 9 "
     "L10.4 9 Z",
     1.3},
    {"inspector", "M3 3 L13 13 M13 3 L3 13", nullptr, 1.8},
    {"effects",
     "M3 13 L10 6 M11.6 2 L11.6 4.6 M10.3 3.3 L12.9 3.3 M13.6 7 L13.6 9 M12.6 8 L14.6 8 M7 2.4 "
     "L7 4.4 M6 3.4 L8 3.4",
     nullptr, 1.6},
    {"pool", "M2 3 L14 3 L14 13 L2 13 Z", "M4 11 L6.8 6.6 L8.8 9.4 L10 8 L12 11 Z", 1.3},
    {"index", "M6 4 L14 4 M6 8 L14 8 M6 12 L14 12 M2 4 L3.4 4 M2 8 L3.4 8 M2 12 L3.4 12", nullptr,
     1.6},
    {"trash",
     "M3 4.5 L13 4.5 M6 4.5 L6 2.6 L10 2.6 L10 4.5 M4.4 4.5 L5 13.4 L11 13.4 L11.6 4.5 M7 7 L7 11 "
     "M9 7 L9 11",
     nullptr, 1.3},
    {"more", nullptr,
     "M2.4 7 L4.4 7 L4.4 9 L2.4 9 Z M7 7 L9 7 L9 9 L7 9 Z M11.6 7 L13.6 7 L13.6 9 L11.6 9 Z", 1.3},
    {"full-screen", "M2 6 L2 3 L5 3 M11 3 L14 3 L14 6 M14 10 L14 13 L11 13 M5 13 L2 13 L2 10",
     nullptr, 1.3},
    {"transform", "M3.5 3.5 L12.5 3.5 L12.5 12.5 L3.5 12.5 Z",
     "M2 2 L5 2 L5 5 L2 5 Z M11 2 L14 2 L14 5 L11 5 Z M2 11 L5 11 L5 14 L2 14 Z M11 11 L14 11 "
     "L14 14 L11 14 Z",
     1.3},
    {"filter", "M2.5 3.5 L13.5 3.5 L9.5 8.4 L9.5 13 L6.5 11.4 L6.5 8.4 Z", nullptr, 1.3},
    {"check", "M3.5 8.4 L6.6 11.6 L12.6 4.6", nullptr, 2.0},
    {"cut", "M4 2.5 L2.5 2.5 L2.5 13.5 L4 13.5 M12 2.5 L13.5 2.5 L13.5 13.5 L12 13.5",
     "M5 5 L11 5 L11 11 L5 11 Z", 1.3},
    {"folder", nullptr, "M2 3.5 L6.5 3.5 L8 5 L14 5 L14 13 L2 13 Z", 1.3},
    {"disk", "M2.5 4 L13.5 4 L13.5 12 L2.5 12 Z M2.5 9 L13.5 9",
     "M10.4 10 L12 10 L12 11.2 L10.4 11.2 Z", 1.3},
    {"star", nullptr,
     "M8 1.8 L9.9 6 L14.4 6.4 L11 9.4 L12 13.9 L8 11.5 L4 13.9 L5 9.4 L1.6 6.4 L6.1 6 Z", 1.3},
    {"flip-h", "M8 2 L8 14", "M6.5 4 L6.5 12 L1.5 12 Z M9.5 4 L9.5 12 L14.5 12 Z", 1.3},
    {"flip-v", "M2 8 L14 8", "M4 6.5 L12 6.5 L12 1.5 Z M4 9.5 L12 9.5 L12 14.5 Z", 1.3},
    {"close", "M4.5 4.5 L11.5 11.5 M11.5 4.5 L4.5 11.5", nullptr, 1.3},
    {"transition", "M2 3.5 L14 3.5 L14 12.5 L2 12.5 Z", "M2.5 12 L13.5 4 L13.5 12 Z", 1.3},
    {"title", "M4 3.5 L12 3.5 M8 3.5 L8 13", nullptr, 2.0},
    {"note", "M6 11.5 L6 3.5 L12.5 2.5 L12.5 10.5",
     "M6 11.6 A2 1.7 0 1 0 6 11.61 Z M12.5 10.6 A2 1.7 0 1 0 12.5 10.61 Z", 1.3},
    {"timeline", "M2 4 L14 4 M2 12 L14 12",
     "M2 6 L7 6 L7 10 L2 10 Z M8 6 L14 6 L14 10 L8 10 Z", 1.3},
    {"speed", "M2.6 11.5 A6 6 0 1 1 13.4 11.5 M8 9.6 L11 6.2", nullptr, 1.3},
};

/// Convert an SVG elliptical arc command into a QPainterPath arc using the SVG 1.1
/// endpoint-to-center parameterization.
void add_svg_arc(QPainterPath& path, double rx, double ry, double x_rot_deg, bool large_arc,
                 bool sweep, double x2, double y2) {
    const QPointF p1 = path.currentPosition();
    const double x1 = p1.x();
    const double y1 = p1.y();
    rx = std::abs(rx);
    ry = std::abs(ry);
    if (rx < 1e-6 || ry < 1e-6 || (std::abs(x1 - x2) < 1e-9 && std::abs(y1 - y2) < 1e-9)) {
        path.lineTo(x2, y2);
        return;
    }
    const double phi = x_rot_deg * std::numbers::pi / 180.0;
    const double cos_p = std::cos(phi);
    const double sin_p = std::sin(phi);
    const double dx2 = (x1 - x2) / 2.0;
    const double dy2 = (y1 - y2) / 2.0;
    const double x1p = cos_p * dx2 + sin_p * dy2;
    const double y1p = -sin_p * dx2 + cos_p * dy2;

    double rx2 = rx * rx;
    double ry2 = ry * ry;
    const double x1p2 = x1p * x1p;
    const double y1p2 = y1p * y1p;
    const double lambda = x1p2 / rx2 + y1p2 / ry2;
    if (lambda > 1.0) {
        const double s = std::sqrt(lambda);
        rx *= s;
        ry *= s;
        rx2 = rx * rx;
        ry2 = ry * ry;
    }

    const double num = std::max(0.0, rx2 * ry2 - rx2 * y1p2 - ry2 * x1p2);
    const double den = rx2 * y1p2 + ry2 * x1p2;
    const double factor = (large_arc == sweep ? -1.0 : 1.0) * std::sqrt(num / std::max(1e-12, den));
    const double cxp = factor * (rx * y1p / ry);
    const double cyp = factor * (-ry * x1p / rx);

    const double cx = cos_p * cxp - sin_p * cyp + (x1 + x2) / 2.0;
    const double cy = sin_p * cxp + cos_p * cyp + (y1 + y2) / 2.0;

    const auto angle = [](double ux, double uy, double vx, double vy) {
        const double dot = ux * vx + uy * vy;
        const double len = std::hypot(ux, uy) * std::hypot(vx, vy);
        double a = std::acos(std::clamp(dot / std::max(1e-12, len), -1.0, 1.0));
        if (ux * vy - uy * vx < 0.0)
            a = -a;
        return a;
    };

    const double vx = (x1p - cxp) / rx;
    const double vy = (y1p - cyp) / ry;
    const double wx = (-x1p - cxp) / rx;
    const double wy = (-y1p - cyp) / ry;

    const double theta1 = angle(1.0, 0.0, vx, vy);
    double dtheta = angle(vx, vy, wx, wy);
    if (!sweep && dtheta > 0.0)
        dtheta -= 2.0 * std::numbers::pi;
    else if (sweep && dtheta < 0.0)
        dtheta += 2.0 * std::numbers::pi;

    // Qt's arcTo measures angles counter-clockwise from 3 o'clock in screen (Y-down) coordinates.
    const double start_deg = -theta1 * 180.0 / std::numbers::pi;
    const double sweep_deg = -dtheta * 180.0 / std::numbers::pi;
    path.arcTo(QRectF(cx - rx, cy - ry, 2.0 * rx, 2.0 * ry), start_deg, sweep_deg);
}

QPainterPath parse_svg_path(const char* text) {
    QPainterPath path;
    if (!text)
        return path;
    const char* p = text;
    auto skip = [&] {
        while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n')
            ++p;
    };
    auto next_num = [&] {
        skip();
        char* end = nullptr;
        const double v = std::strtod(p, &end);
        p = end;
        return v;
    };
    char cmd = 0;
    while (*p) {
        skip();
        if (!*p)
            break;
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) {
            cmd = *p++;
        }
        switch (cmd) {
        case 'M': {
            const double x = next_num();
            const double y = next_num();
            path.moveTo(x, y);
            cmd = 'L';
            break;
        }
        case 'L': {
            const double x = next_num();
            const double y = next_num();
            path.lineTo(x, y);
            break;
        }
        case 'A': {
            const double rx = next_num();
            const double ry = next_num();
            const double rot = next_num();
            const bool large = next_num() != 0.0;
            const bool sweep = next_num() != 0.0;
            const double x = next_num();
            const double y = next_num();
            add_svg_arc(path, rx, ry, rot, large, sweep, x, y);
            break;
        }
        case 'Z':
        case 'z':
            path.closeSubpath();
            cmd = 0;
            break;
        default:
            ++p;
            break;
        }
    }
    return path;
}

struct ParsedIcon {
    QPainterPath line;
    QPainterPath fill;
    double weight = 1.3;
    bool has_line = false;
    bool has_fill = false;
};

const QHash<QString, ParsedIcon>& icon_table() {
    static const QHash<QString, ParsedIcon> table = [] {
        QHash<QString, ParsedIcon> out;
        out.reserve(static_cast<int>(std::size(kIcons)));
        for (const IconSpec& spec : kIcons) {
            ParsedIcon parsed;
            parsed.weight = spec.weight;
            if (spec.line) {
                parsed.line = parse_svg_path(spec.line);
                parsed.has_line = true;
            }
            if (spec.fill) {
                parsed.fill = parse_svg_path(spec.fill);
                parsed.has_fill = true;
            }
            out.insert(QString::fromLatin1(spec.name), std::move(parsed));
        }
        return out;
    }();
    return table;
}

} // namespace

EditIconProvider::EditIconProvider() : QQuickImageProvider(QQuickImageProvider::Image) {}

QImage EditIconProvider::requestImage(const QString& id, QSize* size, const QSize& requestedSize) {
    // Format: "<name>/<hexColor>" or "stars-<0..5>/<litHex>/<dimHex>"
    const qsizetype slash = id.indexOf(QLatin1Char('/'));
    if (slash <= 0)
        return {};
    const QString name = id.left(slash);
    const QString rest = id.mid(slash + 1);

    if (name.startsWith(QLatin1String("stars-"))) {
        const int rating = std::clamp(name.mid(6).toInt(), 0, 5);
        const qsizetype slash2 = rest.indexOf(QLatin1Char('/'));
        const QString lit_hex = slash2 > 0 ? rest.left(slash2) : rest;
        const QString dim_hex = slash2 > 0 ? rest.mid(slash2 + 1) : lit_hex;
        const int side = requestedSize.isValid() && requestedSize.height() > 0
                             ? std::clamp(requestedSize.height(), 1, 128)
                             : 10;
        const QString cache_key = QStringLiteral("%1/%2/%3").arg(id).arg(side);
        {
            const std::scoped_lock lock(mutex_);
            if (const auto it = cache_.constFind(cache_key); it != cache_.constEnd()) {
                if (size)
                    *size = it->size();
                return *it;
            }
        }
        const auto& table = icon_table();
        const auto star_it = table.constFind(QStringLiteral("star"));
        if (star_it == table.constEnd())
            return {};
        const QColor lit(QLatin1Char('#') + lit_hex);
        QColor dim(QLatin1Char('#') + dim_hex);
        dim.setAlphaF(dim.alphaF() * 0.3F);
        QImage img(side * 5, side, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::transparent);
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        const double s = double(side) / 16.0;
        for (int i = 0; i < 5; ++i) {
            p.save();
            p.translate(double(i * side), 0.0);
            p.scale(s, s);
            p.setBrush(i < rating ? lit : dim);
            p.drawPath(star_it->fill);
            p.restore();
        }
        p.end();
        {
            const std::scoped_lock lock(mutex_);
            if (cache_.size() > 1024)
                cache_.clear();
            cache_.insert(cache_key, img);
        }
        if (size)
            *size = img.size();
        return img;
    }

    const QString color_hex = rest;
    const int px =
        std::clamp(std::max(requestedSize.width(), requestedSize.height()), 1, 256);
    const int side = requestedSize.isValid() && px > 0 ? px : 16;

    const QString cache_key = QStringLiteral("%1/%2/%3").arg(name, color_hex).arg(side);
    {
        const std::scoped_lock lock(mutex_);
        if (const auto it = cache_.constFind(cache_key); it != cache_.constEnd()) {
            if (size)
                *size = it->size();
            return *it;
        }
    }

    const auto& table = icon_table();
    const auto it = table.constFind(name);
    if (it == table.constEnd())
        return {};

    const QColor ink(QLatin1Char('#') + color_hex);
    QImage img(side, side, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.scale(double(side) / 16.0, double(side) / 16.0);
    if (it->has_line) {
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(ink, it->weight, Qt::SolidLine, Qt::RoundCap, Qt::MiterJoin));
        p.drawPath(it->line);
    }
    if (it->has_fill) {
        p.setPen(Qt::NoPen);
        p.setBrush(ink);
        p.drawPath(it->fill);
    }
    p.end();

    {
        const std::scoped_lock lock(mutex_);
        if (cache_.size() > 1024)
            cache_.clear();
        cache_.insert(cache_key, img);
    }
    if (size)
        *size = img.size();
    return img;
}

} // namespace munkicast::ui
