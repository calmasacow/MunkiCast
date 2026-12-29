// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pagecheck.hpp"

#include "document.hpp"
#include "preferences.hpp"
#include "preview.hpp"
#include "workspace.hpp"
#include "llayout/serialize.hpp"

#include <QDir>
#include <QFile>
#include <QImage>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>

#include <algorithm>
#include <tuple>

namespace munkicast::ui {
namespace {

QList<QQuickItem*> named(QQuickItem* from, const QString& name) {
    QList<QQuickItem*> found;
    QList<QQuickItem*> stack{from};
    while (!stack.isEmpty()) {
        QQuickItem* item = stack.takeFirst();
        if (item->objectName() == name)
            found.append(item);
        stack.append(item->childItems());
    }
    return found;
}

} // namespace

QQuickItem* preference_item(QQuickWindow* window, const char* name) {
    const auto found =
        window ? named(window->contentItem(), QLatin1String(name)) : QList<QQuickItem*>{};
    return found.isEmpty() ? nullptr : found.front();
}

void check_pages(QQuickWindow* window, Workspace& workspace, Document& document,
                 Preferences& preferences, const QString& shots, const std::function<void()>& settle,
                 const std::function<void(bool, const char*)>& report) {
    const int before = workspace.activeWorkspace();
    const auto headings = [&] {
        auto items = named(window->contentItem(), QStringLiteral("mainMenuHeading"));
        std::ranges::sort(items, {}, [](QQuickItem* i) { return i->mapToScene({}).x(); });
        QStringList out;
        for (QQuickItem* i : items)
            out << i->property("text").toString().remove(QLatin1Char('&'));
        return out;
    };
    const QStringList show{"Caching", "Profile", "Scene Collection"};
    const std::vector<std::pair<QString, QStringList>> pages{
        {"Build", show},
        {"Edit", {"Trim", "Timeline", "Clip", "Mark"}},
        {"Media", {"Media", "Clip"}},
        {"Graphics", {"Graphic", "Layer"}},
        {"Encode", {"Profile", "Scene Collection"}},
        {"Live", show},
    };
    bool ordered = true;
    bool own = true;
    bool listed = true;
    // Twice round, because a menu that has been off the bar has to come back.
    for (int round = 0; round < 2; ++round)
        for (const auto& [page, between] : pages) {
            workspace.showWorkspace(page);
            settle();
            const auto now = headings();
            const auto want = QStringList{"File", "Edit", "View", "Panels"} + between +
                              QStringList{"Tools", "Help"};
            if (now != want) {
                ordered = false;
                std::fprintf(stderr, "  %s has the menus %s\n", qPrintable(page),
                             qPrintable(now.join(", ")));
            }
            const QString prefix = page == "Media" ? "media-" : page == "Edit" ? "edit-" : "graphics-";
            if (page == "Media" || page == "Edit" || page == "Graphics")
                for (const QString& id : workspace.pagePanels())
                    own = own && (id.startsWith(prefix) || id == "export-queue") && id != "graphics-live";
            auto* menu = window->findChild<QObject*>(QStringLiteral("menuPanels"));
            int rows = 0;
            for (int i = 0; menu && i < menu->property("count").toInt(); ++i) {
                QQuickItem* item = nullptr;
                QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem*, item),
                                          Q_ARG(int, i));
                rows += item && item->objectName() == "menuPanel";
            }
            listed = listed && rows == workspace.pagePanels().size() &&
                     (page == "Encode") == workspace.pagePanels().isEmpty();
            if (round == 0 && !shots.isEmpty()) {
                QMetaObject::invokeMethod(menu, "open");
                settle();
                window->grabWindow().save(shots + "/menu-panels-" + page.toLower() + ".png");
                QMetaObject::invokeMethod(menu, "close");
                settle();
            }
        }
    report(ordered, "each page has its own menus between Panels and Tools, and gets them back");
    report(own, "Media, Edit and Graphics list only panels of their own");
    report(listed, "the Panels menu has a row for each of them, and none on Encoder Flow");

    workspace.showWorkspace(QStringLiteral("Edit"));
    settle();
    workspace.openPanel(QStringLiteral("audio-mixer"));
    report(!workspace.layoutHasPanel(QStringLiteral("audio-mixer")),
           "a panel of the show cannot be opened on the Edit page");
    workspace.openPanel(QStringLiteral("log"));
    settle();
    report(workspace.layoutHasPanel(QStringLiteral("log")) &&
               workspace.pagePanels().contains(QStringLiteral("log")),
           "the log can, and is listed while it is there");
    workspace.closePanel(QStringLiteral("log"));
    settle();
    report(!workspace.pagePanels().contains(QStringLiteral("log")), "and not once it is closed");

    // A layout from before pages had panels of their own, with one of the show's on Edit.
    {
        QTemporaryDir dir;
        const std::filesystem::path file = std::filesystem::path{dir.path().toStdString()} / "layout.toml";
        auto old = llayout::Workspaces::defaults();
        const llayout::Viewport view{{0, 0, 1600, 900}};
        for (std::size_t i = 0; i < old.size(); ++i) {
            if (old.items()[i].name != "Edit")
                continue;
            auto layout = old.items()[i].layout;
            static_cast<void>(layout.dock("audio-mixer", layout.node_of_panel("edit-timeline"),
                                          llayout::Zone::Center, view,
                                          llayout::Constraints::studio_defaults()));
            static_cast<void>(old.set_layout(i, layout));
            report(layout.has_panel("audio-mixer") && llayout::save(old, file).has_value(),
                   "a layout with a panel of the show on Edit is written");
        }
        Workspace again(file);
        again.showWorkspace(QStringLiteral("Edit"));
        report(!again.layoutHasPanel(QStringLiteral("audio-mixer")) &&
                   again.layoutHasPanel(QStringLiteral("edit-timeline")),
               "opening it takes that panel out and leaves the page's own");
        again.showWorkspace(QStringLiteral("Build"));
        report(again.layoutHasPanel(QStringLiteral("audio-mixer")), "and Build keeps its own");
    }

    // ---- Preferences ------------------------------------------------------------------------
    report(!preferences.set(QStringLiteral("nonsense"), 1) &&
               !preferences.set(QStringLiteral("stillSeconds"), -1) &&
               !preferences.set(QStringLiteral("recordingFolder"), QStringLiteral("not/a/full/path")) &&
               !preferences.set(QStringLiteral("canvasRate"), QStringLiteral("0/0")),
           "Preferences refuses a setting there is not and values that make no sense");
    report(preferences.set(QStringLiteral("canvasWidth"), 2561) &&
               preferences.values().value(QStringLiteral("canvasWidth")).toInt() == 2560 &&
               preferences.set(QStringLiteral("canvasHeight"), 1440) &&
               preferences.set(QStringLiteral("canvasRate"), QStringLiteral("30/1")) &&
               preferences.set(QStringLiteral("videoKbps"), 9000) &&
               preferences.set(QStringLiteral("encoder"), QStringLiteral("hevc/nvenc")),
           "and keeps the ones that do, at a size an encoder takes");
    const auto made = Document::studioProject("Check");
    const auto& encode = made.encodes.front().encoder;
    report(made.canvases.front().width == 2560 && made.canvases.front().height == 1440 &&
               made.canvases.front().fps == ldoc::Fps{30, 1} && encode.bitrate_kbps == 9000 &&
               encode.implementation == "nvenc" && encode.codec == "hevc" && encode.preset == "p5",
           "a new scene collection is made as Preferences says");
    for (const auto& [key, value] : std::initializer_list<std::pair<const char*, QVariant>>{
             {"canvasWidth", 1920}, {"canvasHeight", 1080}, {"canvasRate", "60/1"},
             {"videoKbps", 6000}, {"encoder", ""}})
        preferences.set(QLatin1String(key), value);
    const auto usual = Document::studioProject("Check");
    report(usual.canvases.front().width == 1920 &&
               usual.encodes.front().encoder.implementation == "x264" &&
               usual.encodes.front().encoder.preset == "medium",
           "and as before once they are put back");

    const QString id = document.projectForBindings().encodes.empty()
                           ? QString{}
                           : QString::fromStdString(document.projectForBindings().encodes.front().id.to_string());
    preferences.set(QStringLiteral("recordingName"), QStringLiteral("My/show {output}"));
    const QString first = document.recordingPathFor(id);
    const QString second = document.recordingPathFor(id);
    report(!first.isEmpty() && first != second && QFileInfo(first).fileName().startsWith("My-show "),
           "a recording name of the operator's own is safe and never handed out twice");
    preferences.set(QStringLiteral("recordingName"), QString{});

    auto* menu = window->findChild<QObject*>(QStringLiteral("menuPreferences"));
    auto* dialog = window->findChild<QQuickWindow*>(QStringLiteral("preferencesDialog"));
    if (menu)
        QMetaObject::invokeMethod(menu, "triggered");
    settle();
    report(dialog && dialog->isVisible(), "Edit > Preferences opens");
    if (!dialog)
        return;
    bool turned = true;
    for (const char* category : {"general", "interface", "media", "editing", "graphics", "output",
                                 "audio", "performance", "connections", "shortcuts"}) {
        QMetaObject::invokeMethod(dialog, "turnTo", Q_ARG(QVariant, QLatin1String(category)));
        settle();
        auto* page = preference_item(dialog, "preferencesPage");
        const auto* item = page ? page->property("item").value<QQuickItem*>() : nullptr;
        const bool shown = item && item->height() > 20 && item->width() > 300;
        turned = turned && shown;
        if (!shown)
            std::fprintf(stderr, "  %s shows nothing\n", category);
        if (!shots.isEmpty())
            dialog->grabWindow().save(shots + "/preferences-" + QLatin1String(category) + ".png");
    }
    report(turned, "and every category shows its settings");
    QMetaObject::invokeMethod(dialog, "turnTo", Q_ARG(QVariant, QStringLiteral("general")));
    settle();
    if (auto* check = preference_item(dialog, "preference-reopenProject"))
        QMetaObject::invokeMethod(check, "toggled");
    report(!preference("reopenProject").toBool(), "a checkbox there changes its setting at once");
    preferences.set(QStringLiteral("reopenProject"), true);
    dialog->close();
    window->requestActivate();
    workspace.selectWorkspace(before);
    settle();
}

void check_new_canvas(QQuickWindow* window, Workspace& workspace, Document& document,
                      const QString& shots, const std::function<void(int)>& pump,
                      const std::function<void(bool, const char*)>& report) {
    const auto send = [&](const char* name, const char* signal, const QString& value = {}) {
        for (auto* item : named(window->contentItem(), QLatin1String(name)))
            if (item->isVisible()) {
                if (value.isNull())
                    QMetaObject::invokeMethod(item, signal);
                else if (std::string_view{signal} == "typed")
                    QMetaObject::invokeMethod(item, "committed", Q_ARG(double, value.toDouble()));
                else
                    QMetaObject::invokeMethod(item, signal, Q_ARG(QString, value));
                pump(50);
                return true;
            }
        return false;
    };
    const int before = workspace.activeWorkspace();
    workspace.showWorkspace(QStringLiteral("Build"));
    const bool was_open = workspace.layoutHasPanel(QStringLiteral("canvas"));
    const auto show_canvases = [&] {
        workspace.openPanel(QStringLiteral("canvas"));
        workspace.activate(QStringLiteral("canvas"));
        pump(100);
    };
    show_canvases();
    const auto& p = document.projectForBindings();
    const auto canvases = p.canvases.size(), encodes = p.encodes.size(), outputs = p.outputs.size();

    report(send("addCanvas", "clicked") && send("newCanvasVertical", "toggled") &&
               send("newCanvasSize", "committed", QStringLiteral("2560 x 1440 QHD")) &&
               send("newCanvasRate", "committed", QStringLiteral("29.97")) &&
               p.canvases.size() == canvases,
           "New Canvas asks for a size, vertical or not, and a rate before making anything");
    if (!shots.isEmpty())
        window->grabWindow().save(shots + "/new-canvas.png");
    report(send("newCanvasAccept", "clicked") && p.canvases.size() == canvases + 1 &&
               p.canvases.back().width == 1440 && p.canvases.back().height == 2560 &&
               p.canvases.back().fps == ldoc::Fps::ntsc(30) && p.encodes.size() == encodes &&
               p.outputs.size() == outputs,
           "and makes that canvas alone, with nothing connected to it");

    show_canvases(); // The new canvas's own picture came to the front.
    send("addCanvas", "clicked");
    send("newCanvasRate", "committed", QStringLiteral("Custom"));
    send("newCanvasCustomRate", "typed", QStringLiteral("47.5"));
    send("newCanvasConnected", "toggled");
    if (!shots.isEmpty())
        window->grabWindow().save(shots + "/new-canvas-custom.png");
    report(send("newCanvasAccept", "clicked") && p.canvases.size() == canvases + 2 &&
               p.canvases.back().fps == ldoc::Fps{95, 2} && p.encodes.size() == encodes + 1 &&
               p.outputs.size() == outputs + 1 && p.encodes.back().canvas == p.canvases.back().id &&
               p.outputs.back().encode == p.encodes.back().id,
           "a rate of one's own is kept exactly, and the box adds an encoder and destination");
    document.undo();
    document.undo();
    report(p.canvases.size() == canvases && p.encodes.size() == encodes &&
               p.outputs.size() == outputs,
           "each of them one step to undo");
    if (!was_open)
        workspace.closePanel(QStringLiteral("canvas"));
    workspace.activate(QStringLiteral("program"));
    workspace.selectWorkspace(before);
    pump(50);
}

void check_recorders(QQuickWindow* window, Workspace& workspace, Document& document,
                     Preview& preview, const QString& shots, const std::function<void(int)>& pump,
                     const std::function<void(bool, const char*)>& report) {
    const int before = workspace.activeWorkspace();
    const auto press = [&](const char* name) {
        const auto found = named(window->contentItem(), QLatin1String(name));
        const auto shown = std::ranges::find_if(found, &QQuickItem::isVisible);
        if (shown == found.end())
            return false;
        QMetaObject::invokeMethod(*shown, "clicked");
        pump(50);
        return true;
    };
    const auto recorders = [&] {
        return std::ranges::count_if(document.projectForBindings().outputs, [](const auto& o) {
            return o.destination.kind == ldoc::DestinationKind::File;
        });
    };
    workspace.openEncode({});
    pump(100);
    // Autosave counts its saves in the project, which is not something to undo.
    const auto content = [&] {
        auto p = document.projectForBindings();
        p.generation = 0;
        return p;
    };
    const auto arranged = content();
    document.addCanvas(QStringLiteral("Check Vertical"), true);
    pump(50);
    const auto first = std::ranges::find_if(document.projectForBindings().outputs, [](const auto& o) {
        return o.destination.kind == ldoc::DestinationKind::File;
    });
    const QString first_id = first == document.projectForBindings().outputs.end()
                                 ? QString{}
                                 : QString::fromStdString(first->id.to_string());
    report(recorders() == 1 && !document.canRemoveOutput(first_id),
           "Encoder Flow has one recorder, which stays");
    report(press("addRecorder") && recorders() == 2, "New Recorder adds another");
    const auto added = document.projectForBindings().outputs.back();
    const QString added_id = QString::fromStdString(added.id.to_string());
    const auto is_armed = [&](const QString& id) {
        return document.outputEncoderSettings(id)["enabled"].toBool();
    };
    report(added.encode.is_nil() && !added.audio_encode && !is_armed(added_id) && is_armed(first_id),
           "connected to nothing and not armed, and the first stays armed");
    report(document.canRemoveOutput(added_id) && document.canRemoveOutput(first_id),
           "and with two of them either can go");
    const auto outputs = document.projectForBindings().outputs.size();
    const auto encodes = document.projectForBindings().encodes.size();
    report(press("addEncoder") && press("addAudioEncoder") && press("addDestination") &&
               document.projectForBindings().encodes.size() == encodes + 1 &&
               document.projectForBindings().outputs.size() == outputs + 1 &&
               document.projectForBindings().encodes.back().canvas.is_nil() &&
               document.projectForBindings().audio_encodes.back().bus.is_nil() &&
               document.projectForBindings().outputs.back().encode.is_nil() &&
               !document.projectForBindings().outputs.back().audio_encode,
           "a new encoder, audio encoder or destination is one card, connected to nothing");
    const auto cards = named(window->contentItem(),
                             QStringLiteral("outputNode_") +
                                 QString::fromStdString(
                                     document.projectForBindings().outputs.back().id.to_string()));
    const auto* graph = cards.isEmpty() ? nullptr : cards.front()->parentItem();
    report(graph && cards.front()->y() >= 0 &&
               cards.front()->y() + cards.front()->height() <= graph->height(),
           "and the page moves to show the card that was just added");
    if (!shots.isEmpty())
        window->grabWindow().save(shots + "/encoder-flow-new-nodes.png");
    for (int i = 0; i < 3; ++i)
        document.undo();
    // By hand from here, as somebody would: the vertical canvas's own encoder, and the sound.
    const auto& wired = document.projectForBindings();
    report(document.connectGraphPorts(QStringLiteral("encode"),
                                      QString::fromStdString(wired.encodes.back().id.to_string()),
                                      QStringLiteral("output"), added_id, QStringLiteral("video")) &&
               document.connectGraphPorts(
                   QStringLiteral("audio-encode"),
                   QString::fromStdString(wired.audio_encodes.front().id.to_string()),
                   QStringLiteral("output"), added_id, QStringLiteral("audio")),
           "it can be wired up");
    report(document.recordingTargets().size() == 1, "and Record leaves it alone until it is armed");
    pump(50);
    for (auto* card : named(window->contentItem(), QStringLiteral("outputNode_") + added_id))
        for (auto* arm : named(card, QStringLiteral("encodeArmingSwitch")))
            if (arm->isVisible())
                QMetaObject::invokeMethod(arm, "toggled");
    pump(50);
    report(is_armed(added_id) && document.recordingTargets().size() == 2,
           "its switch arms it, and then Record starts both");
    if (!shots.isEmpty())
        window->grabWindow().save(shots + "/encoder-flow-recorders.png");

    // Small, and on the processor, so that it is the same on every computer.
    QTemporaryDir folder;
    std::vector<ldoc::Id> ids;
    for (auto o : document.projectForBindings().outputs) {
        if (o.destination.kind != ldoc::DestinationKind::File)
            continue;
        ids.push_back(o.id);
        auto e = *document.projectForBindings().encode(o.encode);
        e.encoder.codec = "h264";
#ifdef _WIN32
        e.encoder.implementation = "mediafoundation";
        e.encoder.preset.clear();
#else
        e.encoder.implementation = "x264";
        e.encoder.preset = "ultrafast";
#endif
        e.encoder.rate_control = "cbr";
        e.encoder.extra.clear();
        e.rescale.reset();
        auto canvas = *document.projectForBindings().canvas(e.canvas);
        std::tie(canvas.width, canvas.height) =
            canvas.height > canvas.width ? std::pair{180, 320} : std::pair{320, 180};
        o.destination.url = folder.path().toStdString();
        document.runCommand(ldoc::SetCanvas{canvas});
        document.runCommand(ldoc::SetEncode{e});
        document.runCommand(ldoc::SetOutput{o});
    }
    pump(300);
    const auto settled = [&] {
        for (int i = 0; i < 50 && preview.outputPending(); ++i)
            pump(100);
    };
    report(press("recordButton"), "Record is there to be pressed");
    settled();
    pump(900);
    const auto counted = [&](const ldoc::Id& id) {
        return preview.outputStatsFor(QString::fromStdString(id.to_string()))
                   .value(QStringLiteral("frames"))
                   .toULongLong() > 5;
    };
    report(preview.recording() && std::ranges::all_of(ids, counted),
           "Record starts every armed recorder, and each row has figures of its own");
    press("recordButton");
    settled();
    const auto files = QDir(folder.path()).entryInfoList(QDir::Files);
    report(!preview.recording() && files.size() == 2 &&
               std::ranges::all_of(files, [](const auto& f) { return f.size() > 2000; }),
           "and Stop closes a file for each");

    document.setOutputEnabled(first_id, false);
    pump(50);
    press("recordButton");
    settled();
    pump(500);
    report(preview.recording() && preview.outputStatsFor(first_id).isEmpty() &&
               !preview.outputStatsFor(added_id).isEmpty(),
           "with one disarmed only the other records");
    press("recordButton");
    settled();
    document.setOutputEnabled(added_id, false);
    pump(50);
    const auto button = named(window->contentItem(), QStringLiteral("recordButton"));
    report(!button.isEmpty() && !button.front()->isEnabled(), "and with none armed Record is off");

    // ---- an encoder this computer has not got -----------------------------------------------
    for (int i = 0; i < 200 && !document.encodersKnown(); ++i)
        pump(50);
    auto elsewhere = document.projectForBindings().encodes.front();
    // Nothing FFmpeg has goes by this name, as a card of another make would not be here.
    elsewhere.encoder.codec = "hevc";
    elsewhere.encoder.implementation = "elsewhere";
    document.runCommand(ldoc::SetEncode{elsewhere});
    const QString id = QString::fromStdString(elsewhere.id.to_string());
    for (auto* view : named(window->contentItem(), QStringLiteral("encodeView"))) {
        view->setProperty("selectedKind", QStringLiteral("encode"));
        view->setProperty("selectedId", id);
    }
    pump(100);
    const auto told = [&] {
        return std::ranges::any_of(document.problems(), [](const QString& p) {
            return p.contains(QStringLiteral("this computer does not have"));
        });
    };
    report(document.encodersKnown() && told(),
           "a project whose encoder is not on this computer is a problem that says so");
    if (!shots.isEmpty())
        window->grabWindow().save(shots + "/encoder-missing.png");
    report(press("encoderInstead") && !told() &&
               !document.encoderFor(document.encodeSettings(id)["codec"].toString(),
                                    document.encodeSettings(id)["implementation"].toString())
                    .isEmpty(),
           "and the button beside it changes to one that is");
    pump(50);
    if (!shots.isEmpty())
        window->grabWindow().save(shots + "/encoder-list.png");

    // The page arranges itself the first time it is opened, which stays.
    for (int i = 0; i < 60 && content() != arranged; ++i)
        document.undo();
    report(content() == arranged, "all of which can be undone");
    workspace.selectWorkspace(before);
    pump(100);
}
} // namespace munkicast::ui
