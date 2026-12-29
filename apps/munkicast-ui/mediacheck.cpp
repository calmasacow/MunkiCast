// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Media page, worked by mouse and by key on a project made for it.

#include "checkhands.hpp"
#include "copier.hpp"
#include "document.hpp"
#include "edit.hpp"
#include "editcheck.hpp"
#include "media.hpp"
#include "storage.hpp"
#include <lcut/media.hpp>
#include "workspace.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QQmlEngine>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <ldoc/project.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>

namespace munkicast::ui {
namespace {

/// Each of these at once: starting them one after another is most of what the check would take.
bool make_all(const QList<QStringList>& jobs) {
    std::vector<std::unique_ptr<QProcess>> running;
    for (const QStringList& args : jobs) {
        running.push_back(std::make_unique<QProcess>());
        running.back()->setProcessChannelMode(QProcess::ForwardedChannels);
        running.back()->start(QStandardPaths::findExecutable(QStringLiteral("ffmpeg")),
                              QStringList{"-v", "error", "-y"} + args);
    }
    bool good = true;
    for (const auto& p : running)
        good = p->waitForFinished(60000) && p->exitCode() == 0 && good;
    return good;
}

QStringList shot(const char* colour, int seconds, const QString& file) {
    return {"-f", "lavfi", "-i", QStringLiteral("color=%1:size=320x180:rate=30:duration=%2").arg(QLatin1String(colour)).arg(seconds),
            "-f", "lavfi", "-i", QStringLiteral("sine=frequency=440:duration=%1").arg(seconds),
            "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest", file};
}

QByteArray sum_of(const QString& file) {
    QFile f(file);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return f.open(QIODevice::ReadOnly) && hash.addData(&f) ? hash.result() : QByteArray{};
}

} // namespace

int check_media_page(QQmlEngine& engine, QQuickWindow& window, const QString& shots) {
    int failures = 0;
    int checks = 0;
    std::function<void()> seen = [] {};
    const auto report = [&](bool good, const char* what) {
        ++checks;
        failures += good ? 0 : 1;
        std::fprintf(stderr, "  %s %s\n", good ? "ok  " : "FAIL", what);
        if (!good)
            seen();
        return good;
    };
    auto* edit = engine.singletonInstance<Edit*>("MunkiCast", "Edit");
    auto* media = engine.singletonInstance<Media*>("MunkiCast", "Media");
    auto* document = engine.singletonInstance<Document*>("MunkiCast", "Document");
    auto* workspace = engine.singletonInstance<Workspace*>("MunkiCast", "Workspace");
    auto* storage = engine.singletonInstance<Storage*>("MunkiCast", "Storage");
    auto* copier = engine.singletonInstance<Copier*>("MunkiCast", "Copier");
    if (!edit || !media || !document || !workspace || !storage || !copier)
        return 1;
    QStringList notices;
    const auto hear = [&](const QString& n) { notices << n; };
    QObject::connect(edit, &Edit::notice, &window, hear);
    QObject::connect(media, &Media::notice, &window, hear);
    QObject::connect(copier, &Copier::notice, &window, hear);

    /// What there was to see when something was wrong.
    seen = [&] {
        std::fprintf(stderr, "    in '%s':", qPrintable(media->openPlace().value("name").toString()));
        for (const MediaItem& i : media->items())
            std::fprintf(stderr, " [%s%s]", media->pickedKeys().contains(i.key) ? "*" : "",
                         qPrintable(i.name));
        const QVariantMap src = edit->sourceMap();
        std::fprintf(stderr, "\n    viewer: %s at %d, %d to %d of %d\n",
                     qPrintable(src.value("name").toString()), edit->sourcePosition(),
                     src.value("in").toInt(), src.value("out").toInt(), src.value("frames").toInt());
        if (const ldoc::Timeline* t = edit->current())
            for (const ldoc::Track& track : t->tracks) {
                std::fprintf(stderr, "    %s:", track.name.c_str());
                for (const ldoc::Clip& c : track.clips)
                    std::fprintf(stderr, " [%s %lld-%lld from %lld]", c.name.c_str(),
                                 static_cast<long long>(c.start), static_cast<long long>(c.end()),
                                 static_cast<long long>(c.source_in));
                std::fprintf(stderr, "\n");
            }
        if (!notices.isEmpty())
            std::fprintf(stderr, "    said: %s\n", qPrintable(notices.last()));
    };

    const Hands hands(window, *edit);
    const auto picture = [&](const char* name) {
        if (shots.isEmpty())
            return;
        QDir().mkpath(shots);
        hands.wait(400);
        window.grabWindow().save(shots + QLatin1Char('/') + QLatin1String(name) + QStringLiteral(".png"));
    };
    const auto rows = [&] { return hands.all(QStringLiteral("poolFileRow")); };
    /// One of these by what a property of it says, once it is drawn.
    const auto the = [&](const char* kind, const char* property, const QString& value) {
        QQuickItem* found = nullptr;
        hands.until([&] {
            for (QQuickItem* i : hands.all(QLatin1String(kind)))
                if (i->property(property).toString() == value)
                    found = i;
            return found != nullptr;
        }, 1500);
        hands.wait(40); // And where it will stay.
        return found;
    };
    const auto row = [&](const QString& name) { return the("poolFileRow", "name", name); };
    const auto place = [&](const QString& id) { return the("poolPlace", "binId", id); };
    const auto carry = [&](QQuickItem* from, QQuickItem* to) {
        if (from && to)
            hands.drag(Hands::middle(from), Hands::middle(to));
        else
            std::fprintf(stderr, "    there was no %s\n", from ? "place to carry it to" : "clip to carry");
    };
    const auto item = [&](const QString& name) {
        for (const MediaItem& i : media->items())
            if (i.name == name)
                return i;
        return MediaItem{};
    };
    /// Choose a row of whatever menu is open, and of the one that opens from it.
    const auto choose = [&](const QString& text, const QString& then = {}) {
        for (const QString& wanted : {text, then}) {
            if (wanted.isEmpty())
                continue;
            bool hit = false;
            for (QQuickItem* i : hands.all(QStringLiteral("stripMenuItem")))
                if (!hit && i->property("label").toString() == wanted) {
                    hands.click(i);
                    hit = true;
                }
            if (!hit)
                return false;
        }
        return true;
    };
    const auto names = [&] {
        QStringList out;
        for (const MediaItem& i : media->items())
            out << i.name;
        return out;
    };
    /// The prompt for one line of text, answered.
    const auto answer = [&](const QString& text) {
        hands.type(text);
        hands.key(Qt::Key_Return);
    };

    // ---- a project with something in it ---------------------------------------------------
    std::fprintf(stderr, "media page: setting up\n");
    const QTemporaryDir home;
    const QString project = home.path() + QStringLiteral("/Media Check");
    const QString card = home.path() + QStringLiteral("/CARD");
    QDir().mkpath(card + QStringLiteral("/DCIM/100 A"));
    QDir().mkpath(card + QStringLiteral("/DCIM/101"));
    std::fprintf(stderr, "media page: no project\n");
    workspace->showWorkspace(QStringLiteral("Edit"));
    hands.wait(300);
    report(!media->hasProject() && media->tree().isEmpty() && media->bins().isEmpty() &&
               hands.all(QStringLiteral("poolPlace")).isEmpty() && hands.all(QStringLiteral("binTile")).isEmpty(),
           "with no project open there are no bins");
    hands.click(QStringLiteral("newTimelineButton"));
    report(hands.one(QStringLiteral("noProjectDialog")) && !hands.one(QStringLiteral("timelineDialog")) &&
               hands.one(QStringLiteral("noProjectOpen")),
           "and New Timeline says so instead of asking for a timeline");
    picture("media-no-project");
    hands.click(QStringLiteral("noProjectNew"));
    report(!hands.one(QStringLiteral("noProjectDialog")) && hands.one(QStringLiteral("projectDialog")),
           "New Project there goes on to the project's dialog");
    hands.key(Qt::Key_Escape);
    hands.click(QStringLiteral("newTimelineButton"));
    hands.click(QStringLiteral("noProjectCancel"));
    report(!hands.one(QStringLiteral("noProjectDialog")) && !hands.one(QStringLiteral("projectDialog")),
           "and Cancel goes back");
    report(document->createProject(project, QStringLiteral("Media Check")), "a project can be made");
    const QString clips = project + QStringLiteral("/Clips/");
    // Somebody talking, as a camera across the room heard it and as a recorder beside them did:
    // bursts at times that never repeat.
    const QString talk = QStringLiteral("aevalsrc='0.6*sin(2*PI*300*%1)*gt(sin(%1*7.3)+sin(%1*%1*0.37)+sin(%1*17.1),0.4)"
                                        "*(0.4+0.6*abs(sin(%1*2.9)))':s=48000:d=%2");
    report(make_all({shot("0xC02020", 4, clips + QStringLiteral("a red.mp4")),
                     shot("0x20C020", 4, clips + QStringLiteral("b green #2.mp4")),
                     shot("0x2020C0", 4, clips + QStringLiteral("c blue.mp4")),
                     shot("0x808080", 2, project + QStringLiteral("/Recordings/today.mkv")),
                     {"-f", "lavfi", "-i", "color=orange:size=320x180", "-frames:v", "1",
                      project + QStringLiteral("/Graphics/card.png")},
                     {"-f", "lavfi", "-i", "color=red:size=320x180:rate=30:duration=2", "-f", "lavfi",
                      "-i", "testsrc=size=320x180:rate=30:duration=2", "-f", "lavfi", "-i",
                      "color=blue:size=320x180:rate=30:duration=2", "-filter_complex",
                      "[0][1][2]concat=n=3:v=1", "-pix_fmt", "yuv420p",
                      home.path() + QStringLiteral("/three.mp4")},
                     {"-f", "lavfi", "-i", "color=gray:size=320x180:rate=30:duration=12", "-f", "lavfi",
                      "-i", talk.arg(QStringLiteral("(t+5.5)")).arg(12), "-filter:a", "volume=0.3",
                      "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
                      home.path() + QStringLiteral("/interview.mp4")},
                     {"-f", "lavfi", "-i", talk.arg(QStringLiteral("t")).arg(30),
                      home.path() + QStringLiteral("/boom.wav")},
                     shot("0x405060", 1, card + QStringLiteral("/DCIM/100 A/C0001.mp4")),
                     shot("0x605040", 1, card + QStringLiteral("/DCIM/101/C0001.mp4"))}),
           "and media to go in it");
    {
        QFile note(card + QStringLiteral("/DCIM/index.bin"));
        report(note.open(QIODevice::WriteOnly) && note.write("not media") > 0, "and a card with more than clips on it");
    }
    workspace->showWorkspace(QStringLiteral("Media"));
    workspace->resetLayout();
    media->refresh();
    hands.wait(300);
    report(hands.one(QStringLiteral("mediaTopBar")) && hands.all(QStringLiteral("binTile")).size() == 3,
           "the page opens on the pool, with the project's own bins");
    report(hands.one(QStringLiteral("storageList")) && hands.one(QStringLiteral("sourceTransport")),
           "with storage and a viewer above it");
    const QVariantList thirty{QVariantMap{{"field", "fps"}, {"op", "is"}, {"value", "30"}}};
    report(hands.until([&] { return media->wouldFind(false, thirty) == 4; }, 15000),
           "every file is opened to see what it is, on screen or not");

    // ---- picking ---------------------------------------------------------------------------
    std::fprintf(stderr, "media page: picking\n");
    hands.click(place(QStringLiteral("Clips")));
    report(hands.until([&] { return rows().size() == 3; }), "a click on a bin shows what is in it");
    report(hands.until([&] {
               const auto strips = hands.all(QStringLiteral("poolFilmstrip"));
               return strips.size() == 3 && std::ranges::all_of(strips, [](const QQuickItem* s) {
                          return s->property("status").toInt() == 1; // Image.Ready
                      });
           }, 10000), "and each clip's picture appears while it is being looked at");
    media->sortBy(QStringLiteral("name"));
    hands.wait();
    hands.click(row(QStringLiteral("a red.mp4")));
    report(media->pickedCount() == 1 && edit->sourceMap().value("path").toString() == clips + "a red.mp4",
           "a click picks a clip and opens it in the viewer");
    hands.click(row(QStringLiteral("c blue.mp4")), kShift);
    report(media->pickedCount() == 3, "Shift takes the run between");
    hands.click(row(QStringLiteral("b green #2.mp4")), kCtrl);
    report(media->pickedCount() == 2, "Ctrl takes one out");
    hands.key(Qt::Key_A, kCtrl);
    report(media->pickedCount() == 3, "Ctrl+A takes them all");
    hands.click(row(QStringLiteral("a red.mp4")));
    hands.key(Qt::Key_Down);
    report(item("b green #2.mp4").key == edit->sourceMap().value("key").toString() && media->pickedCount() == 1,
           "Down goes on to the next, and opens it");
    hands.until([&] { return edit->sourceMap().value("frames").toInt() > 0; });
    hands.key(Qt::Key_Space);
    const bool ran = hands.until([&] { return edit->sourcePosition() > 5; }, 5000);
    hands.key(Qt::Key_Space);
    report(ran, "Space plays it, whatever is in its name");

    // ---- what is said about them -------------------------------------------------------------
    std::fprintf(stderr, "media page: rating and tagging\n");
    hands.click(row(QStringLiteral("a red.mp4")));
    hands.key(Qt::Key_4);
    report(item("a red.mp4").said.rating == 4, "a number rates the clip");
    report(media->selectedItem().value("name").toString() == QLatin1String("b green #2.mp4"),
           "and goes on to the next");
    hands.key(Qt::Key_G);
    hands.key(Qt::Key_X);
    report(item("b green #2.mp4").said.good && item("c blue.mp4").said.rejected,
           "G is a good take and X is a reject");
    hands.key(Qt::Key_Z, kCtrl);
    report(!item("c blue.mp4").said.rejected && item("b green #2.mp4").said.good,
           "Ctrl+Z takes back the last thing said");
    hands.key(Qt::Key_Z, kCtrl | kShift);
    report(item("c blue.mp4").said.rejected, "and Ctrl+Shift+Z says it again");
    hands.click(row(QStringLiteral("a red.mp4")));
    hands.click(row(QStringLiteral("b green #2.mp4")), kCtrl);
    hands.click(QStringLiteral("star3"));
    report(item("a red.mp4").said.rating == 3 && item("b green #2.mp4").said.rating == 3,
           "a star pressed is given to everything picked");
    hands.key(Qt::Key_T);
    answer(QStringLiteral("Night"));
    report(item("a red.mp4").said.keywords == std::vector<std::string>{"Night"} &&
               item("b green #2.mp4").said.keywords == std::vector<std::string>{"Night"},
           "T and a word is a keyword on both");
    report(item("a red.mp4").said.rating == 3, "and typing it rated nothing");
    report(hands.all(QStringLiteral("keywordTag")).size() == 1, "which is shown as a tag");
    answer(QStringLiteral("night"));
    report(media->keywords() == QStringList{QStringLiteral("Night")}, "the same word in small letters is the same word");
    hands.key(Qt::Key_Escape);
    if (QQuickItem* note = hands.one(QStringLiteral("note-scene"))) {
        hands.click(QPointF(note->mapToScene(QPointF(note->width() - 20, note->height() / 2))));
        answer(QStringLiteral("12"));
    }
    report(item("a red.mp4").said.notes["scene"] == "12", "a field typed into is kept");
    picture("media-tagged");
    hands.click(row(QStringLiteral("c blue.mp4")));
    report(place(QStringLiteral("keyword:Night")) != nullptr, "a keyword is a bin");
    carry(row(QStringLiteral("c blue.mp4")), place(QStringLiteral("keyword:Night")));
    report(item("c blue.mp4").said.keywords == std::vector<std::string>{"Night"},
           "and a clip dropped on it is given the keyword");

    // ---- bins ----------------------------------------------------------------------------------
    std::fprintf(stderr, "media page: bins\n");
    hands.key(Qt::Key_N, kCtrl | kShift);
    answer(QStringLiteral("Interviews"));
    const QString bin = media->openBin();
    report(media->openPlace().value("name").toString() == QLatin1String("Interviews"),
           "Ctrl+Shift+N and a name is a bin, and opens it");
    hands.key(Qt::Key_N, kCtrl | kShift);
    answer(QStringLiteral("Louis"));
    const QString inner = media->openBin();
    report(media->openPlace().value("parent").toString() == bin, "another made there is inside it");
    hands.click(place(QStringLiteral("Clips")));
    hands.click(row(QStringLiteral("a red.mp4")));
    hands.click(row(QStringLiteral("b green #2.mp4")), kCtrl);
    carry(row(QStringLiteral("a red.mp4")), place(inner));
    hands.click(place(inner));
    report(names() == QStringList({"a red.mp4", "b green #2.mp4"}), "two picked clips are carried into it together");
    hands.click(place(QStringLiteral("Clips")));
    report(rows().size() == 3, "and are still where they were");
    carry(row(QStringLiteral("a red.mp4")), place(bin));
    hands.click(place(bin));
    report(names() == QStringList{QStringLiteral("a red.mp4")} && hands.all(QStringLiteral("binTile")).size() == 1,
           "a clip can be in two bins, and a bin shows the ones inside it");
    const auto nodes = document->projectForBindings();
    hands.click(row(QStringLiteral("a red.mp4")));
    hands.key(Qt::Key_Delete);
    report(names().isEmpty() && QFileInfo::exists(clips + "a red.mp4"), "Delete takes it out of the bin and leaves the file");
    report(document->projectForBindings() == nodes, "and nothing out of the show");
    hands.key(Qt::Key_Z, kCtrl);
    report(names().size() == 1, "which can be undone");
    carry(place(inner), place({}));
    report(std::ranges::any_of(media->bins(), [&](const QVariant& b) {
               return b.toMap().value("id") == inner && b.toMap().value("parent").toString().isEmpty();
           }), "a bin can be dragged out of the one it is in");
    carry(place(inner), place(bin));
    report(std::ranges::any_of(media->bins(), [&](const QVariant& b) {
               return b.toMap().value("id") == inner && b.toMap().value("parent") == bin;
           }), "and back into it");
    hands.click(row(QStringLiteral("a red.mp4")), kNone, Qt::RightButton);
    report(choose(QStringLiteral("Rename…")), "a clip has a menu");
    hands.key(Qt::Key_A, kCtrl);
    answer(QStringLiteral("The Red One"));
    report(row(QStringLiteral("The Red One")) && QFileInfo::exists(clips + "a red.mp4"),
           "and can be called something else without its file being");
    hands.key(Qt::Key_Z, kCtrl);

    // ---- finding ---------------------------------------------------------------------------------
    std::fprintf(stderr, "media page: finding\n");
    media->openBinById(QStringLiteral("stock:all"));
    hands.until([&] { return rows().size() == 5; });
    report(rows().size() == 5, "All Media has everything");
    hands.key(Qt::Key_F, kCtrl);
    hands.type(QStringLiteral("night gre"));
    report(names() == QStringList{QStringLiteral("b green #2.mp4")}, "Ctrl+F finds by keyword and by name at once");
    hands.key(Qt::Key_Escape);
    report(names().size() == 5, "and Escape has it all back");
    hands.click(QStringLiteral("poolFilter"));
    choose(QStringLiteral("Stills"));
    report(names() == QStringList{QStringLiteral("card.png")}, "the filter shows only stills");
    hands.click(QStringLiteral("poolFilter"));
    choose(QStringLiteral("Clear"));
    media->openBinById(QStringLiteral("stock:today"));
    report(names() == QStringList{QStringLiteral("today.mkv")}, "Today's Recordings has today's recording");
    media->openBinById(QStringLiteral("stock:good"));
    report(names() == QStringList{QStringLiteral("b green #2.mp4")}, "Good Takes has the good take");
    hands.click(QStringLiteral("poolMore"));
    choose(QStringLiteral("New Smart Bin…"));
    report(hands.one(QStringLiteral("smartBinDialog")) != nullptr, "a smart bin is made in a dialog");
    hands.type(QStringLiteral("Best"));
    hands.click(QStringLiteral("ruleField"));
    choose(QStringLiteral("Rating"));
    hands.click(QStringLiteral("ruleValue"));
    hands.type(QStringLiteral("3"));
    report(hands.one(QStringLiteral("smartBinFinds")) &&
               hands.one(QStringLiteral("smartBinFinds"))->property("text").toString().contains(QLatin1Char('2')),
           "which says how many clips it would have");
    picture("media-smart-bin");
    hands.click(QStringLiteral("smartBinAccept"));
    report(media->openPlace().value("name").toString() == QLatin1String("Best") && names().size() == 2,
           "and has them");
    const QString best = media->openBin();
    media->pick(0);
    hands.key(Qt::Key_1);
    report(names().size() == 1 && media->selected() == 0, "a clip rated out of it leaves, and the next is picked");
    hands.key(Qt::Key_Z, kCtrl);
    report(names().size() == 2, "and comes back when that is undone");
    media->openBinById(QStringLiteral("Clips"));
    hands.click(QStringLiteral("poolAsList"));
    media->sortBy({});
    for (QQuickItem* head : hands.all(QStringLiteral("poolColumn")))
        if (head->property("column").toString() == QLatin1String("name"))
            for (int i = 0; i < 2; ++i)
                hands.click(QPointF(head->mapToScene(QPointF(40, 8))));
    report(names().value(0) == QLatin1String("c blue.mp4") && rows().size() == 3,
           "as a list, a heading pressed twice sorts by it from the end");
    picture("media-list");
    media->sortBy({});

    // ---- marks, markers and parts ------------------------------------------------------------------
    std::fprintf(stderr, "media page: marking\n");
    media->sortBy(QStringLiteral("name"));
    hands.wait();
    hands.click(row(QStringLiteral("a red.mp4")));
    hands.until([&] { return edit->sourceMap().value("frames").toInt() > 60; });
    const auto go = [&](int frame) {
        edit->seekSource(double(frame) / edit->fps());
        hands.until([&] { return std::abs(edit->sourcePosition() - frame) <= 1; });
    };
    go(30);
    hands.key(Qt::Key_I);
    hands.key(Qt::Key_M);
    go(59);
    hands.key(Qt::Key_O);
    const int in = edit->sourceMap().value("in").toInt();
    const int out = edit->sourceMap().value("out").toInt();
    report(std::abs(in - 30) <= 1 && std::abs(out - 60) <= 1, "I and O mark what is wanted of it");
    report(item("a red.mp4").said.markers.size() == 1, "and M marks a place");
    hands.click(row(QStringLiteral("c blue.mp4")));
    report(edit->sourceMap().value("in").toInt() == 0, "another clip has marks of its own");
    hands.click(row(QStringLiteral("a red.mp4")));
    report(edit->sourceMap().value("in").toInt() == in && edit->sourceMap().value("out").toInt() == out,
           "and the first still has its when it is opened again");
    hands.key(Qt::Key_B, kAlt);
    const MediaItem part = item("a red part 1");
    report(part.said.subclip() && std::abs(part.seconds() - 1.0) < 0.1, "Alt+B keeps that stretch as a clip of its own");
    hands.click(row(QStringLiteral("a red part 1")));
    report(edit->sourceMap().value("path").toString() == clips + "a red.mp4" &&
               edit->sourceMap().value("in").toInt() == in,
           "which opens as that part of the file");
    hands.key(Qt::Key_5);
    report(item("a red part 1").said.rating == 5 && item("a red.mp4").said.rating == 3, "and is rated apart from it");

    // ---- to the timeline ----------------------------------------------------------------------------
    std::fprintf(stderr, "media page: into the edit\n");
    hands.click(row(QStringLiteral("a red part 1")));
    hands.click(row(QStringLiteral("c blue.mp4")), kCtrl);
    hands.click(row(QStringLiteral("c blue.mp4")), kNone, Qt::RightButton);
    choose(QStringLiteral("New Timeline From Selection…"));
    hands.key(Qt::Key_A, kCtrl);
    answer(QStringLiteral("Cut One"));
    hands.wait(200);
    const auto video = [&]() -> const std::vector<ldoc::Clip>& {
        static const std::vector<ldoc::Clip> none;
        if (edit->current())
            for (const ldoc::Track& t : edit->current()->tracks)
                if (t.kind == ldoc::TrackKind::Video)
                    return t.clips;
        return none;
    };
    const auto audio = [&]() -> const std::vector<ldoc::Clip>& {
        static const std::vector<ldoc::Clip> none;
        if (edit->current())
            for (const ldoc::Track& t : edit->current()->tracks)
                if (t.kind == ldoc::TrackKind::Audio)
                    return t.clips;
        return none;
    };
    report(workspace->activeWorkspaceName() == QLatin1String("Edit") && video().size() == 2,
           "a new timeline is made of what is picked, and shown");
    if (video().size() == 2) {
        report(std::abs(int(video()[0].duration) - (out - in)) <= 1 && video()[0].source_in == in &&
                   video()[0].name == "a red part 1" && video()[1].start == video()[0].end(),
               "the part is only the part, and the next comes after it");
        report(edit->current()->width == 320 && std::abs(edit->fps() - 30.0) < 0.01,
               "in the shape and at the speed of the clips");
    }
    media->openBinById(QStringLiteral("Clips"));
    hands.wait(500);
    report(item("c blue.mp4").used == 1 && item("b green #2.mp4").used == 0, "what is on a timeline is known to be used");
    if (hands.lanes() && !rows().isEmpty()) {
        report(place(best) != nullptr, "the Edit page's pool has the same bins");
        media->openBinById(inner);
        hands.wait(100);
        media->pickAll();
        const int had = int(video().size());
        hands.key(Qt::Key_Z, kShift);
        const QPointF at = hands.on(video().back().id, 1.02);
        if (QQuickItem* first = rows().value(0))
            hands.drag(Hands::middle(first), at);
        report(int(video().size()) == had + 2 && video()[std::size_t(had) + 1].start == video()[std::size_t(had)].end(),
               "two clips carried from it onto a track are laid end to end");
        hands.key(Qt::Key_Z, kCtrl);
        report(int(video().size()) == had, "as one thing to undo");
    }

    // ---- sound recorded apart, scenes and small copies --------------------------------------------------
    std::fprintf(stderr, "media page: sound, scenes and proxies\n");
    workspace->showWorkspace(QStringLiteral("Media"));
    hands.wait(200);
    const QString work = media->createBin(QStringLiteral("Work"));
    media->openBinById(work);
    media->takeIn({home.path() + "/interview.mp4", home.path() + "/boom.wav", home.path() + "/three.mp4"}, work);
    hands.until([&] { return media->items().size() == 3 && std::ranges::all_of(media->items(), &MediaItem::probed); }, 8000);
    media->pickAll();
    media->syncSound();
    report(hands.until([&] { return !item("interview.mp4").said.sound.empty(); }, 15000),
           "a recording is found for a picture by listening to both");
    report(std::abs(item("interview.mp4").said.sound_offset - 5.5) < 0.02, "at the place it was made");
    report(item("three.mp4").said.sound.empty(), "and none for the one that has no sound of its own");
    edit->createTimeline(QStringLiteral("Synced"));
    edit->placeClips({item("interview.mp4").key}, QStringLiteral("append"));
    report(audio().size() == 1 && audio()[0].source == (home.path() + "/boom.wav").toStdString() &&
               std::abs(int(audio()[0].source_in) - 165) <= 1 && video().size() == 1 && audio()[0].link == video()[0].link,
           "and is what goes on the timeline with it");
    media->findScenes(item("three.mp4").key);
    report(hands.until([&] {
               return std::ranges::any_of(media->bins(), [](const QVariant& b) {
                   return b.toMap().value("name").toString() == QLatin1String("three scenes") &&
                          b.toMap().value("items").toInt() == 3; });
           }, 15000), "a file is cut up where its picture changes");
    media->pickNone();
    media->pick(int(names().indexOf(QStringLiteral("three.mp4"))));
    media->makeProxies();
    const QString three = home.path() + "/three.mp4";
    report(hands.until([&] { return media->playPath(three) != three; }, 20000) &&
               QFileInfo(media->playPath(three)).size() > 0,
           "a small copy is made and played in its place");
    const QString first = media->playPath(three);
    media->setProxyFormat(QStringLiteral("prores"));
    media->setProxyHeight(720);
    media->makeProxies();
    report(hands.until([&] { return media->playPath(three).endsWith(QLatin1String(".mov")); }, 20000) &&
               lcut::probe(media->playPath(three).toStdString()).codec == "prores" &&
               !QFileInfo::exists(first),
           "one made again as ProRes takes its place");
    const auto queued = media->queue().size();
    media->makeProxies();
    report(media->queue().size() == queued, "and is not made twice");
    media->setProxies(false);
    report(media->playPath(three) == three, "until they are switched off");

    // ---- what the show plays ----------------------------------------------------------------------
    std::fprintf(stderr, "media page: live bins\n");
    {
        const QString played = card + QStringLiteral("/DCIM/100 A/C0001.mp4");
        const QString gone = card + QStringLiteral("/gone.webm");
        const auto count_of = [&](const QString& id) {
            for (const QVariant& b : media->tree())
                if (b.toMap().value("id") == id)
                    return b.toMap().value("count").toInt();
            return -1;
        };
        const auto source = [&](const char* type, const char* key, const QString& file) {
            document->addNewSourceToScene(QFileInfo(file).baseName(), QLatin1String(type), true);
            hands.wait();
            document->applySourceSettings(
                document->nodeProperties().value(QStringLiteral("sourceId")).toString(), QString{},
                {{QLatin1String(key), file}});
        };
        const QString films = QStringLiteral("live:source.media");
        const QString stills = QStringLiteral("live:source.image");
        report(count_of(films) == -1 && count_of(QStringLiteral("heading:live")) == -1,
               "a show that plays no files has no live bins");
        const int all = count_of(QStringLiteral("stock:all"));
        source("source.media", "localFile", played);
        source("source.media", "localFile", gone);
        source("source.image", "file", project + QStringLiteral("/Graphics/card.png"));
        report(count_of(films) == 2 && count_of(stills) == 1,
               "a source added to the show is in the live bin for its type");
        hands.click(place(stills));
        report(names() == QStringList{QStringLiteral("card.png")}, "an image with the images");
        hands.click(place(films));
        report(names() == QStringList({"C0001.mp4", "gone.webm"}), "and films with the media");
        report(hands.until([&] {
                   return item("gone.webm").offline && !item("C0001.mp4").offline &&
                          item("C0001.mp4").probe.width == 320;
               }, 10000), "with what they are, and which one is missing");
        report(count_of(QStringLiteral("stock:all")) == all && !media->said(played),
               "and none of it counted as the pool's");
        hands.click(row(QStringLiteral("C0001.mp4")));
        report(edit->sourceMap().value("path").toString() == played, "one can be looked at");
        picture("media-live-bins");
        hands.key(Qt::Key_Delete);
        report(names().size() == 2, "and not deleted from there");
        hands.key(Qt::Key_4);
        report(media->said(played) && media->said(played)->rating == 4 &&
                   count_of(QStringLiteral("stock:all")) == all + 1,
               "rating one puts it in the pool");
        hands.key(Qt::Key_Z, kCtrl);
        report(!media->said(played) && names().size() == 2 && count_of(QStringLiteral("stock:all")) == all,
               "which can be undone");
        carry(row(QStringLiteral("C0001.mp4")), place(bin));
        report(count_of(QStringLiteral("stock:all")) == all + 1 && names().size() == 2,
               "one dragged to a bin is a link in both");
        hands.key(Qt::Key_Z, kCtrl);
        for (int i = 0; i < 6; ++i)
            document->undo();
        hands.wait();
        report(count_of(films) == -1 && media->openBin().isEmpty(),
               "and with the sources gone the bins are too");
    }

    // ---- storage, and copying a card ----------------------------------------------------------------
    std::fprintf(stderr, "media page: storage\n");
    storage->open(card + QStringLiteral("/DCIM"));
    report(hands.until([&] { return hands.all(QStringLiteral("storageRow")).size() == 2; }),
           "a folder is looked through, for folders and media");
    const auto stored = [&](const QString& path) { return the("storageRow", "path", path); };
    if (QQuickItem* folder = stored(card + "/DCIM/101"))
        hands.doubleClick(Hands::middle(folder));
    const QString loose = card + "/DCIM/101/C0001.mp4";
    hands.until([&] { return stored(loose) != nullptr; });
    hands.click(stored(loose));
    report(edit->sourceMap().value("path").toString() == loose && !media->holds(loose),
           "a file there can be looked at without being brought in");
    const auto about = [&](const char* what) { return media->selectedItem().value(what).toString(); };
    report(hands.until([&] { return about("resolution") == QLatin1String("320x180"); }) &&
               about("path") == loose && media->pickedCount() == 0 &&
               hands.one(QStringLiteral("detailName"))->property("text").toString() ==
                   QLatin1String("C0001.mp4"),
           "with its details beside it");
    hands.key(Qt::Key_4);
    report(media->said(loose) && media->said(loose)->rating == 4 && media->holds(loose) &&
               about("path") == loose,
           "and rating it there puts it in the pool");
    hands.key(Qt::Key_Z, Qt::ControlModifier);
    report(!media->holds(loose) && about("path") == loose, "which can be undone");
    carry(stored(loose), place(work));
    report(media->holds(loose), "and dragged into a bin");
    hands.click(QStringLiteral("storageUp"));
    hands.click(QStringLiteral("storageUp"));
    hands.until([&] { return stored(card + "/DCIM") != nullptr; });
    carry(stored(card + "/DCIM"), place({}));
    report(hands.until([&] {
               const auto all = media->bins();
               const auto named = [&](const char* n) {
                   return std::ranges::count_if(all, [&](const QVariant& b) { return b.toMap().value("name").toString() == QLatin1String(n); }); };
               return named("DCIM") == 1 && named("100 A") == 1 && named("101") == 1;
           }), "a folder dropped on the pool becomes bins of the same shape");

    const QString one = home.path() + "/Backup 1";
    const QString two = home.path() + "/Backup 2";
    QDir().mkpath(one + "/CARD");
    QDir().mkpath(two);
    {
        QFile old(one + "/CARD/keep.txt");
        report(old.open(QIODevice::WriteOnly) && old.write("mine") == 4, "somebody's own folder is in the way");
    }
    report(copier->copyFolder(card, {one, two}), "a card is copied to two places");
    report(hands.until([&] { return !copier->busy() && copier->jobs().value(0).toMap().value("state") == "Done"; }, 15000),
           "and the copies are read back and are the same");
    report(sum_of(one + "/CARD (2)/DCIM/100 A/C0001.mp4") == sum_of(card + "/DCIM/100 A/C0001.mp4") &&
               QFileInfo::exists(two + "/CARD/DCIM/index.bin") && QDir(one + "/CARD").entryList(QDir::Files) == QStringList{"keep.txt"},
           "everything on it, beside what was there and not into it");
    {
        QFile list(two + "/CARD/checksums.sha256");
        report(list.open(QIODevice::ReadOnly) &&
                   list.readAll().contains(sum_of(loose).toHex() + "  DCIM/101/C0001.mp4\n"),
               "with a list anybody can check it by");
    }
    report(!copier->copyFolder(card, {card + "/DCIM"}), "a card is not copied into itself");

    // ---- files that move ------------------------------------------------------------------------------
    std::fprintf(stderr, "media page: files that move\n");
    const QString away = home.path() + "/Moved/deep";
    QDir().mkpath(away);
    report(QFile::rename(home.path() + "/interview.mp4", away + "/interview.mp4") &&
               QFile::rename(clips + "a red.mp4", away + "/a red.mp4"), "two files are moved behind its back");
    media->refresh();
    hands.wait(500);
    report(media->offlineCount() >= 2 && hands.one(QStringLiteral("findMissing")), "they are shown as missing and not forgotten");
    {
        QFile wrong(home.path() + "/Moved/interview.mp4"); // The same name, and not the same file.
        report(wrong.open(QIODevice::WriteOnly) && wrong.write("no") == 2, "beside another file of the same name");
    }
    media->relinkFrom(home.path() + "/Moved");
    report(hands.until([&] { return media->offlineCount() == 0 && media->working().isEmpty(); }, 8000),
           "one search of a folder finds them all");
    report(media->said(away + "/a red.mp4") && media->said(away + "/a red.mp4")->rating == 3 &&
               media->fileOf(away + "/a red.mp4" + part.key.mid(part.key.lastIndexOf('#'))) == away + "/a red.mp4",
           "with everything that was said about them, and their parts");
    report(video().size() == 1 && video()[0].source == (away + "/interview.mp4").toStdString() &&
               edit->missingMedia().isEmpty(),
           "and every timeline follows");

    // ---- kept -----------------------------------------------------------------------------------------
    std::fprintf(stderr, "media page: kept\n");
    const QString shared = media->createBin(QStringLiteral("Everywhere"), {}, true);
    media->addToBin({away + "/interview.mp4"}, shared);
    const QVariantList bins = media->bins();
    const QStringList words = media->keywords();
    const QString elsewhere = home.path() + QStringLiteral("/Second");
    report(document->createProject(elsewhere, QStringLiteral("Second")), "another project is made");
    hands.wait(100);
    media->openBinById(shared);
    report(names() == QStringList{QStringLiteral("interview.mp4")} && media->keywords().isEmpty(),
           "a shared bin is in it too, and nothing else is");
    report(document->openProject(project), "the first is opened again");
    hands.wait(200);
    const auto plain = [](QVariantList all) {
        for (QVariant& b : all) {
            QVariantMap m = b.toMap();
            m.remove("current");
            b = m;
        }
        return all;
    };
    report(plain(media->bins()) == plain(bins) && media->keywords() == words, "with every bin and keyword it had");
    // Written meanwhile by another copy of the program, which rating a clip here must not undo.
    QFile others(QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) +
                 QStringLiteral("/shared-bins.json"));
    const bool opened = others.open(QIODevice::ReadWrite);
    const QByteArray theirs = others.readAll() + "\n\n";
    others.write("\n\n");
    others.close();
    media->openBinById({});
    media->pick(0, QStringLiteral("only"));
    media->rate(2);
    media->pick(0, QStringLiteral("only"));
    media->rate(4);
    hands.wait(500);
    report(opened && others.open(QIODevice::ReadOnly) && others.readAll() == theirs,
           "rating a clip leaves the shared bins' file alone");
    others.close();
    {
        const QString file = project + "/Media.json";
        QFile f(file);
        report(f.open(QIODevice::ReadWrite) && f.resize(f.size() / 2), "half of its file is lost");
        f.close();
        const QByteArray before = sum_of(file);
        document->openProject(elsewhere);
        document->openProject(project);
        hands.wait(100);
        notices.clear();
        media->createBin(QStringLiteral("Over it"));
        report(sum_of(file) == before && !notices.isEmpty(), "what is left is not written over, and it says why");
        QFile::remove(file);
    }
    {
        // As the build before this one kept them.
        const std::filesystem::path dir{elsewhere.toStdString()};
        document->openProject(project);
        QFile::remove(elsewhere + "/Media.json");
        auto manifest = ldoc::load_manifest(dir);
        if (manifest) {
            ldoc::Bin old;
            old.id = ldoc::Id::generate();
            old.name = "From before";
            old.items = {(home.path() + "/three.mp4").toStdString(), "/gone/Elsewhere/Clips/x.mp4"};
            manifest->bins = {old};
            static_cast<void>(ldoc::save_manifest(dir, *manifest));
        }
        document->openProject(elsewhere);
        hands.wait(100);
        report(std::ranges::any_of(media->bins(), [](const QVariant& b) {
                   return b.toMap().value("name").toString() == QLatin1String("From before") && b.toMap().value("items").toInt() == 2; }),
               "a project's bins from an older build are still there");
    }

    std::fprintf(stderr, "media page: %d checks, %d failed\n", checks, failures);
    return failures;
}

} // namespace munkicast::ui
