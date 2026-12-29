// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "editcheck.hpp"

#include "checkhands.hpp"
#include "clipart.hpp"
#include "document.hpp"
#include "edit.hpp"
#include "editengine.hpp"
#include "media.hpp"
#include "theme.hpp"
#include "workspace.hpp"

#include <ldoc/edits.hpp>
#include <lsession/actions.hpp>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QKeyEvent>
#include <QKeySequence>
#include <QGuiApplication>
#include <QWindow>
#include <QMouseEvent>
#include <QProcess>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QVideoFrame>
#include <QVideoSink>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace munkicast::ui {

namespace {

bool make_media(const QString& file, const QString& color, int hz) {
    QProcess ffmpeg;
    ffmpeg.start(QStandardPaths::findExecutable(QStringLiteral("ffmpeg")),
                 {"-v", "error", "-y", "-f", "lavfi", "-i",
                  QStringLiteral("color=%1:size=320x180:rate=30:duration=6").arg(color), "-f",
                  "lavfi", "-i", QStringLiteral("sine=frequency=%1:duration=6").arg(hz), "-vf",
                  "scale=out_color_matrix=bt709:out_range=tv,format=yuv420p", "-colorspace",
                  "bt709", "-color_range", "tv", "-c:v", "libx264", "-c:a", "aac", "-shortest",
                  file});
    return ffmpeg.waitForFinished(30000) && ffmpeg.exitCode() == 0 && QFileInfo(file).size() > 0;
}

/// Four shots the size a camera makes them, with something going on in them, and a music bed.
bool make_footage(const QString& folder) {
    struct Shot {
        const char* name;
        const char* picture;
        const char* sound;
    };
    const Shot shots[] = {
        {"Harbour.mp4", "gradients=s=480x270:r=30:d=8:c0=0x18324a:c1=0xd9824a:c2=0x5b2a4f:n=3:speed=0.03",
         "anoisesrc=c=pink:a=0.25:d=8,tremolo=f=0.4:d=0.9"},
        {"Fern.mp4", "mandelbrot=s=480x270:r=30:start_scale=1.6:end_scale=0.4:end_pts=240,"
                     "hue=h=80:s=0.7",
         "sine=f=220:d=8,tremolo=f=3:d=0.8,volume=0.7"},
        {"City.mp4", "testsrc2=s=480x270:r=30:d=8,hue=s=0.45,eq=brightness=-0.12",
         "anoisesrc=c=brown:a=0.6:d=8,tremolo=f=1.3:d=0.7"},
        {"Lamps.mp4", "gradients=s=480x270:r=30:d=8:c0=0x101820:c1=0xf2c14e:c2=0x2a6f6b:n=3:type=radial:"
                      "speed=0.02",
         "sine=f=330:d=8,tremolo=f=0.7:d=0.95,volume=0.6"},
    };
    std::vector<std::unique_ptr<QProcess>> running;
    const auto begin = [&](const QStringList& args) {
        running.push_back(std::make_unique<QProcess>());
        running.back()->start(QStandardPaths::findExecutable(QStringLiteral("ffmpeg")),
                              QStringList{"-v", "error", "-y"} + args);
    };
    for (const Shot& shot : shots)
        begin({"-f", "lavfi", "-i", QLatin1String(shot.picture), "-f", "lavfi", "-i",
               QLatin1String(shot.sound), "-t", "8", "-vf",
               "scale=1920:1080:flags=bilinear:out_color_matrix=bt709:out_range=tv,format=yuv420p",
               "-colorspace", "bt709", "-color_range", "tv", "-c:v", "libx264", "-preset",
               "veryfast", "-g", "60", "-c:a", "aac", "-ar", "48000", "-ac", "2",
               folder + QLatin1Char('/') + QLatin1String(shot.name)});
    begin({"-f", "lavfi", "-i", "sine=f=110:d=30,tremolo=f=2:d=0.6,volume=0.5", "-ar", "48000", "-ac",
           "2", folder + QStringLiteral("/Music.wav")});
    bool good = true;
    for (const auto& process : running)
        good = process->waitForFinished(60000) && process->exitCode() == 0 && good;
    return good;
}

} // namespace

int check_edit_page(QQmlEngine& engine, QQuickWindow& window, const QString& shots) {
    int failures = 0;
    int checks = 0;
    const auto report = [&](bool good, const char* what) {
        ++checks;
        failures += good ? 0 : 1;
        std::fprintf(stderr, "  %s %s\n", good ? "ok  " : "FAIL", what);
        return good;
    };
    auto* edit = engine.singletonInstance<Edit*>("MunkiCast", "Edit");
    auto* media = engine.singletonInstance<Media*>("MunkiCast", "Media");
    auto* document = engine.singletonInstance<Document*>("MunkiCast", "Document");
    auto* workspace = engine.singletonInstance<Workspace*>("MunkiCast", "Workspace");
    if (!edit || !media || !document || !workspace)
        return 1;
    QStringList notices;
    QObject::connect(edit, &Edit::notice, &window, [&](const QString& n) { notices << n; });
    QObject::connect(media, &Media::notice, &window, [&](const QString& n) { notices << n; });

    const Hands hands(window, *edit);
    /// Every picture clip, for when something went wrong: where it is and what of its file.
    const auto where = [&] {
        for (const ldoc::Track& t : edit->current()->tracks) {
            if (t.kind != ldoc::TrackKind::Video)
                continue;
            std::fprintf(stderr, "    %s:", t.name.c_str());
            for (const ldoc::Clip& c : t.clips)
                std::fprintf(stderr, " [%lld-%lld from %lld]", static_cast<long long>(c.start),
                             static_cast<long long>(c.end()), static_cast<long long>(c.source_in));
            std::fprintf(stderr, " at %d, %.2f px a frame\n", edit->playhead(), hands.scale());
        }
    };
    const auto shot = [&](const char* name) {
        if (shots.isEmpty())
            return;
        QDir().mkpath(shots);
        hands.wait(350);
        window.grabWindow().save(shots + QLatin1Char('/') + QLatin1String(name) +
                                 QStringLiteral(".png"));
    };

    // ---- a project with three shots in it -------------------------------------------------
    std::fprintf(stderr, "edit page: setting up\n");
    const QTemporaryDir home;
    const QString project = home.path() + QStringLiteral("/Edit Check");
    report(document->createProject(project, QStringLiteral("Edit Check")), "a project can be made");
    report(QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
                   .startsWith(QDir::tempPath()) ||
               QStandardPaths::isTestModeEnabled(),
           "and is remembered in a settings folder of the check's own");
    const QString red = project + QStringLiteral("/Clips/a red.mp4");
    const QString green = project + QStringLiteral("/Clips/b green.mp4");
    const QString blue = project + QStringLiteral("/Clips/c blue.mp4");
    report(make_media(red, QStringLiteral("0xC02020"), 440) &&
               make_media(green, QStringLiteral("0x20C020"), 660) &&
               make_media(blue, QStringLiteral("0x2020C0"), 880),
           "three shots can be made to cut with");
    workspace->showWorkspace(QStringLiteral("Edit"));
    media->openBinById(QStringLiteral("Clips"));
    media->refresh();
    edit->createTimeline(QStringLiteral("Edit Check"));
    hands.wait(200);
    for (const char* panel : {"edit-bins", "edit-effects", "edit-source", "edit-program",
                              "edit-timeline", "edit-properties", "edit-audio"})
        if (!workspace->layoutHasPanel(QLatin1String(panel)))
            workspace->openPanel(QLatin1String(panel));
    hands.wait(200);
    if (!report(edit->hasTimeline() && hands.lanes(), "the page opens with a timeline on it"))
        return failures;

    // The first tracks of each kind, read fresh every time: a command replaces the document.
    const auto track = [&](ldoc::TrackKind kind, int number = 0) -> const ldoc::Track* {
        for (const ldoc::Track& t : edit->current()->tracks)
            if (t.kind == kind && number-- == 0)
                return &t;
        return nullptr;
    };
    const auto pictures = [&]() -> const std::vector<ldoc::Clip>& {
        return track(ldoc::TrackKind::Video)->clips;
    };
    const auto sounds = [&]() -> const std::vector<ldoc::Clip>& {
        return track(ldoc::TrackKind::Audio)->clips;
    };
    const auto length = [&] { return int(edit->current()->duration()); };
    /// Whatever was done, undone; the document has to be exactly what it was.
    const auto undone = [&](const ldoc::Timeline& before) {
        // Nothing done is not something undone, and undoing it would take back the last thing.
        if (edit->current()->tracks == before.tracks && edit->current()->markers == before.markers)
            return false;
        hands.key(Qt::Key_Z, kCtrl);
        const ldoc::Timeline& now = *edit->current();
        return now.tracks == before.tracks && now.markers == before.markers &&
               now.in_point == before.in_point && now.out_point == before.out_point;
    };
    const auto snapshot = [&] { return *edit->current(); };
    /// Undone step by step until it is what it was then.
    const auto back_to = [&](const ldoc::Timeline& before) {
        for (int i = 0; i < 40 && edit->canUndo() && edit->current()->tracks != before.tracks; ++i)
            hands.key(Qt::Key_Z, kCtrl);
    };
    /// A clip as it was in one of those.
    const auto held = [](const ldoc::Timeline& t, const ldoc::Id& id) -> const ldoc::Clip& {
        return *ldoc::track_of(t, id)->clip(id);
    };

    // Three clips laid end to end by dropping them from the pool with the mouse.
    std::fprintf(stderr, "edit page: laying clips\n");
    {
        hands.until([&] { return hands.all(QStringLiteral("poolFileRow")).size() == 3; });
        const auto rows = hands.all(QStringLiteral("poolFileRow"));
        report(rows.size() == 3, "the media pool shows the three files");
        for (const QString& file : {red, green, blue}) {
            const int had = int(pictures().size());
            for (QQuickItem* row : hands.all(QStringLiteral("poolFileRow")))
                if (row->property("path").toString() == file)
                    hands.click(row);
            hands.until([&] {
                return edit->sourceMap().value(QStringLiteral("path")).toString() == file &&
                       edit->sourceMap().value(QStringLiteral("frames")).toInt() > 0;
            });
            if (file == red) {
                hands.key(Qt::Key_F12, kShift);
            } else if (file == green) {
                // The buttons, not the keys, for the second.
                hands.toFrame(length());
                hands.click(QStringLiteral("editOverwrite"));
            } else {
                hands.toFrame(length());
                hands.key(Qt::Key_F10);
            }
            report(int(pictures().size()) == had + 1 && sounds().size() == pictures().size(),
                   "a clip opened from the pool can be laid on the timeline, picture and sound");
        }
    }
    if (pictures().size() != 3 || sounds().size() != 3) {
        for (const QString& n : notices)
            std::fprintf(stderr, "    notice: %s\n", qPrintable(n));
        // Never nothing: stopping here is not passing.
        return failures + 1;
    }
    report(pictures()[0].end() == pictures()[1].start && pictures()[1].end() == pictures()[2].start &&
               pictures()[0].link == sounds()[0].link,
           "end to end, with each picture linked to its sound");
    {
        QStringList counts;
        for (QQuickItem* header : hands.all(QStringLiteral("trackCount")))
            counts << header->property("text").toString();
        report(counts == QStringList{QStringLiteral("3 Clips")}, "the track says how many it has");
        if (counts != QStringList{QStringLiteral("3 Clips")})
            std::fprintf(stderr, "    %s\n", qPrintable(counts.join(QStringLiteral(", "))));
        report(hands.all(QStringLiteral("mixerStrip")).size() == 1, "and has a strip in the mixer");
    }
    hands.key(Qt::Key_Z, kShift);
    shot("edit-page");
    if (auto* theme = engine.singletonInstance<Theme*>("MunkiCast", "Theme")) {
        // The right-hand end of the ruler, above its ticks: nothing but ground.
        QQuickItem* lanes = hands.one(QStringLiteral("timelineLanes"));
        const QImage seen = window.grabWindow();
        const QPointF at = lanes ? lanes->mapToScene(QPointF(lanes->width() - 3, 2)) : QPointF();
        const QColor ruler = seen.pixelColor((at * seen.devicePixelRatio()).toPoint());
        const QColor wanted = theme->colors().value(QStringLiteral("panelHeader")).value<QColor>();
        if (!report(lanes && std::abs(ruler.red() - wanted.red()) < 4 &&
                        std::abs(ruler.green() - wanted.green()) < 4 &&
                        std::abs(ruler.blue() - wanted.blue()) < 4,
                    "the timeline is drawn in the theme's colours"))
            std::fprintf(stderr, "    ruler is %s, the theme says %s\n", qPrintable(ruler.name()),
                         qPrintable(wanted.name()));
    }
    const int fps = int(std::lround(edit->fps()));
    const auto width = [&] { return hands.scale(); };

    // ---- the picture ----------------------------------------------------------------------
    std::fprintf(stderr, "edit page: the viewer\n");
    auto* viewer = qobject_cast<EditViewer*>(hands.one(QStringLiteral("programViewer")));
    if (!report(viewer != nullptr, "the timeline viewer is there"))
        return failures;
    const auto color = [&](int frame, double x = 0.5, double y = 0.5) {
        hands.toFrame(frame);
        hands.until([&] { return viewer->frame() == frame; }, 5000);
        hands.wait(120);
        return viewer->colorAt(x, y);
    };
    const auto is = [](const QColor& c, int r, int g, int b) {
        return std::abs(c.red() - r) < 16 && std::abs(c.green() - g) < 16 &&
               std::abs(c.blue() - b) < 16;
    };
    const auto say = [](const char* what, const QColor& c) {
        std::fprintf(stderr, "    %s is %s\n", what, qPrintable(c.name()));
    };
    {
        const QColor a = color(int(pictures()[0].start) + 10);
        const QColor b = color(int(pictures()[1].start));
        const QColor c = color(int(pictures()[2].end()) - 1);
        if (!report(is(a, 0xC0, 0x20, 0x20) && is(b, 0x20, 0xC0, 0x20) && is(c, 0x20, 0x20, 0xC0),
                    "it shows each shot in its own colours, from its first frame to its last"))
            say("red", a), say("green", b), say("blue", c);
    }

    // ---- choosing and moving --------------------------------------------------------------
    std::fprintf(stderr, "edit page: selecting and moving\n");
    hands.key(Qt::Key_A);
    report(edit->tool() == QLatin1String("select"), "A takes up the selection tool");
    hands.click(hands.on(pictures()[1].id));
    report(edit->selected().size() == 2 && edit->isSelected(sounds()[1].id),
           "a click picks a clip and the sound linked to it");
    hands.key(Qt::Key_L, kCtrl | kShift);
    hands.click(hands.on(pictures()[1].id));
    report(edit->selected().size() == 1, "with linked selection off, the picture alone");
    hands.key(Qt::Key_L, kCtrl | kShift);
    hands.click(hands.on(pictures()[0].id), kNone);
    hands.click(hands.on(pictures()[2].id), kCtrl);
    report(edit->selected().size() == 4, "Ctrl adds another");
    hands.key(Qt::Key_A, kCtrl);
    report(edit->selected().size() == 6, "Ctrl+A takes everything");
    hands.key(Qt::Key_A, kCtrl | kShift);
    report(edit->selected().empty(), "Ctrl+Shift+A lets go of everything");
    {
        const auto before = snapshot();
        const QPointF from = hands.on(pictures()[2].id);
        hands.drag(from, from + QPointF(60 * width(), 0));
        report(pictures()[2].start > pictures()[1].end() &&
                   pictures()[2].start == sounds()[2].start,
               "a clip dragged right leaves a gap, and its sound goes with it");
        report(undone(before), "one undo puts it back");
        hands.drag(from, from + QPointF(80 * width(), 0), kNone, true);
        report(edit->current()->tracks == before.tracks, "Escape in the middle of a drag changes nothing");
    }
    {
        const auto before = snapshot();
        hands.drag(hands.on(pictures()[2].id), hands.on(pictures()[2].id) + QPointF(60 * width(), 0));
        const auto apart = snapshot();
        const auto gap = [&] { return int(pictures()[2].start - pictures()[1].end()); };
        const auto carry = [&](double px) {
            const QPointF at = hands.on(pictures()[2].id);
            hands.drag(at, at - QPointF(gap() * width() - px, 0));
        };
        hands.toFrame(0);
        for (const double px : {6.0, -6.0}) {
            carry(px);
            if (!report(gap() == 0 && sounds()[2].start == pictures()[2].start,
                        "let go near another clip, a clip snaps to it"))
                where();
            back_to(apart);
        }
        // A trim finds what is above and below it, and the playhead, the same way.
        const int mark = int(pictures()[1].end()) - 25;
        hands.toFrame(mark);
        const QPointF end = hands.on(pictures()[1].id, 1.0, 0.6) - QPointF(5, 0);
        hands.drag(end, end - QPointF(25 * width() - 6, 0));
        if (!report(int(pictures()[1].end()) == mark, "a trimmed end snaps to the playhead"))
            where();
        back_to(apart);
        hands.toFrame(0);
        // So does a clip on its way in from the pool, by whichever end is near something. Eight
        // frames past a second: nowhere there is anything else to find.
        const auto bring = [&](double frame) {
            for (QQuickItem* row : hands.all(QStringLiteral("poolFileRow")))
                if (row->property("path").toString() == red) {
                    hands.drag(Hands::middle(row),
                               QPointF(hands.on(pictures()[0].id, 0.0, 0.5).x() + frame * width(),
                                       hands.on(pictures()[0].id).y()));
                    return true;
                }
            return false;
        };
        const int whole = int(pictures()[0].duration);
        const int second = int(pictures()[1].start);
        const auto starts = [&](int frame) {
            return std::ranges::any_of(pictures(), [&](const ldoc::Clip& c) {
                return c.source == red.toStdString() && c.start == frame && c.duration == whole;
            });
        };
        if (!report(bring(second + 5.0 / width()) && starts(second), "a clip from the pool snaps by its start"))
            where();
        back_to(apart);
        const int far = int(pictures()[2].start);
        if (!report(bring(far - whole - 5.0 / width()) && starts(far - whole), "and by its end"))
            where();
        back_to(apart);
        hands.key(Qt::Key_N);
        carry(6.0);
        report(gap() > 0, "and with snapping off it stays where it was put");
        hands.key(Qt::Key_N);
        back_to(before);
    }
    {
        const auto before = snapshot();
        hands.click(hands.on(pictures()[2].id));
        hands.key(Qt::Key_Period);
        const auto once = pictures()[2].start;
        hands.key(Qt::Key_Period, kShift, QStringLiteral(">"));
        const auto more = pictures()[2].start;
        report(once == pictures()[1].end() + 1 && more == once + 5,
               "full stop nudges a frame, with Shift five");
        if (more != once + 5)
            std::fprintf(stderr, "    %lld then %lld\n", static_cast<long long>(once),
                         static_cast<long long>(more));
        hands.key(Qt::Key_Z, kCtrl);
        hands.key(Qt::Key_Z, kCtrl);
        report(edit->current()->tracks == before.tracks, "and undo takes back each");
    }
    {
        // Alt and drag copies.
        const auto before = snapshot();
        const QPointF from = hands.on(pictures()[0].id);
        hands.drag(from, from + QPointF(double(length()) * width(), 0), kAlt);
        report(pictures().size() == 4 && pictures()[3].source == red.toStdString() &&
                   pictures()[0] == held(before, pictures()[0].id),
               "Alt and drag leaves the clip and takes a copy");
        report(undone(before), "in one step");
    }

    // ---- cutting --------------------------------------------------------------------------
    std::fprintf(stderr, "edit page: cutting\n");
    {
        const auto before = snapshot();
        hands.key(Qt::Key_B);
        hands.click(hands.on(pictures()[0].id, 0.5, 0.6));
        report(edit->tool() == QLatin1String("blade") && pictures().size() == 4 &&
                   sounds().size() == 4 && pictures()[0].end() == pictures()[1].start,
               "the blade cuts a clip and its sound where it is clicked");
        report(undone(before), "and undo joins it");
        hands.key(Qt::Key_A);
        hands.toFrame(int(pictures()[1].start) + 20);
        hands.key(Qt::Key_A, kCtrl | kShift);
        hands.key(Qt::Key_B, kCtrl);
        report(pictures().size() == 4 && pictures()[2].start == pictures()[1].start + 20,
               "Ctrl+B cuts at the playhead");
        report(undone(before), "and is undone");
        hands.key(Qt::Key_BracketLeft, kShift, QStringLiteral("{"));
        report(pictures()[1].duration < 6 * fps, "Shift+[ trims the clip's start to the playhead");
        hands.key(Qt::Key_Z, kCtrl);
        hands.toFrame(int(pictures()[1].start) + 20);
        hands.click(hands.on(pictures()[1].id));
        hands.key(Qt::Key_Delete);
        report(pictures().size() == 2 && pictures()[1].start == pictures()[0].end(),
               "Delete takes a clip out and closes up");
        report(undone(before), "and is undone");
        hands.click(hands.on(pictures()[1].id));
        hands.key(Qt::Key_Backspace);
        report(pictures().size() == 2 && pictures()[1].start > pictures()[0].end(),
               "Backspace takes it out and leaves the gap");
        hands.click(QPointF(hands.on(pictures()[0].id, 1.0).x() + 30 * width(),
                            hands.on(pictures()[0].id).y()));
        report(edit->selectedGap().has_value(), "a gap can be picked");
        hands.key(Qt::Key_Delete);
        report(pictures()[1].start == pictures()[0].end() && sounds()[1].start == sounds()[0].end(),
               "and deleted, which closes it");
        hands.key(Qt::Key_Z, kCtrl);
        report(undone(before), "both undone");
    }

    // ---- trimming -------------------------------------------------------------------------
    std::fprintf(stderr, "edit page: trimming\n");
    std::fprintf(stderr, "    drawn with api %d\n", int(window.rendererInterface()->graphicsApi()));
    // Something to trim into: a second off each end of every clip.
    {
        const auto shorten = [&](bool head, std::size_t which = 1) {
            const QPointF at = hands.on(pictures()[which].id, head ? 0.0 : 1.0, 0.6);
            const QPointF hold = at + QPointF(head ? 5 : -5, 0);
            hands.drag(hold, hold + QPointF((head ? 1 : -1) * fps * width(), 0));
        };
        const auto before = snapshot();
        hands.key(Qt::Key_T);
        report(edit->tool() == QLatin1String("trim"), "T takes up trim mode");
        const int was = length();
        shorten(false);
        const int cut = was - length();
        report(std::abs(cut - fps) <= 3 && pictures()[2].start == pictures()[1].end() &&
                   sounds()[2].start == sounds()[1].end(),
               "a trim in trim mode ripples: what follows closes up, sound too");
        report(undone(before), "in one undo");
        shorten(false);
        shorten(true);
        if (!report(pictures()[1].source_in > 0 && pictures()[1].start == pictures()[0].end(),
                    "its start can be rippled the same way"))
            where();
        // Its neighbours need something to give before it can be rolled or slid.
        shorten(false, 0);
        shorten(true, 2);
        // Slip: only what is in the clip moves.
        const auto slipping = snapshot();
        const QPointF body = hands.on(pictures()[1].id, 0.5, 0.35);
        hands.drag(body, body - QPointF(12 * width(), 0));
        report(pictures()[1].start == pictures()[0].end() &&
                   pictures()[1].duration == length() - pictures()[0].duration - pictures()[2].duration &&
                   pictures()[1].source_in != held(slipping, pictures()[1].id).source_in,
               "in trim mode a drag on the picture slips it");
        report(undone(slipping), "and is undone");
        // Slide: the clip moves and its neighbours give way.
        const QPointF name = hands.on(pictures()[1].id, 0.5, 0.95);
        hands.drag(name, name - QPointF(12 * width(), 0));
        report(pictures()[1].start < held(slipping, pictures()[1].id).start &&
                   pictures()[0].end() == pictures()[1].start &&
                   pictures()[1].end() == pictures()[2].start && length() == int(slipping.duration()),
               "a drag on its name slides it between its neighbours");
        where();
        report(undone(slipping), "and is undone");
        // Roll: on the cut itself, either tool.
        hands.key(Qt::Key_A);
        const QPointF cutAt = hands.on(pictures()[1].id, 0.0, 0.6);
        hands.drag(cutAt, cutAt - QPointF(10 * width(), 0));
        report(pictures()[0].end() == pictures()[1].start &&
                   pictures()[1].start < held(slipping, pictures()[1].id).start &&
                   length() == int(slipping.duration()),
               "a drag on the cut rolls it: nothing else moves");
        where();
        report(undone(slipping), "and is undone");
        // By key: pick the nearest cut, and nudge it.
        hands.toFrame(int(pictures()[1].start));
        hands.key(Qt::Key_V);
        report(!edit->edges().empty(), "V picks the nearest edit point");
        const auto was_at = pictures()[1].start;
        hands.key(Qt::Key_Comma);
        report(pictures()[1].start == was_at - 1, "and a comma rolls it back a frame");
        report(undone(slipping), "which is undone");
        const auto roll = edit->edges().size();
        hands.key(Qt::Key_U);
        report(edit->edges().size() < roll, "U goes from a roll to one side of it");
        hands.key(Qt::Key_A, kCtrl | kShift);
        // E brings the nearest edit to the playhead.
        hands.toFrame(int(pictures()[1].start) + 8);
        hands.key(Qt::Key_V);
        hands.toFrame(int(pictures()[1].start) + 8);
        hands.key(Qt::Key_E);
        report(pictures()[1].start == was_at + 8, "E extends the edit to the playhead");
        report(undone(slipping), "which is undone");
        // Dynamic trim: J K L move the edit instead of the playhead.
        hands.toFrame(int(pictures()[1].start));
        hands.key(Qt::Key_V);
        hands.key(Qt::Key_W);
        hands.key(Qt::Key_L);
        hands.wait(400);
        hands.key(Qt::Key_K);
        const bool trimmed = pictures()[1].start != was_at || length() != int(slipping.duration());
        hands.key(Qt::Key_W);
        report(trimmed, "dynamic trim: L then K trims the picked cut by ear");
        hands.key(Qt::Key_A);
        back_to(before);
        report(edit->current()->tracks == before.tracks, "all of it undone, a step at a time");
        hands.key(Qt::Key_A, kCtrl | kShift);
    }

    // ---- the seven ways in ----------------------------------------------------------------
    std::fprintf(stderr, "edit page: source edits\n");
    {
        const auto before = snapshot();
        edit->openSource(blue);
        hands.until([&] { return edit->sourceMap().value(QStringLiteral("frames")).toInt() > 0; });
        const auto marks = [&](int in, int out) {
            workspace->focusPanel(QStringLiteral("edit-source"));
            edit->setSourcePosition(in);
            hands.key(Qt::Key_I);
            edit->setSourcePosition(out);
            hands.key(Qt::Key_O);
            workspace->focusPanel(QStringLiteral("edit-timeline"));
        };
        {
            // The picture itself, before anything plays: what was opened has to be seen.
            const auto still = [&] {
                QQuickItem* output = hands.one(QStringLiteral("sourceOutput"));
                auto* sink = output ? output->property("videoSink").value<QVideoSink*>() : nullptr;
                const QImage image = sink ? sink->videoFrame().toImage() : QImage{};
                return image.isNull() ? QColor{} : image.pixelColor(image.rect().center());
            };
            hands.until([&] { return is(still(), 0x20, 0x20, 0xC0); });
            if (!report(is(still(), 0x20, 0x20, 0xC0), "the Source viewer shows the clip's first frame"))
                say("the middle", still());
        }
        marks(30, 59);
        const auto taken = ldoc::Frame(30);
        hands.toFrame(int(pictures()[1].start));
        hands.key(Qt::Key_F9);
        report(length() == int(before.duration()) + taken && pictures().size() == 4 &&
                   pictures()[1].duration == taken && pictures()[1].source_in == 30,
               "I and O mark the source, and F9 inserts just that, pushing along");
        if (pictures().size() > 1)
            std::fprintf(stderr, "    %lld long from %lld\n",
                         static_cast<long long>(pictures()[1].duration),
                         static_cast<long long>(pictures()[1].source_in));
        report(undone(before), "and is undone");
        hands.toFrame(int(pictures()[1].start));
        hands.key(Qt::Key_F10);
        report(length() == int(before.duration()) && pictures().size() == 4, "F10 overwrites");
        report(undone(before), "and is undone");
        // The frame being looked at in one lands on the frame being looked at in the other.
        edit->setSourcePosition(5);
        hands.toFrame(int(pictures()[1].start) + 5);
        hands.key(Qt::Key_F11);
        report(pictures().size() == 3 && pictures()[1].source == blue.toStdString() &&
                   pictures()[1].duration == held(before, pictures()[0].id).duration,
               "F11 replaces the clip under the playhead and keeps its length");
        report(undone(before), "and is undone");
        hands.key(Qt::Key_F12);
        report(track(ldoc::TrackKind::Video, 0)->clips.size() == 3 &&
                   track(ldoc::TrackKind::Video, 1) && !track(ldoc::TrackKind::Video, 1)->clips.empty(),
               "F12 puts it on top, on a track of its own");
        report(undone(before), "and is undone, track and all");
        hands.key(Qt::Key_F12, kShift);
        report(pictures().size() == 4 && pictures()[3].start == before.duration(),
               "Shift+F12 appends");
        report(undone(before), "and is undone");
        hands.toFrame(int(pictures()[1].start));
        hands.key(Qt::Key_F10, kShift);
        report(length() < int(before.duration()) && pictures()[1].duration == taken,
               "Shift+F10 takes the shot's place, whatever its length, and ripples");
        report(undone(before), "and is undone");
        hands.toFrame(int(pictures()[1].start));
        hands.key(Qt::Key_X);
        report(edit->current()->in_point == pictures()[1].start, "X marks the clip");
        hands.key(Qt::Key_F11, kShift);
        report(pictures()[1].source == blue.toStdString() && std::abs(pictures()[1].speed) < 0.5 &&
                   pictures()[1].duration == held(before, pictures()[0].id).duration,
               "Shift+F11 changes the speed to fill the marks");
        back_to(before);
        hands.key(Qt::Key_X, kAlt);
        report(!edit->current()->in_point && edit->current()->tracks == before.tracks,
               "Alt+X clears the marks");
        workspace->focusPanel(QStringLiteral("edit-source"));
        hands.key(Qt::Key_X, kAlt);
        workspace->focusPanel(QStringLiteral("edit-timeline"));
    }

    // ---- copy, paste, enable, flags, markers ----------------------------------------------
    std::fprintf(stderr, "edit page: clips and markers\n");
    {
        const auto before = snapshot();
        hands.click(hands.on(pictures()[0].id));
        hands.key(Qt::Key_C, kCtrl);
        hands.toFrame(length());
        hands.key(Qt::Key_V, kCtrl);
        report(pictures().size() == 4 && pictures()[3].source == red.toStdString(),
               "Ctrl+C and Ctrl+V copy a clip to the playhead");
        report(undone(before), "and is undone");
        hands.click(hands.on(pictures()[1].id));
        hands.key(Qt::Key_D);
        report(!pictures()[1].enabled, "D switches a clip off");
        const QColor off = color(int(pictures()[1].start) + 30);
        if (!report(is(off, 0, 0, 0), "and the viewer shows nothing there"))
            say("a clip that is off", off);
        report(undone(before), "and undo switches it on");
        hands.click(hands.on(pictures()[1].id));
        hands.key(Qt::Key_G);
        report(pictures()[1].flags.size() == 1, "G flags it");
        hands.key(Qt::Key_Z, kCtrl);
        hands.key(Qt::Key_A, kCtrl | kShift);
        hands.toFrame(25);
        hands.key(Qt::Key_M);
        report(edit->current()->markers.size() == 1 && edit->current()->markers[0].at == 25,
               "M drops a marker on the timeline");
        hands.key(Qt::Key_M, kShift);
        report(hands.one(QStringLiteral("editDialog")) != nullptr, "Shift+M opens it");
        shot("edit-marker");
        hands.key(Qt::Key_Escape);
        report(!hands.one(QStringLiteral("editDialog")), "Escape puts the dialog away");
        hands.toFrame(200);
        hands.key(Qt::Key_Up, kShift);
        report(edit->playhead() == 25, "Shift+Up goes to the marker before");
        hands.key(Qt::Key_M, kAlt);
        report(edit->current()->markers.empty(), "Alt+M takes it away");
        back_to(before);
        hands.key(Qt::Key_Down);
        const int first = edit->playhead();
        hands.key(Qt::Key_Down);
        report(first == int(pictures()[0].end()) && edit->playhead() == int(pictures()[1].end()),
               "the down arrow goes from cut to cut");
        hands.key(Qt::Key_Home);
        const int home_at = edit->playhead();
        hands.key(Qt::Key_End);
        report(home_at == 0 && edit->playhead() >= length() - 1, "Home and End go to either end");
        hands.key(Qt::Key_N);
        report(!edit->snapping(), "N turns snapping off");
        hands.key(Qt::Key_N);
    }

    // ---- track headers --------------------------------------------------------------------
    std::fprintf(stderr, "edit page: tracks\n");
    {
        const auto before = snapshot();
        const auto flags = hands.all(QStringLiteral("trackFlag"));
        report(flags.size() >= 6, "the track headers have their switches");
        int worked = 0;
        for (QQuickItem* flag : flags) {
            const auto was = snapshot();
            hands.click(flag);
            if (edit->current()->tracks != was.tracks)
                ++worked;
            hands.key(Qt::Key_Z, kCtrl);
        }
        back_to(before);
        report(worked >= int(flags.size()) - 1, "and each does something to the track");
        std::fprintf(stderr, "    %d of %lld\n", worked, static_cast<long long>(flags.size()));
        edit->toggleTrack(QString::fromStdString(track(ldoc::TrackKind::Video)->id.to_string()),
                          QStringLiteral("locked"));
        hands.click(hands.on(pictures()[1].id));
        hands.key(Qt::Key_Delete);
        report(pictures().size() == 3,
               "a locked track cannot be edited");
        back_to(before);
        report(edit->current()->tracks == before.tracks, "all undone");
    }

    // ---- the inspector --------------------------------------------------------------------
    std::fprintf(stderr, "edit page: inspector\n");
    {
        const auto before = snapshot();
        hands.click(hands.on(pictures()[1].id));
        hands.toFrame(int(pictures()[1].start) + 30);
        hands.click(QStringLiteral("inspector-video"));
        hands.wait(100);
        QQuickItem* zoom = hands.one(QStringLiteral("number-zoom_x"));
        report(zoom != nullptr, "the inspector shows a clip's zoom");
        shot("edit-inspector");
        if (zoom) {
            const QPointF at = Hands::middle(zoom);
            hands.drag(at, at - QPointF(100, 0));
            const double smaller = pictures()[1].param("zoom_x", 0);
            report(smaller < 0.6 && std::abs(smaller - pictures()[1].param("zoom_y", 0)) < 1e-9,
                   "a number dragged left goes down, and the two zooms go together");
            const QColor edge = color(int(pictures()[1].start) + 30, 0.05, 0.05);
            const QColor centre = viewer->colorAt(0.5, 0.5);
            if (!report(is(edge, 0, 0, 0) && is(centre, 0x20, 0xC0, 0x20),
                        "and the picture shrinks in the viewer"))
                say("the corner", edge), say("the middle", centre);
            report(undone(before), "the whole drag is one undo");
            hands.doubleClick(Hands::middle(hands.one(QStringLiteral("number-pos_x"))));
            hands.key(Qt::Key_A, kCtrl);
            hands.type(QStringLiteral("240"));
            hands.key(Qt::Key_Return);
            report(pictures()[1].param("pos_x", 0) == 240.0, "a number can be typed");
            report(undone(before), "and undone");
        }
        // Keyframes: a diamond here and one a second on, with the value between them moving.
        QQuickItem* key = hands.one(QStringLiteral("key-opacity"));
        QList<QQuickItem*> keys = hands.all(QStringLiteral("key-opacity"));
        report(key != nullptr, "every setting has its diamond");
        if (key) {
            hands.toFrame(int(pictures()[1].start));
            hands.click(keys.last());
            hands.toFrame(int(pictures()[1].start) + 60);
            hands.doubleClick(Hands::middle(hands.one(QStringLiteral("number-opacity"))));
            hands.key(Qt::Key_A, kCtrl);
            hands.type(QStringLiteral("0"));
            hands.key(Qt::Key_Return);
            const double half = pictures()[1].param("opacity", pictures()[1].start + 30);
            report(std::abs(half - 50.0) < 1.0, "two keyframes, and halfway between is halfway");
            if (std::abs(half - 50.0) >= 1.0)
                std::fprintf(stderr, "    opacity is %.2f there\n", half);
            const QColor c = color(int(pictures()[1].start) + 30);
            if (!report(is(c, 0x10, 0x60, 0x10), "as the viewer shows"))
                say("half", c);
            hands.key(Qt::Key_BracketLeft);
            report(edit->playhead() == int(pictures()[1].start), "[ goes to the keyframe before");
            shot("edit-keyframes");
        }
        back_to(before);
        // The composite mode menu.
        hands.click(QStringLiteral("compositeMode"));
        const auto rows = hands.all(QStringLiteral("stripMenuItem"));
        report(rows.size() >= 10, "composite mode opens its list");
        for (QQuickItem* row : rows)
            if (row->property("modelData").toMap().value(QStringLiteral("text")).toString() ==
                QLatin1String("Multiply")) {
                hands.click(row);
                break;
            }
        report(pictures()[1].blend == ldoc::BlendMode::Multiply, "and one can be chosen");
        back_to(before);
        hands.click(QStringLiteral("flipX"));
        report(pictures()[1].flip_x, "flip flips");
        report(undone(before), "and unflips");
        hands.click(QStringLiteral("inspector-audio"));
        hands.wait(60);
        report(hands.one(QStringLiteral("number-volume")) && hands.one(QStringLiteral("number-pan")),
               "the audio page has volume and pan");
        shot("edit-inspector-audio");
        hands.click(QStringLiteral("inspector-file"));
        shot("edit-inspector-file");
        hands.click(QStringLiteral("inspector-video"));
        // On the picture itself.
        hands.toFrame(int(pictures()[1].start) + 30);
        hands.click(QStringLiteral("viewerOverlay"));
        hands.wait(60);
        QQuickItem* box = hands.one(QStringLiteral("transformBox"));
        report(box != nullptr, "the viewer puts a box round the picture");
        if (box) {
            const QPointF at = Hands::middle(box) + QPointF(30, 20);
            hands.drag(at, at + QPointF(40, 0));
            report(pictures()[1].param("pos_x", 0) > 20.0 && pictures()[1].param("pos_y", 0) == 0.0,
                   "which drags it about");
            shot("edit-transform");
            report(undone(before), "and one undo puts it back");
        }
        if (hands.one(QStringLiteral("transformBox")))
            hands.click(QStringLiteral("viewerOverlay"));
    }

    // ---- the effects library --------------------------------------------------------------
    std::fprintf(stderr, "edit page: effects library\n");
    const auto library = [&](const char* section, const QString& title) -> QQuickItem* {
        hands.click(QStringLiteral("library-") + QLatin1String(section));
        hands.wait(60);
        for (QQuickItem* row : hands.all(QStringLiteral("effectRow")))
            if (title.isEmpty() ||
                row->property("modelData").toMap().value(QStringLiteral("title")).toString() == title)
                return row;
        return nullptr;
    };
    {
        const auto before = snapshot();
        // A transition carried onto a cut.
        // Trimmed first, so that there is something to dissolve through.
        for (std::size_t i = 1; i < 3; ++i) {
            hands.click(hands.on(pictures()[i].id));
            hands.toFrame(int(pictures()[i].start) + 20);
            hands.key(Qt::Key_BracketLeft, kShift, QStringLiteral("{"));
            hands.toFrame(int(pictures()[i].end()) - 20);
            hands.key(Qt::Key_BracketRight, kShift, QStringLiteral("}"));
        }
        edit->perform(QStringLiteral("close-gaps"));
        QQuickItem* row = library("video-transitions", {});
        report(row != nullptr, "the library lists the transitions");
        shot("edit-library");
        const auto cuts = snapshot();
        report(pictures()[1].start == pictures()[0].end() && pictures()[1].source_in == 20 &&
                   sounds()[2].start == pictures()[2].start && sounds()[2].end() == pictures()[2].end(),
               "Delete Gaps closes up picture and sound together");
        if (row) {
            hands.drag(row->mapToScene(QPointF(40, 12)), hands.on(pictures()[2].id, 0.01, 0.5));
            report(pictures()[2].transition.real(), "one dragged onto a cut goes there");
            const auto& into = pictures()[2].transition;
            const QColor mix = color(int(pictures()[2].start - into.lead() + into.duration / 2));
            if (!report(mix.green() > 40 && mix.green() < 160 && mix.blue() > 40 && mix.blue() < 160,
                        "and halfway through, both shots are in the picture"))
                say("halfway", mix);
            shot("edit-transition");
            hands.click(hands.on(pictures()[2].id, 0.0, 0.5) + QPointF(8, 0));
            report(!edit->selectedTransition().is_nil() &&
                       hands.one(QStringLiteral("transitionKind")),
                   "clicked, the inspector is about it");
            shot("edit-inspector-transition");
            hands.click(QStringLiteral("transitionKind"));
            for (QQuickItem* item : hands.all(QStringLiteral("stripMenuItem")))
                if (item->property("modelData").toMap().value(QStringLiteral("text")).toString()
                        .contains(QLatin1String("Push"))) {
                    hands.click(item);
                    break;
                }
            report(pictures()[2].transition.kind == ldoc::TransitionKind::Push,
                   "and its type can be changed there");
            back_to(cuts);
        }
        hands.toFrame(int(pictures()[1].start));
        hands.key(Qt::Key_V);
        hands.key(Qt::Key_T, kCtrl);
        report(pictures()[1].transition.kind == ldoc::TransitionKind::CrossDissolve &&
                   sounds()[1].transition.real(),
               "Ctrl+T dissolves the picked cut, picture and sound");
        back_to(before);

        // An effect, by double-click.
        hands.click(hands.on(pictures()[0].id));
        row = library("video-effects", {});
        if (row) {
            hands.doubleClick(row->mapToScene(QPointF(60, 12)));
            report(pictures()[0].effects.size() == 1, "an effect double-clicked goes on the picked clip");
            hands.click(QStringLiteral("inspector-effects"));
            hands.wait(80);
            shot("edit-inspector-effects");
            hands.click(QStringLiteral("sectionSwitch"));
            report(!pictures()[0].effects.empty() && !pictures()[0].effects[0].enabled,
                   "and the inspector switches it off");
            hands.click(QStringLiteral("removeEffect"));
            report(pictures()[0].effects.empty(), "and takes it away");
        }
        back_to(before);
        hands.click(QStringLiteral("inspector-video"));

        // A title, and words put in it.
        hands.key(Qt::Key_A, kCtrl | kShift);
        hands.toFrame(30);
        row = library("titles", QStringLiteral("Text"));
        if (!row)
            row = library("titles", {});
        report(row != nullptr, "the library has titles");
        if (row) {
            const QColor plain = viewer->colorAt(0.5, 0.5);
            hands.doubleClick(row->mapToScene(QPointF(60, 12)));
            const ldoc::Track* over = track(ldoc::TrackKind::Video, 1);
            report(over && over->clips.size() == 1 && over->clips[0].generator == "text",
                   "a title double-clicked goes above the playhead, on a track over the shots");
            hands.wait(150);
            QQuickItem* words = hands.one(QStringLiteral("titleText"));
            report(words != nullptr, "and the inspector has its words");
            if (words && over) {
                hands.click(words);
                hands.key(Qt::Key_A, kCtrl);
                hands.type(QStringLiteral("Bat █████"));
                over = track(ldoc::TrackKind::Video, 1);
                const auto& s = over->clips[0].settings;
                const auto words_at = s.find("text");
                const auto* said =
                    words_at == s.end() ? nullptr : std::get_if<std::string>(&words_at->second);
                report(edit->tool() == QLatin1String("select") && said && *said == "Bat █████",
                       "typing there changes them, and takes up no tools");
                hands.wait(300);
                const QColor lit = color(30);
                if (!report(lit != plain && lit.lightness() > 200, "and the viewer shows them"))
                    say("the title", lit);
                hands.key(Qt::Key_Escape);
                shot("edit-title");
            }
        }
        back_to(before);
        report(edit->current()->tracks == before.tracks, "all of it undone");
        row = library("generators", QStringLiteral("Solid Color"));
        report(row != nullptr, "and generators");
        if (row) {
            hands.doubleClick(row->mapToScene(QPointF(60, 12)));
            report(track(ldoc::TrackKind::Video, 1) &&
                       track(ldoc::TrackKind::Video, 1)->clips.size() == 1,
                   "a solid goes on the timeline the same way");
        }
        back_to(before);
    }

    // ---- speed and compound clips ---------------------------------------------------------
    std::fprintf(stderr, "edit page: speed and compound clips\n");
    {
        const auto before = snapshot();
        hands.click(hands.on(pictures()[1].id));
        hands.key(Qt::Key_R, kCtrl);
        report(hands.one(QStringLiteral("editDialogSpeed")) != nullptr, "Ctrl+R asks how fast");
        shot("edit-speed");
        if (QQuickItem* dialog = hands.one(QStringLiteral("editDialog"))) {
            dialog->setProperty("percent", 200);
            hands.click(QStringLiteral("editDialogRipple"));
            hands.click(QStringLiteral("editDialogAccept"));
            hands.wait(60);
        }
        report(std::abs(pictures()[1].speed - 2.0) < 1e-9 && std::abs(sounds()[1].speed - 2.0) < 1e-9 &&
                   pictures()[1].duration == 3 * fps && pictures()[2].start == pictures()[1].end(),
               "twice as fast is half as long, sound too, and what follows closes up");
        report(undone(before), "and is undone");
        hands.click(hands.on(pictures()[1].id));
        hands.toFrame(int(pictures()[1].start) + 20);
        hands.key(Qt::Key_R, kShift);
        report(std::ranges::any_of(pictures(), [](const ldoc::Clip& c) { return c.speed == 0.0; }),
               "Shift+R freezes a frame");
        back_to(before);

        // Speed points, from the inspector: half way in, the rest at a quarter of the speed.
        hands.click(hands.on(pictures()[1].id));
        hands.toFrame(int(pictures()[1].start) + 60);
        hands.click(QStringLiteral("inspector-audio"));
        hands.wait(60);
        hands.click(QStringLiteral("addSpeedPoint"));
        hands.wait(60);
        const auto speeds = hands.all(QStringLiteral("speedPoint"));
        report(speeds.size() == 2 && pictures()[1].ramp.size() == 1 && sounds()[1].ramp.size() == 1,
               "a speed point splits the clip's speed in two, sound too");
        if (speeds.size() == 2) {
            hands.doubleClick(Hands::middle(speeds.last()));
            hands.key(Qt::Key_A, kCtrl);
            hands.type(QStringLiteral("25"));
            hands.key(Qt::Key_Return);
            const ldoc::Clip& c = pictures()[1];
            report(c.duration == 6 * fps && c.source_at(c.start + 60) == 60 &&
                       c.source_at(c.start + 100) == 70,
                   "and each part runs at its own");
            shot("edit-speed-points");
            hands.click(QStringLiteral("removeSpeedPoint"));
            report(pictures()[1].ramp.empty() && sounds()[1].ramp.empty(),
                   "the point can be taken away again");
        }
        back_to(before);
        hands.click(QStringLiteral("inspector-video"));

        hands.click(hands.on(pictures()[0].id));
        hands.click(hands.on(pictures()[1].id), kCtrl);
        const QColor inside = color(int(pictures()[1].start) + 20);
        edit->perform(QStringLiteral("compound"));
        hands.wait(60);
        hands.click(QStringLiteral("editDialogAccept"));
        hands.wait(150);
        report(pictures().size() == 2 && pictures()[0].generator == "timeline" &&
                   pictures()[0].duration == 12 * fps,
               "two clips become one compound clip");
        const QColor through = color(6 * fps + 20);
        if (!report(is(through, inside.red(), inside.green(), inside.blue()),
                    "which shows what they showed"))
            say("before", inside), say("compound", through);
        shot("edit-compound");
        hands.click(hands.on(pictures()[0].id));
        edit->perform(QStringLiteral("decompose"));
        hands.wait(60);
        report(pictures().size() == 3 && pictures()[0].source == red.toStdString(),
               "and can be taken apart again");
        back_to(before);
        report(edit->current()->tracks == before.tracks, "all undone");
    }

    // ---- the mixer, and playing -----------------------------------------------------------
    std::fprintf(stderr, "edit page: playing\n");
    {
        const auto before = snapshot();
        hands.key(Qt::Key_A, kCtrl | kShift);
        hands.toFrame(0);
        const int made = edit->engine()->made();
        hands.key(Qt::Key_Space, kNone, QStringLiteral(" "));
        QElapsedTimer clock;
        clock.start();
        double loudest = -100.0;
        std::vector<int> seen;
        while (clock.elapsed() < 1500) {
            hands.wait(20);
            loudest = std::max(loudest, edit->masterLevel().value(QStringLiteral("left")).toDouble());
            if (seen.empty() || seen.back() != viewer->frame())
                seen.push_back(viewer->frame());
        }
        shot("edit-playing");
        const int at = edit->playhead();
        const double ran = double(clock.elapsed()) / 1000.0;
        hands.key(Qt::Key_Space, kNone, QStringLiteral(" "));
        report(std::abs(double(at) / fps - ran) < 0.25, "the space bar plays at the right speed");
        report(edit->engine()->made() - made > fps, "with a new picture for nearly every frame");
        std::fprintf(stderr, "    %d frames shown in 1.5 s, %.1f ms the last\n", int(seen.size()),
                     edit->engine()->milliseconds());
        report(loudest > -40.0 && loudest < 0.0, "and the meters move");
        std::fprintf(stderr, "    as loud as %.1f dB\n", loudest);
        // Building the inspector for each clip that comes up held up the picture there.
        edit->setSelection({});
        const auto about = [&] { return edit->inspected().value(QStringLiteral("id")).toString(); };
        const int cut = int(pictures()[1].start);
        hands.toFrame(cut - 3);
        const QString first = about();
        hands.key(Qt::Key_Space, kNone, QStringLiteral(" "));
        hands.wait(400);
        const QString during = about();
        hands.key(Qt::Key_Space, kNone, QStringLiteral(" "));
        report(edit->playhead() > cut && !first.isEmpty() && during == first && about() != first,
               "the inspector stays put while it plays, and catches up when it stops");

        hands.key(Qt::Key_L);
        hands.key(Qt::Key_L);
        const double twice = edit->rate();
        hands.key(Qt::Key_K);
        hands.key(Qt::Key_J);
        const double back = edit->rate();
        hands.key(Qt::Key_K);
        report(twice == 2.0 && back == -1.0 && edit->rate() == 0.0, "J, K and L shuttle");

        QQuickItem* fader = hands.one(QStringLiteral("mixerFader"));
        report(fader != nullptr, "the mixer has a fader for the track");
        if (fader) {
            const QPointF cap = Hands::middle(fader);
            hands.drag(cap, cap + QPointF(0, 40));
            const double gain = track(ldoc::TrackKind::Audio)->gain_db;
            report(gain < -3.0, "which pulls it down");
            report(undone(before), "in one undo");
        }
        const auto mutes = hands.all(QStringLiteral("mixerM"));
        if (report(!mutes.isEmpty(), "and a mute")) {
            hands.click(mutes.first());
            report(track(ldoc::TrackKind::Audio)->muted, "that mutes");
            report(undone(before), "and unmutes");
        }
    }

    // ---- the panels, and the index --------------------------------------------------------
    std::fprintf(stderr, "edit page: panels\n");
    {
        for (const char* panel : {"edit-audio", "edit-properties", "edit-effects"}) {
            const QString id = QLatin1String(panel);
            const QString button = QStringLiteral("toggle-") + id;
            const bool was = workspace->layoutHasPanel(id);
            hands.click(button);
            hands.wait(80);
            const bool gone = workspace->layoutHasPanel(id) != was;
            hands.click(button);
            hands.wait(80);
            report(gone && workspace->layoutHasPanel(id) == was,
                   qPrintable(QStringLiteral("the button for ") + id +
                              QStringLiteral(" closes it and opens it")));
        }
        hands.click(QStringLiteral("toggle-edit-index"));
        hands.wait(150);
        const auto rows = hands.all(QStringLiteral("editIndexRow"));
        report(rows.size() == 6, "the edit index lists every clip");
        if (rows.size() == 6) {
            hands.click(rows.last());
            report(edit->playhead() == int(pictures()[2].start), "and a click on one goes to it");
        }
        shot("edit-index");
        hands.click(QStringLiteral("toggle-edit-index"));
        // The right button on a clip, on the ruler and on nothing.
        hands.click(hands.on(pictures()[1].id), kNone, Qt::RightButton);
        report(hands.all(QStringLiteral("stripMenuItem")).size() > 8, "a clip has its menu");
        shot("edit-clip-menu");
        hands.key(Qt::Key_Escape);
        hands.wait(40);
    }

    // ---- saved, and opened again ----------------------------------------------------------
    std::fprintf(stderr, "edit page: saving\n");
    {
        hands.click(hands.on(pictures()[1].id));
        edit->setParams({{QStringLiteral("zoom_x"), 0.5}, {QStringLiteral("zoom_y"), 0.5}});
        edit->endGesture();
        edit->setBlend(QStringLiteral("screen"));
        edit->addFlag(3);
        hands.toFrame(int(pictures()[1].start));
        edit->perform(QStringLiteral("transition"));
        edit->addFromLibrary(QStringLiteral("title"), QStringLiteral("text"));
        edit->addMarkerAtPlayhead();
        const auto saved = snapshot();
        const QString path = edit->timelines().front().toMap().value(QStringLiteral("id")).toString();
        document->save();
        document->flushSaves();
        report(!edit->dirty(), "saving the project saves the timeline");
        QString file;
        for (const QVariant& v : edit->timelines())
            if (v.toMap().value(QStringLiteral("open")).toBool())
                file = v.toMap().value(QStringLiteral("id")).toString();
        report(document->openProject(project), "the project opens again");
        workspace->showWorkspace(QStringLiteral("Edit"));
        edit->openTimeline(file.isEmpty() ? path : file);
        hands.wait(200);
        report(edit->current() && edit->current()->tracks == saved.tracks &&
                   edit->current()->markers == saved.markers,
               "with everything on the timeline as it was");
        edit->createTimeline(QStringLiteral("To Export"));
        for (const QString& shot_file : {red, green, blue})
            edit->appendToFirstTrack(shot_file);
        report(pictures().size() == 3, "a second timeline can be made beside it");
    }

    // ---- export ---------------------------------------------------------------------------
    std::fprintf(stderr, "edit page: export\n");
    {
        const int frames = length();
        hands.click(hands.lanes()->mapToScene(QPointF(hands.lanes()->width() - 5, 60)));
        hands.key(Qt::Key_E, kCtrl);
        report(hands.one(QStringLiteral("deliver-h264")) != nullptr, "Ctrl+E asks what to export");
        shot("edit-export");
        hands.click(QStringLiteral("editDialogAccept"));
        hands.wait(100);
        const auto state = [&] {
            const QVariantList queue = media->queue();
            return queue.isEmpty() ? QVariantMap{} : queue.last().toMap();
        };
        report(!state().isEmpty(), "and queues it");
        hands.until(
            [&] {
                const QString s = state().value(QStringLiteral("state")).toString();
                return s != QLatin1String("Running") && s != QLatin1String("Queued");
            },
            90000);
        const QString file = state().value(QStringLiteral("destination")).toString();
        report(state().value(QStringLiteral("state")).toString() == QLatin1String("Done") &&
                   QFileInfo(file).size() > 1000,
               "which makes a file in Exports");
        if (!state().value(QStringLiteral("error")).toString().isEmpty())
            std::fprintf(stderr, "    %s\n",
                         qPrintable(state().value(QStringLiteral("error")).toString()));
        QProcess probe;
        probe.start(QStringLiteral("ffprobe"),
                    {"-v", "error", "-count_frames", "-select_streams", "v", "-show_entries",
                     "stream=nb_read_frames,color_space,width", "-of", "default=nw=1", file});
        probe.waitForFinished(30000);
        const QString found = QString::fromUtf8(probe.readAllStandardOutput());
        report(found.contains(QStringLiteral("nb_read_frames=%1").arg(frames)) &&
                   found.contains(QLatin1String("bt709")),
               "as long as the timeline to the frame, and labelled for its colours");
        if (!found.contains(QStringLiteral("nb_read_frames=%1").arg(frames)))
            std::fprintf(stderr, "    wanted %d: %s\n", frames, qPrintable(found.simplified()));
        // Its colours, as a player would read them back.
        const auto pixel = [&](double at) {
            QProcess read;
            read.start(QStringLiteral("ffmpeg"),
                       {"-v", "error", "-ss", QString::number(at), "-i", file, "-frames:v", "1",
                        "-vf", "scale=1:1:in_color_matrix=bt709,format=rgb24", "-f", "rawvideo", "-"});
            read.waitForFinished(20000);
            const QByteArray p = read.readAllStandardOutput();
            return p.size() < 3 ? QColor{}
                                : QColor(uchar(p[0]), uchar(p[1]), uchar(p[2]));
        };
        const QColor a = pixel(1.0);
        const QColor c = pixel(double(frames) / fps - 1.0);
        if (!report(is(a, 0xC0, 0x20, 0x20) && is(c, 0x20, 0x20, 0xC0),
                    "with the first shot at the start and the last at the end"))
            say("the start", a), say("the end", c);
        QProcess loud;
        loud.setProcessChannelMode(QProcess::MergedChannels);
        loud.start(QStringLiteral("ffmpeg"),
                   {"-hide_banner", "-i", file, "-af", "volumedetect", "-vn", "-f", "null", "-"});
        loud.waitForFinished(30000);
        const QString heard = QString::fromUtf8(loud.readAll());
        const auto said = heard.indexOf(QLatin1String("max_volume: "));
        const double peak = said < 0 ? -100.0 : heard.mid(said + 12, 6).trimmed().split(' ')[0].toDouble();
        report(peak > -30.0, "and sound in it");
        report(QDir(QFileInfo(file).absolutePath())
                   .entryList({QStringLiteral("*.part*")}, QDir::Files)
                   .isEmpty(),
               "and nothing left lying about");
        // Everything the dialog offers has to work here, or it should not have been offered.
        for (int i = 0; i < 200 && !document->encodersKnown(); ++i) {
            (void)document->encoders();
            hands.wait(50);
        }
        for (const QString& format : {QStringLiteral("h264"), QStringLiteral("h265")})
            for (const QVariant& row : document->exportEncoders(format)) {
                const QString with = row.toMap().value(QStringLiteral("id")).toString();
                edit->deliver({{QStringLiteral("name"), QStringLiteral("with ") + format + with},
                               {QStringLiteral("format"), format},
                               {QStringLiteral("height"), 360},
                               {QStringLiteral("encoder"), with}});
                hands.until(
                    [&] {
                        const QString s = state().value(QStringLiteral("state")).toString();
                        return s != QLatin1String("Running") && s != QLatin1String("Queued");
                    },
                    60000);
                const QString made = state().value(QStringLiteral("destination")).toString();
                QProcess whole;
                whole.start(QStringLiteral("ffprobe"),
                            {"-v", "error", "-count_frames", "-show_entries",
                             "stream=codec_type,nb_read_frames,duration,bit_rate", "-of",
                             "compact=p=0", made});
                whole.waitForFinished(30000);
                const QString inside = QString::fromUtf8(whole.readAllStandardOutput()).simplified();
                const bool good =
                    state().value(QStringLiteral("state")).toString() == QLatin1String("Done") &&
                    inside.contains(QStringLiteral("nb_read_frames=%1").arg(frames));
                std::fprintf(stderr, "    %s with %s: %lld KB %s %s\n", qPrintable(format),
                             qPrintable(row.toMap().value(QStringLiteral("title")).toString()),
                             static_cast<long long>(QFileInfo(made).size() / 1024),
                             qPrintable(inside),
                             qPrintable(state().value(QStringLiteral("error")).toString()));
                report(good, "an export with every encoder offered holds every frame");
            }
        // One that is stopped leaves nothing.
        const QString id = edit->deliver({{QStringLiteral("name"), QStringLiteral("stopped")},
                                          {QStringLiteral("format"), QStringLiteral("prores")}});
        hands.until([&] { return state().value(QStringLiteral("progress")).toDouble() > 0.02; }, 15000);
        media->cancelJob(id);
        hands.wait(300);
        report(state().value(QStringLiteral("state")).toString() == QLatin1String("Cancelled") &&
                   QDir(project + QStringLiteral("/Exports"))
                       .entryList({QStringLiteral("stopped*")}, QDir::Files)
                       .isEmpty(),
               "an export that is stopped leaves nothing behind");
    }

    // ---- a cut that looks like one --------------------------------------------------------
    // Real sizes, several tracks and something on top: what it is like to work in, and whether
    // it keeps up. Kept beside the captures when there are any, to be opened and looked at.
    std::fprintf(stderr, "edit page: a fuller timeline\n");
    {
        const QString demo = (shots.isEmpty() ? home.path() : QDir(shots).absolutePath()) +
                             QStringLiteral("/Edit Demo");
        if (!shots.isEmpty())
            QDir(demo).removeRecursively();
        if (!report(document->createProject(demo, QStringLiteral("Edit Demo")) &&
                        make_footage(demo + QStringLiteral("/Clips")),
                    "a second project, with full-size shots in it"))
            return failures;
        const auto clip = [&](const char* name) { return demo + QStringLiteral("/Clips/") + QLatin1String(name); };
        QElapsedTimer since;
        since.start();
        media->openBinById(QStringLiteral("Clips"));
        media->refresh();
        workspace->showWorkspace(QStringLiteral("Edit"));
        edit->createTimeline(QStringLiteral("Harbour Cut"));
        const auto lay = [&](const char* name, int in, int out, const char* how) {
            edit->openSource(clip(name));
            hands.until([&] { return edit->sourceMap().value(QStringLiteral("frames")).toInt() > 0; });
            edit->setSourceIn(in);
            edit->setSourceOut(out);
            edit->perform(QLatin1String(how));
            hands.wait(20);
        };
        lay("Harbour.mp4", 20, 170, "append");
        lay("Fern.mp4", 30, 150, "append");
        lay("City.mp4", 25, 205, "append");
        lay("Lamps.mp4", 20, 200, "append");
        report(pictures().size() == 4, "four shots end to end");
        // All of it in view, or what is clicked on below is off the edge.
        hands.key(Qt::Key_Z, kShift);
        // A smaller picture over the third.
        hands.toFrame(int(pictures()[2].start) + 30);
        lay("Fern.mp4", 60, 160, "place-on-top");
        if (const ldoc::Track* over = track(ldoc::TrackKind::Video, 1); over && !over->clips.empty()) {
            hands.click(hands.on(over->clips[0].id));
            edit->setParams({{QStringLiteral("zoom_x"), 0.4}, {QStringLiteral("zoom_y"), 0.4}});
            edit->setParams({{QStringLiteral("pos_x"), 520.0}, {QStringLiteral("pos_y"), 270.0}});
        }
        for (const std::size_t i : {std::size_t(1), std::size_t(3)}) {
            hands.key(Qt::Key_A, kCtrl | kShift);
            hands.click(hands.on(pictures()[i].id));
            edit->addTransition(QStringLiteral("cross-dissolve"));
        }
        report(pictures()[1].transition.real() && pictures()[3].transition.real(),
               "two dissolves");
        hands.key(Qt::Key_A, kCtrl | kShift);
        hands.toFrame(30);
        for (const QVariant& v : edit->library()) {
            const QVariantMap row = v.toMap();
            if (row.value(QStringLiteral("title")).toString() == QLatin1String("Left Lower Third"))
                edit->addFromLibrary(row.value(QStringLiteral("kind")).toString(),
                                     row.value(QStringLiteral("type")).toString());
        }
        // The music goes under all of it, on a track of its own.
        if (!track(ldoc::TrackKind::Audio, 1))
            edit->addTrack(QStringLiteral("audio"));
        if (const ldoc::Track* bed = track(ldoc::TrackKind::Audio, 1)) {
            edit->setDestination(QString::fromStdString(bed->id.to_string()));
            hands.toFrame(0);
            lay("Music.wav", 0, int(pictures().back().end()), "overwrite");
            edit->setDestination(
                QString::fromStdString(track(ldoc::TrackKind::Audio)->id.to_string()));
        }
        report(track(ldoc::TrackKind::Audio, 1) && track(ldoc::TrackKind::Audio, 1)->clips.size() == 1 &&
                   sounds().size() == 4,
               "and music under them on its own track");
        hands.key(Qt::Key_A, kCtrl | kShift);
        hands.toFrame(int(pictures()[1].start) + 40);
        hands.key(Qt::Key_M);
        hands.key(Qt::Key_Z, kShift);
        // Asked for again: another project is another page, with a viewer of its own.
        const auto* screen = qobject_cast<EditViewer*>(hands.one(QStringLiteral("programViewer")));
        if (!report(screen != nullptr, "the new project's page has its viewer"))
            return failures;
        // From the start of the overlay, where there is most to draw.
        hands.toFrame(int(pictures()[2].start) + 30);
        const int from = edit->playhead();
        hands.key(Qt::Key_Space, kNone, QStringLiteral(" "));
        QElapsedTimer clock;
        clock.start();
        std::vector<int> seen;
        const int made = edit->engine()->made();
        double slowest = 0.0;
        while (clock.elapsed() < 3000) {
            hands.wait(5);
            if (seen.empty() || seen.back() != screen->frame()) {
                seen.push_back(screen->frame());
                slowest = std::max(slowest, edit->engine()->milliseconds());
            }
        }
        std::fprintf(stderr, "    %d drawn, the slowest in %.0f ms, from frame %d to %d\n",
                     edit->engine()->made() - made, slowest, seen.front(), seen.back());
        shot("edit-full-playing");
    {
        const auto* readout = hands.one(QStringLiteral("programFps"));
        const QString text = readout ? readout->property("text").toString() : QString();
        std::fprintf(stderr, "    the viewer says %s\n", qPrintable(text));
        report(text.endsWith(QLatin1String("fps")), "the viewer says how fast it is playing");
    }
        const double ran = double(clock.elapsed()) / 1000.0;
        const int to = edit->playhead();
        hands.key(Qt::Key_Space, kNone, QStringLiteral(" "));
        std::fprintf(stderr, "    %d frames shown in 3 s at %.0f a second, %.1f ms the last\n",
                     int(seen.size()), edit->fps(), edit->engine()->milliseconds());
        report(std::abs(double(to - from) / edit->fps() - ran) < 0.3, "it plays in time");
    // The readout counts the frames that were passed over, and only those.
    const auto lost = [&](int each) {
        PlaybackMeter meter;
        meter.setProperty("source", 25.0);
        meter.setProperty("rate", 1.0);
        for (int i = 0; i < 24; ++i) {
            if (each == 0 || i % each != 5)
                meter.saw(i);
            hands.wait(12);
        }
        std::fprintf(stderr, "    %d lost, %.1f of %.0f\n", meter.property("lost").toInt(),
                     meter.property("fps").toDouble(), meter.target());
        return meter.property("lost").toInt();
    };
    // The meter looks after 200 ms, by when a slow timer has shown it no more than 13 frames.
    report(lost(0) == 0 && lost(100) == 1 && lost(6) > 1,
           "and knows no frames lost from one, and one from several");
        report(int(seen.size()) > int(2.0 * edit->fps()), "and at full size it keeps up");
        auto* art = engine.singletonInstance<ClipArt*>("MunkiCast", "ClipArt");
        const auto dressed = [&] {
            for (const char* name : {"Harbour.mp4", "Fern.mp4", "City.mp4", "Lamps.mp4"})
                if (art->strip(clip(name)).isNull() || art->envelope(clip(name)).isEmpty())
                    return false;
            return !art->envelope(clip("Music.wav")).isEmpty();
        };
        hands.until(dressed, 10000);
        report(dressed(), "every clip has its pictures and its waveform");
        std::fprintf(stderr, "    all there %.1f s after the project opened\n",
                     double(since.elapsed()) / 1000.0);
        hands.wait(100);
        shot("edit-full");
        edit->saveAll();

        // The full screen viewer: Ctrl+F opens it, keys drive it, Escape puts it away, and the
        // page has the keyboard again afterwards.
        const auto big = [&] { return hands.one(QStringLiteral("fullScreenViewer")); };
        edit->pause();
        hands.toFrame(int(pictures()[1].start) + 25);
        QWindow* const page = QGuiApplication::focusWindow();
        const auto was = page ? page->visibility() : QWindow::Hidden;
        // Opened from the Source viewer, where the same keys drive the source.
        workspace->focusPanel(QStringLiteral("edit-source"));
        hands.key(Qt::Key_F, Qt::ControlModifier);
        hands.wait(200);
        if (report(page && big(), "Ctrl+F opens the full screen viewer")) {
            // A window of its own would leave this one covered, and a covered one gets no frames.
            report(page->visibility() == QWindow::FullScreen &&
                       big()->size() == QSizeF(page->size()),
                   "in the page's own window, over all of it");
            const auto type_there = [&](int k) {
                // The whole way round, as a keyboard's are: the page's shortcuts, then the window.
                qt_handleKeyEvent(page, QEvent::KeyPress, k, Qt::NoModifier, QString(), false, 1);
                qt_handleKeyEvent(page, QEvent::KeyRelease, k, Qt::NoModifier, QString(), false, 1);
                hands.wait(60);
            };
            const int before = edit->playhead();
            type_there(Qt::Key_Right);
            if (!report(edit->playhead() == before + 1, "keys drive the timeline from there"))
                std::fprintf(stderr, "    from %d to %d\n", before, int(edit->playhead()));
            type_there(Qt::Key_Space);
            report(edit->playing(), "Space plays from there");
            type_there(Qt::Key_Space);
            report(!edit->playing(), "and stops");
            type_there(Qt::Key_Escape);
            report(big() == nullptr, "Escape puts it away");
            hands.wait(200);
            report(QGuiApplication::focusWindow() == page && page->visibility() == was,
                   "and the page is as it was, with the keyboard");
        }

        // Every key the page has, pressed with nothing picked, a clip picked and a cut picked.
        // What each does is tested where it is made; this is that the key gets there, that no
        // timeline comes out of it broken, and that undo takes all of it back.
        const auto whole = snapshot();
        QString last;
        const auto heard = QObject::connect(edit, &Edit::performed,
                                            [&last](const QString& action) { last = action; });
        QStringList deaf;
        QStringList broken;
        QStringList stuck;
        int pressed = 0;
        for (const lsession::ActionDef& def : lsession::action_catalogue()) {
            if (def.scope != lsession::Scope::EditPage || def.default_trigger.empty())
                continue;
            const QString verb = QString::fromStdString(def.id).section(QLatin1Char('.'), 1);
            const QKeyCombination combo =
                QKeySequence(QString::fromStdString(def.default_trigger))[0];
            ++pressed;
            for (int state = 0; state < 3; ++state) {
                edit->setTool(QStringLiteral("select"));
                workspace->focusPanel(QStringLiteral("edit-timeline"));
                edit->setSelection({});
                edit->setEdges({});
                hands.toFrame(int(pictures()[1].start) + 25);
                if (state == 1)
                    edit->perform(QStringLiteral("select-clip"));
                else if (state == 2)
                    edit->perform(QStringLiteral("select-edit"));
                last.clear();
                hands.key(combo.key(), combo.keyboardModifiers());
                if (last != verb && !deaf.contains(verb))
                    deaf << verb;
                hands.wait(1);
                edit->pause();
                if (big() && verb != QLatin1String("full-screen"))
                    broken << QStringLiteral("%1 opened the full screen viewer").arg(verb);
                // Whatever it opened is put away the way a person would.
                for (int i = 0; i < 2; ++i)
                    hands.key(Qt::Key_Escape);
                if (!edit->current() || edit->current()->validate())
                    broken << QStringLiteral("%1 (%2)").arg(verb).arg(state);
                back_to(whole);
                if (edit->current()->tracks != whole.tracks && !stuck.contains(verb))
                    stuck << verb;
            }
        }
        QObject::disconnect(heard);
        if (!report(deaf.isEmpty(), "every key on the page reaches its command"))
            std::fprintf(stderr, "    not: %s\n", qPrintable(deaf.join(QStringLiteral(", "))));
        if (!report(broken.isEmpty(), "none of them breaks the timeline, whatever is picked"))
            std::fprintf(stderr, "    but: %s\n", qPrintable(broken.join(QStringLiteral(", "))));
        if (!report(stuck.isEmpty(), "and all of it can be undone"))
            std::fprintf(stderr, "    but: %s\n", qPrintable(stuck.join(QStringLiteral(", "))));
        std::fprintf(stderr, "    %d keys, three ways each\n", pressed);
        edit->saveAll();
    }

    // ---- a project that has been moved, and a file that has gone ----------------------------
    std::fprintf(stderr, "edit page: moved and missing media\n");
    {
        // As it is after a move: the same project somewhere else, and nothing where it was.
        // Copied rather than renamed because the show still open is kept in the old folder.
        document->save();
        document->flushSaves();
        const QString elsewhere = home.path() + QStringLiteral("/Moved");
        std::error_code failed;
        std::filesystem::copy(project.toStdString(), elsewhere.toStdString(),
                              std::filesystem::copy_options::recursive, failed);
        // One at a time: Windows will not rename a folder with a file open in it.
        const QString gone = project + QStringLiteral("/Clips gone/");
        QDir().mkpath(gone);
        const QDir had(project + QStringLiteral("/Clips"));
        bool taken = true;
        for (const QString& name : had.entryList(QDir::Files))
            taken = QFile::rename(had.filePath(name), gone + name) && taken;
        report(taken && had.entryList(QDir::Files).isEmpty(), "clips are taken while they are open");
        if (!report(!failed && document->openProject(elsewhere), "a project that was moved opens"))
            return failures;
        workspace->showWorkspace(QStringLiteral("Edit"));
        edit->openTimeline(elsewhere + QStringLiteral("/Timelines/To Export.mtime"));
        const QString found = elsewhere + QStringLiteral("/Clips/a red.mp4");
        report(edit->hasTimeline() && pictures().size() == 3 &&
                   pictures()[0].source == found.toStdString() &&
                   sounds()[0].source == found.toStdString(),
               "and its clips are found where they are now");
        QFile::rename(found, elsewhere + QStringLiteral("/Clips/taken.mp4"));
        edit->openTimeline(elsewhere + QStringLiteral("/Timelines/Edit Check.mtime"));
        hands.wait(3200);
        edit->openTimeline(elsewhere + QStringLiteral("/Timelines/To Export.mtime"));
        hands.wait(400);
        report(edit->offline(found), "a file that has gone is known to have");
        shot("edit-offline");
        report(edit->deliver({{QStringLiteral("name"), QStringLiteral("no")},
                              {QStringLiteral("format"), QStringLiteral("h264")}})
                   .isEmpty(),
               "nothing is exported without it");
        hands.key(Qt::Key_Z, kShift);
        hands.click(hands.on(pictures()[0].id));
        edit->relink(elsewhere + QStringLiteral("/Clips/taken.mp4"));
        report(pictures()[0].source == (elsewhere + QStringLiteral("/Clips/taken.mp4")).toStdString() &&
                   sounds()[0].source == pictures()[0].source,
               "relinked, picture and sound have the new one");
    }

    // ---- deleting timelines -----------------------------------------------------------------
    std::fprintf(stderr, "edit page: deleting timelines\n");
    {
        const auto rowOf = [&](const QString& name) -> QQuickItem* {
            for (QQuickItem* row : hands.all(QStringLiteral("timelineRow")))
                if (row->property("modelData").toMap().value(QStringLiteral("name")).toString() == name)
                    return row;
            return nullptr;
        };
        const auto asked = [&] { return hands.one(QStringLiteral("timelineDelete")) != nullptr; };
        edit->createTimeline(QStringLiteral("Inner"));
        const QString inner = edit->tabs().back().toMap().value(QStringLiteral("path")).toString();
        edit->createTimeline(QStringLiteral("Outer"));
        const QString outer = edit->tabs().back().toMap().value(QStringLiteral("path")).toString();
        hands.wait(100);
        const auto before = edit->timelines().size();

        report(hands.click(rowOf(QStringLiteral("Inner"))) && !asked(), "a timeline is clicked in the pool");
        hands.key(Qt::Key_Delete);
        report(asked(), "Delete asks first");
        shot("edit-delete-timeline");
        hands.key(Qt::Key_Escape);
        report(!asked() && edit->timelines().size() == before && QFileInfo::exists(inner),
               "Escape keeps it");
        edit->renameTimeline(QStringLiteral("Unsaved Name"));
        hands.key(Qt::Key_Delete);
        hands.key(Qt::Key_Return);
        report(!asked() && !QFileInfo::exists(inner) && edit->timelines().size() == before - 1 &&
                   !rowOf(QStringLiteral("Inner")),
               "Return deletes it");
        report(edit->hasTimeline() && edit->tabs().back().toMap().value(QStringLiteral("path")) == outer,
               "and the timeline next to it is open");
        edit->saveAll();
        report(!QFileInfo::exists(inner), "saving does not bring it back");

        hands.click(rowOf(QStringLiteral("Outer")), kNone, Qt::RightButton);
        QVariantList menu;
        if (QQuickItem* open = hands.one(QStringLiteral("poolMenu")))
            menu = open->property("items").toList();
        report(!menu.isEmpty() && menu.back().toMap().value(QStringLiteral("text")).toString().startsWith(
                                      QStringLiteral("Delete Timeline")),
               "right-clicking one offers to delete it");
        hands.key(Qt::Key_Escape);
        hands.key(Qt::Key_Delete);
        report(asked() && hands.click(QStringLiteral("timelineDeleteAccept")) && !QFileInfo::exists(outer),
               "and the button in the question does");
        // A Delete that is for a clip must never reach a timeline.
        const auto left = edit->timelines().size();
        hands.click(hands.one(QStringLiteral("timelineLanes")));
        hands.key(Qt::Key_Delete);
        report(!asked() && edit->timelines().size() == left, "a Delete on the timeline is not for the pool");
    }

    std::fprintf(stderr, "edit page: %d checks, %d failed\n", checks, failures);
    std::fprintf(stderr, "%s\n", failures == 0 ? "edit page check passed" : "EDIT PAGE CHECK FAILED");
    return failures;
}

} // namespace munkicast::ui
