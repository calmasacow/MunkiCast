// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pagecheck.hpp"

#include "document.hpp"
#include "preferences.hpp"
#include "workspace.hpp"
#include "llayout/serialize.hpp"

#include <QDir>
#include <QFile>
#include <QImage>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>

#include <algorithm>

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

} // namespace munkicast::ui
