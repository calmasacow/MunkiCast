// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Profiles, worked from their menu on two scene collections made for it, and the Panels menu of a
// page that has no panels.

#include "checkhands.hpp"
#include "document.hpp"
#include "edit.hpp"
#include "editcheck.hpp"
#include "workspace.hpp"

#include <QFile>
#include <QQmlEngine>
#include <QTemporaryDir>

#include <ldoc/project.hpp>

#include <cstdio>

namespace munkicast::ui {

int check_profiles(QQmlEngine& engine, QQuickWindow& window, const QString& shots) {
    int failures = 0, checks = 0;
    const auto report = [&](bool good, const char* what) {
        ++checks;
        failures += good ? 0 : 1;
        std::fprintf(stderr, "  %s %s\n", good ? "ok  " : "FAIL", what);
        return good;
    };
    auto* found = engine.singletonInstance<Document*>("MunkiCast", "Document");
    auto* workspace = engine.singletonInstance<Workspace*>("MunkiCast", "Workspace");
    auto* edit = engine.singletonInstance<Edit*>("MunkiCast", "Edit");
    if (!found || !workspace || !edit)
        return 1;
    Document& document = *found;
    Hands hands(window, *edit);
    const auto grab = [&](const char* name) {
        if (!shots.isEmpty())
            window.grabWindow().save(shots + "/" + QLatin1String(name) + ".png");
    };
    const auto heading = [&](const char* title) -> QQuickItem* {
        for (auto* item : hands.all(QStringLiteral("mainMenuHeading")))
            if (item->property("text").toString().remove('&') == QLatin1String(title))
                return item;
        return nullptr;
    };
    /// Open the Profile menu and click a row, which `text` picks when there are several.
    const auto choose = [&](const char* name, const QString& text = {}) {
        hands.click(heading("Profile"));
        hands.until([&] { return !hands.all(QStringLiteral("menuProfileNew")).isEmpty(); });
        hands.wait(100);
        for (auto* row : hands.all(QLatin1String(name)))
            if (text.isEmpty() || row->property("text").toString() == text) {
                const bool good = row->isEnabled() && hands.click(row);
                hands.wait(150);
                return good;
            }
        return false;
    };
    const auto& project = [&]() -> const ldoc::Project& { return document.projectForBindings(); };
    const auto str = [](const ldoc::Id& id) { return QString::fromStdString(id.to_string()); };
    const auto rate = [&] { return project().encodes.empty() ? 0 : project().encodes.front().encoder.bitrate_kbps; };
    const auto stream = [&]() -> const ldoc::Output* {
        for (const auto& o : project().outputs)
            if (o.destination.kind != ldoc::DestinationKind::File &&
                o.destination.kind != ldoc::DestinationKind::Replay)
                return &o;
        return nullptr;
    };
    const auto of_kind = [&](ldoc::DestinationKind kind) -> const ldoc::Output* {
        for (const auto& o : project().outputs)
            if (o.destination.kind == kind)
                return &o;
        return nullptr;
    };

    // ---- the Panels menu --------------------------------------------------------------------
    workspace->showWorkspace(QStringLiteral("Build"));
    hands.wait(200);
    report(heading("Panels") && heading("Panels")->isEnabled(), "Build has a Panels menu");
    workspace->showWorkspace(QStringLiteral("Encode"));
    hands.wait(200);
    auto* panels = window.findChild<QObject*>(QStringLiteral("menuPanels"));
    hands.click(heading("Panels"));
    hands.wait(150);
    report(panels && heading("Panels") && !heading("Panels")->isEnabled() &&
               !panels->property("visible").toBool(),
           "on Encoder Flow it is disabled, and a click opens nothing");
    grab("profiles-panels-disabled");

    // ---- two collections --------------------------------------------------------------------
    QTemporaryDir home;
    const QString here = home.path() + "/First", elsewhere = home.path() + "/Second";
    report(document.createProject(here, QStringLiteral("First")) &&
               document.createCollection(QStringLiteral("Show A")),
           "a project with a scene collection is made");
    const QString a = document.projectDirectory();
    hands.wait(150);
    document.addCanvas(QStringLiteral("Vertical"), true); // With an encoder of its own.
    const auto vertical = project().canvases.back().id;
    const auto second = project().encodes.back().id;
    document.setEncodeBitrate(str(project().encodes.front().id), 3000);
    document.createCollection(QStringLiteral("Show B"));
    const QString b = document.projectDirectory();
    hands.wait(150);
    document.setEncodeBitrate(str(project().encodes.front().id), 2000);
    document.openCollection(a);
    report(document.profile().isEmpty() && rate() == 3000 && project().canvases.size() == 2,
           "without a profile each keeps its own encoders");

    // ---- making one -------------------------------------------------------------------------
    report(choose("menuProfileNew") && hands.one(QStringLiteral("profileDialog")),
           "Profile > New asks for a name");
    hands.type(QStringLiteral("Twitch"));
    grab("profiles-new");
    hands.key(Qt::Key_Return);
    hands.wait(100);
    report(document.profileName() == "Twitch" && rate() == 3000 && project().encodes.size() == 2 &&
               !hands.one(QStringLiteral("profileDialog")),
           "the first one starts with the encoders there are");
    report(!document.createProfile(QStringLiteral("twitch"), false) && document.profiles().size() == 1,
           "and a second of the same name is refused");
    document.setEncodeBitrate(str(project().encodes.front().id), 4321);
    // Windows starts with a recorder and no stream.
    if (!stream())
        document.addOutput(QStringLiteral("Main"));
    const auto destination = str(stream()->id);
    document.setOutputService(destination, QStringLiteral("twitch"));
    document.setOutputDestination(destination, QStringLiteral("rtmp"), QStringLiteral("rtmp://one.example/app"));
    document.setOutputCredentialRef(destination, QStringLiteral("check-key-one"));

    choose("menuProfileNew");
    hands.type(QStringLiteral("YouTube"));
    hands.click(QStringLiteral("profileAccept"));
    hands.wait(150);
    report(document.profileName() == "YouTube" && document.projectDirectory() == a &&
               rate() != 4321 && project().encodes.size() == 1 && project().audio_encodes.size() == 1 &&
               of_kind(ldoc::DestinationKind::File) && of_kind(ldoc::DestinationKind::Replay),
           "a new one starts with default encoders, a recorder and a replay buffer");
    bool keyless = true;
    for (const auto& o : project().outputs)
        keyless = keyless && o.destination.credential_ref.empty();
    report(keyless, "and no stream key");
    document.setEncodeBitrate(str(project().encodes.front().id), 7777);
#ifdef _WIN32
    // Left blank there, which means the folder the collection is in.
    if (const auto* recorder = of_kind(ldoc::DestinationKind::File))
        document.setOutputDestination(str(recorder->id), QStringLiteral("file"), a + "/Recordings");
#endif
    report(of_kind(ldoc::DestinationKind::File) &&
               QString::fromStdString(of_kind(ldoc::DestinationKind::File)->destination.url).startsWith(a),
           "it records beside the collection");

    // ---- following the collections -----------------------------------------------------------
    report(document.openCollection(b) && rate() == 7777, "a profile is used in every collection");
    report(of_kind(ldoc::DestinationKind::File) &&
               QString::fromStdString(of_kind(ldoc::DestinationKind::File)->destination.url).startsWith(b),
           "and records beside the one that is open");

    report(choose("menuProfile", QStringLiteral("Twitch")) && document.profileName() == "Twitch",
           "a click on another in the menu switches to it");
    report(document.projectDirectory() == a, "it opens the collection it was last used with");
    const auto out = stream() ? *stream() : ldoc::Output{};
    report(rate() == 4321 && out.destination.url == "rtmp://one.example/app" &&
               out.destination.credential_ref == "check-key-one" && out.destination.service == "twitch",
           "and brings its encoders, destination and stream key");
    report(!document.canUndo(), "undo does not go back into the other profile");
    hands.click(heading("Profile"));
    hands.wait(200);
    grab("profiles-menu");
    hands.key(Qt::Key_Escape);

    // An encoder of a canvas the other collection does not have.
    document.openCollection(b);
    report(project().encode(second) && project().encode(second)->canvas.is_nil(),
           "an encoder of a canvas a collection lacks is there unconnected");
    document.setEncodeBitrate(str(project().encodes.front().id), 4400);
    document.save();
    document.openCollection(a);
    report(project().encode(second) && project().encode(second)->canvas == vertical && rate() == 4400,
           "and connected again where the canvas is");
    document.openCollection(b);
    report(choose("menuProfile", QStringLiteral("YouTube")) && document.projectDirectory() == b &&
               rate() == 7777,
           "back in the first, with what was changed there");

    // ---- live, and restarting ---------------------------------------------------------------
    document.setLive(true);
    const auto twitch = [&] {
        for (const auto& entry : document.profiles())
            if (entry.toMap()["name"] == "Twitch")
                return entry.toMap()["id"].toString();
        return QString{};
    }();
    report(!document.switchProfile(twitch) && document.profileName() == "YouTube" && rate() == 7777,
           "no switching while recording or streaming");
    document.setLive(false);
    document.save();
    {
        Document again;
        report(again.profileName() == "YouTube" && again.profiles().size() == 2 &&
                   again.projectForBindings().encodes.front().encoder.bitrate_kbps == 7777,
               "the profiles and the one in use are there after a restart");
    }

#ifndef _WIN32
    // ---- the keyring, or something that stands in for it -------------------------------------
    {
        QFile tool(home.path() + "/secret-tool");
        static_cast<void>(tool.open(QIODevice::WriteOnly) && tool.write("#!/bin/sh\ncat > /dev/null\n"));
        tool.close();
        tool.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const auto path = qgetenv("PATH");
        qputenv("PATH", home.path().toUtf8() + ":" + path);
        document.switchProfile(twitch);
        document.createProfile(QStringLiteral("Copy"), true);
        const auto key = [&] { return stream()->destination.credential_ref; };
        report(key() == "check-key-one", "a copy starts with the same stream key");
        bool saved = false;
        const auto wire = QObject::connect(&document, &Document::outputKeySaveFinished, &window,
                                           [&](const QString&, bool good) { saved = good; });
        document.saveOutputKey(str(stream()->id), QStringLiteral("check"));
        hands.until([&] { return saved; });
        QObject::disconnect(wire);
        qputenv("PATH", path);
        const auto fresh = key();
        document.switchProfile(twitch);
        report(saved && fresh != "check-key-one" && !fresh.empty() && key() == "check-key-one",
               "and a new key in the copy leaves the original's alone");
        for (const auto& entry : document.profiles())
            if (entry.toMap()["name"] == "Copy")
                document.switchProfile(entry.toMap()["id"].toString());
    }
    document.removeProfile();
#endif

    // ---- projects ---------------------------------------------------------------------------
    document.switchProfile(twitch);
    report(document.createProject(elsewhere, QStringLiteral("Second")) &&
               document.createCollection(QStringLiteral("Show C")) && document.profileName() == "Twitch",
           "a new project starts with the profile in use");
    const QString c = document.projectDirectory();
    for (const auto& entry : document.profiles())
        if (entry.toMap()["name"] == "YouTube")
            document.switchProfile(entry.toMap()["id"].toString());
    report(document.profileName() == "YouTube" && document.projectDirectory() == c && rate() == 7777,
           "a profile not used in this project yet stays with the open collection");
    report(document.openProject(here) && document.profileName() == "Twitch" && rate() == 4400,
           "opening the first project brings back its own profile");
    report(document.openProject(elsewhere) && document.profileName() == "YouTube" &&
               document.projectDirectory() == c && rate() == 7777,
           "and the second its");
    const std::filesystem::path dir{elsewhere.toStdString()};
    if (auto manifest = ldoc::load_manifest(dir)) {
        manifest->open_profile.clear();
        static_cast<void>(ldoc::save_manifest(dir, *manifest));
    }
    document.openProject(here);
    report(document.openProject(elsewhere) && document.profile().isEmpty(),
           "a project that names no profile uses none");
    document.openProject(here);

    // ---- removing, and none -----------------------------------------------------------------
    report(choose("menuProfileRename"), "Profile > Rename");
    hands.key(Qt::Key_A, kCtrl);
    hands.type(QStringLiteral("Kick"));
    hands.key(Qt::Key_Return);
    report(document.profileName() == "Kick", "gives the one in use another name");
    choose("menuProfileRemove");
    grab("profiles-remove");
    report(document.profiles().size() == 2 && hands.one(QStringLiteral("profileDialog")),
           "Remove asks first");
    hands.key(Qt::Key_Escape);
    report(document.profiles().size() == 2 && !hands.one(QStringLiteral("profileDialog")),
           "Escape keeps it");
    choose("menuProfileRemove");
    hands.click(QStringLiteral("profileAccept"));
    hands.wait(100);
    report(document.profiles().size() == 1 && document.profileName() == "YouTube" && rate() == 7777,
           "removing it turns to the one that is left");
    report(choose("menuProfileNone") && document.profile().isEmpty(), "None is a choice");
    document.openCollection(a);
    const int own_a = rate();
    document.openCollection(b);
    report(own_a == 3000 && rate() == 2000, "and gives each collection its own encoders back");

    std::fprintf(stderr, "profiles: %d checks, %d failed\n", checks, failures);
    return failures;
}

} // namespace munkicast::ui
