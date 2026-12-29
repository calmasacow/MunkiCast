// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// `--check --check-menus`: what the menu bar at the top of a Mac's screen holds, read from AppKit
// and compared with the rows MainMenu.qml has. The offscreen platform has no such bar, so this is
// the one check that puts the window on the screen.

#include "pagecheck.hpp"

#include "document.hpp"
#include "workspace.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJSValue>
#include <QQmlListReference>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QThread>

#include <cstdio>

#import <AppKit/AppKit.h>

namespace munkicast::ui {
namespace {

/// Every line as text: its depth, "---" or its title, then its tick and whether it is off.
QString line(int depth, const QString& title, bool ticked, bool enabled) {
    return QString(depth * 2, QLatin1Char(' ')) + title +
           (ticked ? QStringLiteral(" [on]") : QString{}) +
           (enabled ? QString{} : QStringLiteral(" [off]"));
}

QString plain(QString title) { return title.remove(QLatin1Char('&')); }

/// What `menu` should show, from each row's own `shown`: no line at an end or next to another.
void expected(QObject* menu, int depth, bool enabled, QStringList& out) {
    QObjectList rows;
    if (const auto all = menu->property("rows").value<QJSValue>(); all.isArray()) {
        for (quint32 i = 0; i < all.property(QStringLiteral("length")).toUInt(); ++i)
            rows << all.property(i).toQObject();
    } else {
        for (int i = 0; i < menu->property("count").toInt(); ++i) {
            QQuickItem* item = nullptr;
            QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, i));
            rows << item;
        }
    }
    const auto first = out.size();
    bool rule = false;
    for (QObject* row : rows) {
        if (!row || !row->property("shown").toBool())
            continue;
        const QVariant text = row->property("text");
        // These three are in the menu named after the application.
        const QString title = plain(text.toString());
        if (title == "Exit" || title == "Preferences…" || title == "About")
            continue;
        if (!text.isValid()) {
            rule = out.size() > first;
            continue;
        }
        if (rule)
            out << line(depth, QStringLiteral("---"), false, true);
        rule = false;
        auto* sub = row->property("subMenu").value<QObject*>();
        const bool on = enabled && (sub ? sub : row)->property("enabled").toBool();
        // Qt never greys a row with a submenu on a Mac, only everything in the submenu.
        out << line(depth, title, row->property("checked").toBool(), sub || on);
        if (sub)
            expected(sub, depth + 1, on, out);
    }
    if (out.size() == first)
        out << line(depth, QStringLiteral("None"), false, false);
}

/// Qt's own rows only: AppKit adds Dictation, Emoji and others to an Edit menu.
bool ours(NSMenuItem* item) {
    return !item.hidden && [NSStringFromClass(item.class) isEqualToString:@"QCocoaNSMenuItem"];
}

/// What AppKit does as a menu opens: ask Qt about each row, which is when Qt hangs a submenu on the
/// row it belongs to, and then ask what is enabled.
void refresh(NSMenu* menu) {
    for (NSInteger i = 0; i < menu.numberOfItems; ++i)
        [menu.delegate menu:menu updateItem:[menu itemAtIndex:i] atIndex:i shouldCancel:NO];
    [menu update];
}

void actual(NSMenu* menu, int depth, QStringList& out) {
    refresh(menu);
    bool theirs = false;
    for (NSMenuItem* item in menu.itemArray) {
        if (!ours(item)) {
            theirs = theirs || (!item.hidden && !item.separatorItem);
            continue;
        }
        if (theirs)
            out << QStringLiteral("one of ours after the system's");
        out << (item.separatorItem
                    ? line(depth, QStringLiteral("---"), false, true)
                    : line(depth, QString::fromNSString(item.title),
                           item.state == NSControlStateValueOn, item.submenu || item.enabled));
        if (item.submenu)
            actual(item.submenu, depth + 1, out);
    }
}

/// The row at the end of `path`: a menu, any submenus, and the row's own name.
NSMenuItem* native_row(const QStringList& path) {
    NSMenu* menu = nil;
    for (NSMenuItem* item in NSApp.mainMenu.itemArray)
        if (!item.hidden && QString::fromNSString(item.submenu.title) == path.front())
            menu = item.submenu;
    NSMenuItem* row = nil;
    for (const QString& title : path.mid(1)) {
        refresh(menu);
        row = nil;
        for (NSMenuItem* item in menu.itemArray)
            if (ours(item) && QString::fromNSString(item.title) == title)
                row = item;
        menu = row.submenu;
    }
    return row;
}

/// Choose a row the way a click on it does.
bool choose(const QStringList& path) {
    NSMenuItem* row = native_row(path);
    if (!row || !row.enabled)
        return false;
    [row.menu performActionForItemAtIndex:[row.menu indexOfItem:row]];
    return true;
}

} // namespace

void check_native_menus(QQuickWindow* window, Workspace& workspace, Document& document,
                        const std::function<void(bool, const char*)>& report) {
    const auto settle = [] {
        QElapsedTimer timer;
        timer.start();
        // Turns as well, because one that opens a project can take all of the time.
        for (int turns = 0; turns < 10 || timer.elapsed() < 100; ++turns) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
    };
    settle();
    // Rows that come after the menus have been made.
    QTemporaryDir dir;
    report(document.createProject(dir.filePath("One"), "One") &&
               document.createProject(dir.filePath("Two"), "Two") &&
               document.createCollection("Second show"),
           "two projects and a second collection are made");
    document.addCanvas(QStringLiteral("Upright"), true);
    report(workspace.saveBrowserDock({}, "Notes", "https://example.invalid/"),
           "and a browser panel");
    settle();

    auto* bar = window->findChild<QObject*>(QStringLiteral("mainMenu"));
    const auto same = [&](const QString& page) {
        QStringList want;
        QStringList have;
        const QQmlListReference in_qml(bar, "menus");
        for (qsizetype i = 0; i < in_qml.count(); ++i) {
            want << plain(in_qml.at(i)->property("title").toString());
            expected(in_qml.at(i), 1, true, want);
        }
        NSArray<NSMenuItem*>* menus = NSApp.mainMenu.itemArray;
        for (NSUInteger i = 1; i < menus.count; ++i) // the first is the application's
            if (!menus[i].hidden) {
                have << QString::fromNSString(menus[i].submenu.title);
                actual(menus[i].submenu, 1, have);
            }
        if (want == have && want.size() > 20)
            return true;
        qsizetype at = 0;
        while (at < std::min(want.size(), have.size()) && want[at] == have[at])
            ++at;
        std::fprintf(stderr, "  %s: %lld rows for %lld; the first that differs is \"%s\" for \"%s\"\n",
                     qPrintable(page), static_cast<long long>(have.size()),
                     static_cast<long long>(want.size()), qPrintable(have.value(at)),
                     qPrintable(want.value(at)));
        return false;
    };
    // Twice round in order, and then from each page to each other one.
    const QStringList pages{"Build", "Edit", "Media", "Graphics", "Encode", "Live"};
    QStringList visits = pages + pages;
    for (const QString& from : pages)
        for (const QString& to : pages)
            if (from != to)
                visits << from << to;
    bool follows = true;
    for (const QString& page : visits) {
        workspace.showWorkspace(page);
        settle();
        follows = same(page) && follows;
    }
    report(follows, "the system's menus hold each page's rows, ticks and all, whatever page came before");
    int kept = 0;
    refresh(NSApp.mainMenu.itemArray.firstObject.submenu);
    for (NSMenuItem* item in NSApp.mainMenu.itemArray.firstObject.submenu.itemArray)
        kept += !item.hidden && item.enabled &&
                ([item.title hasPrefix:@"Preferences"] || [item.title hasPrefix:@"Settings"] ||
                 [item.title hasPrefix:@"Quit"] || [item.title hasPrefix:@"About"]);
    report(kept == 3, "and the application's own menu still has About, Preferences and Quit");

    workspace.showWorkspace(QStringLiteral("Live"));
    workspace.closePanel(QStringLiteral("broadcast-stats"));
    settle();
    report(choose({"View", "Stats"}) && (settle(), workspace.layoutHasPanel("broadcast-stats")),
           "a row only the show's pages have does what it says from there");
    report(same("Live"), "and the row for the panel it opened is ticked");
    document.addScene(QStringLiteral("One scene"));
    settle();
    document.addSourceNode(QStringLiteral("Copy me"));
    settle();
    const int sources = document.nodesModel()->rowCount();
    report(choose({"Edit", "Copy"}) && choose({"Edit", "Paste"}) &&
               (settle(), document.nodesModel()->rowCount() == sources + 1),
           "Copy and Paste, which the system knows by name, still do too");
    report(choose({"Panels", "Browser Panels", "Notes"}) && (settle(), same("Live")),
           "and a row in a submenu");
    report(choose({"File", "Show Recordings"}) &&
               (settle(), workspace.activeWorkspaceName() == QLatin1String("Media")) && same("Media"),
           "a row can change the page its own menu is showing");
    report(choose({"File", "Recent Projects", "One"}) &&
               (settle(), document.openProjectPath() == dir.filePath("One")) && same("Media"),
           "and one can open the project it names, which takes that row away");
    workspace.showWorkspace(QStringLiteral("Edit"));
    settle();
    const auto mixer = [&] { return workspace.layoutHasPanel(QStringLiteral("edit-audio")); };
    const auto ticked = [] {
        return native_row({"Panels", "Mixer"}).state == NSControlStateValueOn;
    };
    const bool open = mixer();
    report(ticked() == open && choose({"Panels", "Mixer"}) &&
               (settle(), mixer() != open && ticked() != open) && choose({"Panels", "Mixer"}) &&
               (settle(), mixer() == open && ticked() == open) && same("Edit"),
           "and a row in Panels closes and opens its panel, and its tick follows");
}

} // namespace munkicast::ui
