// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What a profile, a project and a scene collection each keep, worked from the Profile menu, the
// question for a project, and the Panels menu of a page that has no panels.

#include "checkhands.hpp"
#include "document.hpp"
#include "edit.hpp"
#include "editcheck.hpp"
#include "workspace.hpp"
#ifdef _WIN32
#include "credentials_win32.hpp"
#endif

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlEngine>
#include <QTemporaryDir>

#include <ldoc/command.hpp>
#include <ldoc/project.hpp>
#include <ldoc/project_io.hpp>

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
    /// Open a menu and click a row, which `text` picks when there are several.
    const auto choose = [&](const char* name, const QString& text = {}) {
        const bool profiles = QLatin1String(name).startsWith(QLatin1String("menuProfile"));
        hands.click(heading(profiles ? "Profile" : "Scene Collection"));
        hands.until([&] {
            return !hands.all(QLatin1String(profiles ? "menuProfileNew" : "menuCollectionNew")).isEmpty();
        });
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

    // ---- a project is asked for -------------------------------------------------------------
    QTemporaryDir home;
    const QString here = home.path() + "/First", elsewhere = home.path() + "/Second",
                  older = home.path() + "/Older";
    // Collections as the builds before made them, with encoders and destinations of their own.
    const auto old_one = [&](const QString& dir, const char* name, int kbps, const char* key) {
        auto old = project();
        old.id = ldoc::Id::generate();
        old.name = name;
        old.encodes.front().encoder.bitrate_kbps = kbps;
        old.outputs.clear();
        ldoc::Output o;
        o.id = ldoc::Id::generate();
        o.name = "Main";
        o.encode = old.encodes.front().id;
        o.destination.url = "rtmp://old.example/app";
        o.destination.credential_ref = key;
        o.enabled = true;
        old.outputs.push_back(o);
        const auto path = dir + "/" + QLatin1String(name) + ".munkicast";
        QDir().mkpath(dir);
        return ldoc::create_project(old, std::filesystem::path(path.toStdString())) ? path : QString{};
    };
    const QString loose = old_one(home.path(), "Loose", 5100, "check-key-loose");
    const QString spare = old_one(home.path(), "Spare", 5300, "check-key-spare");
    document.requireProject(true);
    hands.wait(100);
    report(hands.one(QStringLiteral("noProjectDialog")) && !hands.one(QStringLiteral("noProjectCancel")),
           "without a project the window asks for one, with no way round it");
    grab("project-required");
    hands.key(Qt::Key_Escape);
    report(hands.one(QStringLiteral("noProjectDialog")), "Escape does not close it");
    hands.click(QStringLiteral("noProjectNew"));
    report(!hands.one(QStringLiteral("noProjectDialog")) && hands.one(QStringLiteral("projectDialog")),
           "New Project goes on to the project's dialog");
    hands.key(Qt::Key_Escape);
    report(hands.one(QStringLiteral("noProjectDialog")) && !hands.one(QStringLiteral("projectDialog")),
           "and leaving that comes back to it");
    report(document.createProject(here, QStringLiteral("First")) && !document.projectDirectory().isEmpty() &&
               document.collections().size() == 1 && project().canvases.size() == 1,
           "a new project has a scene collection to begin with");
    hands.wait(100);
    report(!hands.one(QStringLiteral("noProjectDialog")), "and the question is gone");
    report(document.profiles().size() == 1 && document.profileName() == "Default",
           "there is a profile from the start");

    // ---- what a project keeps ---------------------------------------------------------------
    document.initializeEncodeGraph();
    report(of_kind(ldoc::DestinationKind::File) && document.recordingDirectory() == here + "/Recordings",
           "it records into the project's Recordings");
    // Said outright, as an older project has it, so that a new one has something to follow.
    document.setRecordingDirectory(str(of_kind(ldoc::DestinationKind::File)->id), here + "/Recordings");
    document.renameCollection(QStringLiteral("Show A"));
    const QString a = document.projectDirectory();
    const auto main_encoder = project().encodes.front().id;
    document.addCanvas(QStringLiteral("Vertical"), true); // With an encoder of its own.
    const auto vertical = project().canvases.back().id;
    const auto second = project().encodes.back().id;
    document.setEncodeBitrate(str(main_encoder), 4321);
    // Windows starts with a recorder and no stream.
    if (!stream())
        document.addDestination();
    const auto destination = stream()->id;
    document.setOutputService(str(destination), QStringLiteral("twitch"));
    document.setOutputDestination(str(destination), QStringLiteral("rtmp"), QStringLiteral("rtmp://one.example/app"));
    document.setOutputCredentialRef(str(destination), QStringLiteral("check-key-one"));
    document.setOutputEncode(str(destination), str(second));
    document.save();
    report(document.createCollection(QStringLiteral("Show B")) && document.collections().size() == 2,
           "a second collection is made");
    const QString b = document.projectDirectory();
    report(project().canvases.size() == 1 && rate() == 4321 && project().encodes.size() == 2 && stream() &&
               stream()->encode == second && stream()->destination.credential_ref == "check-key-one",
           "it has the project's encoders and connections, and the profile's destinations");
    report(project().encode(main_encoder) && project().encode(main_encoder)->canvas == project().canvases.front().id &&
               project().encode(second)->canvas.is_nil(),
           "the main canvas is connected, and the encoder of one it does not have is not");
    document.setEncodeBitrate(str(main_encoder), 4400);
    document.openCollection(a);
    report(rate() == 4400 && project().encode(second)->canvas == vertical,
           "a change there is the project's, and each collection keeps its canvases' connections");

    // ---- making one -------------------------------------------------------------------------
    report(choose("menuProfileNew") && hands.one(QStringLiteral("profileDialog")),
           "Profile > New asks for a name");
    hands.type(QStringLiteral("YouTube"));
    grab("profiles-new");
    hands.key(Qt::Key_Return);
    hands.wait(150);
    report(document.profileName() == "YouTube" && !hands.one(QStringLiteral("profileDialog")) && !stream(),
           "a new one streams nowhere yet");
    report(rate() == 4400 && project().encodes.size() == 2 && of_kind(ldoc::DestinationKind::File) &&
               of_kind(ldoc::DestinationKind::Replay) && document.projectDirectory() == a,
           "the encoders, the recorder and the scene collection stay");
    report(!document.createProfile(QStringLiteral("youtube"), false) && document.profiles().size() == 2,
           "a second of the same name is refused");
    document.addDestination();
    const auto tube = stream()->id;
    document.setOutputDestination(str(tube), QStringLiteral("rtmp"), QStringLiteral("rtmp://two.example/app"));
    document.setOutputEncode(str(tube), str(main_encoder));

    // ---- switching --------------------------------------------------------------------------
    document.openCollection(b);
    report(stream() && stream()->id == tube && document.profileName() == "YouTube",
           "a profile is used in every collection");
    report(choose("menuProfile", QStringLiteral("Default")) && document.profileName() == "Default",
           "a click on another in the menu switches to it");
    report(document.projectDirectory() == b, "and the scene collection stays as it is");
    report(stream() && stream()->id == destination && stream()->encode == second &&
               stream()->destination.url == "rtmp://one.example/app" &&
               stream()->destination.credential_ref == "check-key-one" && stream()->destination.service == "twitch",
           "its destinations come back connected as they were, with their keys");
    report(!document.canUndo(), "undo does not go back into the other profile");
    hands.click(heading("Profile"));
    hands.wait(200);
    grab("profiles-menu");
    hands.key(Qt::Key_Escape);
    const auto tube_profile = [&] {
        for (const auto& entry : document.profiles())
            if (entry.toMap()["name"] == "YouTube")
                return entry.toMap()["id"].toString();
        return QString{};
    }();

    // ---- more than the service takes --------------------------------------------------------
    const auto warned = [&](const char* what) {
        const auto all = document.problems();
        for (const auto& text : all)
            if (text.contains("Twitch") && text.contains(QLatin1String(what)))
                return text;
        return QString{};
    };
    document.setEncodeBitrate(str(second), 6000);
    report(warned("6000").isEmpty(), "Twitch's 6000 kbps is nothing to warn about");
    document.setEncodeBitrate(str(second), 9000);
    const auto warning = warned("9000");
    report(warning.startsWith("warning:"), "more is in the list of problems");
    document.hideProblem(warning, false);
    document.setEncodeBitrate(str(second), 9500);
    report(warned("9500").isEmpty() && document.hiddenProblems() > 0,
           "and can be hidden there like any other, whatever the bitrate becomes");
    document.showHiddenProblems();

    // ---- live, and restarting ---------------------------------------------------------------
    document.setLive(true);
    report(!document.switchProfile(tube_profile) && document.profileName() == "Default",
           "no switching while recording or streaming");
    document.setLive(false);
    document.switchProfile(tube_profile);
    document.save();
    const auto how_many = document.collections().size();
    document.openCollection(loose); // One program at a time has a collection open.
    report(document.projectDirectory() == loose && rate() == 4400 && project().encodes.size() == 2 &&
               stream() && stream()->destination.credential_ref != "check-key-loose" &&
               document.profileName() == "YouTube",
           "a global collection opens in the project, with its encoders and the profile in use");
    report(QFileInfo::exists(loose + "/own-encoders.json"), "what it had before is kept beside it");
    const auto left_on = [&](const QString& dir) {
        const auto manifest = ldoc::load_manifest(std::filesystem::path{dir.toStdString()});
        return manifest ? QString::fromStdString(manifest->open_collection) : QString{};
    };
    report(left_on(here) == loose, "and the project remembers it by where it is");
    if (auto manifest = ldoc::load_manifest(std::filesystem::path{here.toStdString()})) {
        manifest->open_collection = QFileInfo(b).fileName().toStdString();
        static_cast<void>(ldoc::save_manifest(std::filesystem::path{here.toStdString()}, *manifest));
    }
    {
        Document again;
        again.initializeEncodeGraph(); // As the page does when it is the one shown at the start.
        again.reopenLastProject();
        report(again.openProjectPath() == here && again.profileName() == "YouTube" &&
                   again.projectForBindings().encodes.front().encoder.bitrate_kbps == 4400 &&
                   again.collections().size() == how_many,
               "the last project, its profile and its encoders are there after a restart");
    }
    document.openCollection(b);

    // ---- the keyring, or something that stands in for it -------------------------------------
    {
        const auto original = [&] {
            for (const auto& entry : document.profiles())
                if (entry.toMap()["name"] == "Default")
                    return entry.toMap()["id"].toString();
            return QString{};
        }();
#ifndef _WIN32 // Windows has no stand-in: the key is saved for real, and removed.
        QFile tool(home.path() + "/secret-tool");
        static_cast<void>(tool.open(QIODevice::WriteOnly) && tool.write("#!/bin/sh\ncat > /dev/null\n"));
        tool.close();
        tool.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const auto path = qgetenv("PATH");
        qputenv("PATH", home.path().toUtf8() + ":" + path);
#endif
        document.switchProfile(original);
        document.createProfile(QStringLiteral("Copy"), true);
        const auto key = [&] { return stream() ? stream()->destination.credential_ref : std::string{}; };
        report(key() == "check-key-one" && stream()->encode == second,
               "a copy starts with the same stream key and connections");
        bool saved = false;
        const auto wire = QObject::connect(&document, &Document::outputKeySaveFinished, &window,
                                           [&](const QString&, bool good) { saved = good; });
        document.saveOutputKey(str(stream()->id), QStringLiteral("check"));
        hands.until([&] { return saved; });
        QObject::disconnect(wire);
        const auto fresh = key();
#ifdef _WIN32
        QString error;
        const auto ref = QString::fromStdString(fresh);
        report(read_stream_key(ref, error) == "check", "a stream key is read back from Credential Manager");
        if (fresh != "check-key-one")
            CredDeleteW(stream_key_target(ref).toStdWString().c_str(), CRED_TYPE_GENERIC, 0);
#else
        qputenv("PATH", path);
#endif
        document.switchProfile(original);
        report(saved && fresh != "check-key-one" && !fresh.empty() && key() == "check-key-one",
               "and a new key in the copy leaves the original's alone");
        for (const auto& entry : document.profiles())
            if (entry.toMap()["name"] == "Copy")
                document.switchProfile(entry.toMap()["id"].toString());
        document.removeProfile();
    }
    document.switchProfile(tube_profile);

    // ---- other projects ---------------------------------------------------------------------
    report(document.createProject(elsewhere, QStringLiteral("Second")) && document.profileName() == "YouTube" &&
               rate() == 4400 && project().encodes.size() == 2 && of_kind(ldoc::DestinationKind::File) &&
               document.recordingDirectory() == elsewhere + "/Recordings",
           "a new project starts with the profile and the encoders in use, and records into itself");
    report(document.collections().size() == 1, "its menu lists its own collections only");
    document.setEncodeBitrate(str(main_encoder), 2500);
    for (const auto& entry : document.profiles())
        if (entry.toMap()["name"] == "Default")
            document.switchProfile(entry.toMap()["id"].toString());
    report(document.openProject(here) && document.profileName() == "YouTube" && rate() == 4400 &&
               document.projectDirectory() == b,
           "opening the first brings back its profile, encoders and scene collection");
    report(document.openProject(elsewhere) && document.profileName() == "Default" && rate() == 2500,
           "and the second its");

    // ---- from before, and from elsewhere ----------------------------------------------------
    const auto profiles_before = document.profiles().size();
    report(document.importCollection(spare, false, QStringLiteral("Spare"), 0, 0, 0, 0) &&
               document.projectDirectory().startsWith(elsewhere) && document.projectName() == "Spare" &&
               rate() == 2500 && project().encodes.size() == 2,
           "a collection copied into the project gets the project's encoders");
    report(QFileInfo::exists(document.projectDirectory() + "/own-encoders.json") &&
               QFileInfo::exists(spare + "/project.json") && !QFileInfo::exists(spare + "/own-encoders.json"),
           "what it had is kept beside it, and the one it was copied from is left alone");
    report(document.profiles().size() == profiles_before + 1 && document.profileName() == "Default",
           "its destinations are in a profile of their own");
    static_cast<void>(ldoc::create_project_tree(std::filesystem::path{older.toStdString()}, "Older"));
    const QString old = old_one(older + "/Collections", "Old Show", 5200, "check-key-old");
    report(document.openProject(older) && QDir::fromNativeSeparators(document.projectDirectory()) == old &&
               rate() == 5200 && stream() &&
               stream()->destination.credential_ref == "check-key-old" && stream()->enabled &&
               stream()->encode == project().encodes.front().id && document.profileName() == "Older",
           "a project from before keeps its encoders, and its destinations become a profile");
    report(!QFileInfo::exists(old + "/own-encoders.json"), "with nothing put aside, as nothing changed");
    document.openProject(here);

    // ---- global collections, and copies -----------------------------------------------------
    {
        const auto write = [](const QString& path, const QByteArray& bytes) {
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        const auto contents = [](const QString& path) {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
        };
        const auto lists = [](const QVariantList& all, const QString& path) {
            return std::ranges::any_of(all, [&](const QVariant& e) { return e.toMap()["path"] == path; });
        };
        const QString media = home.path() + "/Media", shared = home.path() + "/Shared";
        write(media + "/one/clip.mp4", "first clip");
        write(media + "/two/clip.mp4", "second clip");
        write(media + "/mask.png", "mask");
        write(media + "/font.ttf", "font");
        report(document.createCollection(QStringLiteral("Show/G: 1"), false, shared) &&
                   document.projectDirectory() == shared + "/Show_G_ 1.munkicast" && rate() == 4400,
               "a global collection is made in the folder chosen, under a name any system can write");
        const QString global = document.projectDirectory();
        report(lists(document.globalCollections(), global) && !lists(document.collections(), global) &&
                   document.collectionFolder() == shared,
               "it is listed as global, and the next one would go beside it");

        const auto add = [&](const char* type, ldoc::ParamMap settings) {
            ldoc::Source source;
            source.id = ldoc::Id::generate();
            source.name = type;
            source.type = type;
            source.settings = std::move(settings);
            document.runCommand(ldoc::AddSource{source, project().sources.size()});
            return source.id;
        };
        const auto text = [&](std::string_view type, const char* key) {
            for (const auto& s : project().sources)
                if (s.type == type)
                    if (const auto it = s.settings.find(key); it != s.settings.end())
                        if (const auto* value = std::get_if<std::string>(&it->second))
                            return QString::fromStdString(*value);
            return QString{};
        };
        const auto path = [](const QString& p) { return p.toStdString(); };
        add("source.media", {{"localFile", path(media + "/one/clip.mp4")}});
        add("source.playlist", {{"files", path(media + "/two/clip.mp4\n" + media + "/one/clip.mp4\n" + media + "/gone.mp4")}});
        write(global + "/SourceMedia/inside.png", "inside");
        add("source.image", {{"file", path(global + "/SourceMedia/inside.png")}});
        ldoc::Graphic graphic;
        graphic.id = ldoc::Id::generate();
        graphic.name = "Lower third";
        graphic.fonts.push_back({"Check", path(media + "/font.ttf")});
        static_cast<void>(ldoc::save_graphic(std::filesystem::path{path(global)}, graphic, 1));
        document.runCommand(ldoc::AddGraphicRef{{graphic.id, graphic.name, 1}, 0});
        add("source.graphic", {{"graphic", graphic.id.to_string()},
                               {"fields", path(QString::fromUtf8(QJsonDocument(QJsonObject{
                                    {"logo", media + "/mask.png"}, {"title", "/not a file"}}).toJson()))}});
        write(global + "/Recordings/old.mkv", "a recording");
        document.save();

        // By hand: Collection Manager > Copy to This Project.
        report(choose("menuCollectionManager") && hands.one(QStringLiteral("collectionManager")),
               "Scene Collection > Collection Manager opens its window");
        grab("collections-manager");
        hands.click(QStringLiteral("managerCopy"));
        hands.wait(300);
        auto* dialog = hands.one(QStringLiteral("collectionDialog"));
        report(dialog && dialog->property("collectionName") == QString("Show/G: 1 (PROJECT SC)") &&
                   dialog->property("where") == QString("project"),
               "Copy to This Project suggests the name with (PROJECT SC)");
        report(dialog && hands.until([&] { return !dialog->property("found").isNull(); }) &&
                   dialog->property("found").toMap()["media"].toInt() == 4 &&
                   dialog->property("found").toMap()["missing"].toStringList().size() == 1,
               "and says how much media there is, and what is missing");
        grab("collections-copy");
        hands.click(QStringLiteral("collectionAccept"));
        report(dialog && hands.until([&] { return dialog->property("mode") == QString("report"); }),
               "the copy is made");
        report(document.collectionReport().contains("gone.mp4"), "and names the file it could not find");
        grab("collections-report");
        hands.click(QStringLiteral("collectionAccept"));
        hands.wait(100);
        QString copy;
        for (const auto& e : document.collections())
            if (e.toMap()["name"] == "Show/G: 1 (PROJECT SC)")
                copy = e.toMap()["path"].toString();
        const auto plain = [](const QString& p) { return QDir::fromNativeSeparators(p); };
        report(plain(copy).startsWith(here + "/Collections/") && document.projectDirectory() == global,
               "it is in the project's list, and the open one stays open");
        report(text("source.media", "localFile") == media + "/one/clip.mp4" && !document.dirty() && !QFileInfo::exists(global + "/SourceMedia/clip.mp4"),
               "the global one is untouched");
        grab("collections-manager-after");
        hands.click(QStringLiteral("managerClose"));
        document.openCollection(copy);
        const auto own = plain(copy) + "/SourceMedia/";
        report(text("source.media", "localFile") == own + "clip.mp4" && contents(own + "clip.mp4") == "first clip",
               "its media is the copy's own");
        report(text("source.playlist", "files") == own + "clip (2).mp4\n" + own + "clip.mp4\n" + media + "/gone.mp4" &&
                   contents(own + "clip (2).mp4") == "second clip",
               "two files of one name both come along, and one used twice comes once");
        report(text("source.image", "file") == own + "inside.png" && contents(own + "inside.png") == "inside",
               "what was in the collection's folder is in the copy's");
        const auto values = QJsonDocument::fromJson(text("source.graphic", "fields").toUtf8()).object();
        const auto page = ldoc::load_graphic(std::filesystem::path{path(copy)}, graphic.id);
        report(values["logo"].toString() == own + "mask.png" && values["title"].toString() == "/not a file" &&
                   page && QString::fromStdString(page->fonts.front().file) == own + "font.ttf",
               "so are a graphic's pictures and fonts, and words are left alone");
        report(!QFileInfo::exists(copy + "/Recordings/old.mkv") && rate() == 4400 && project().encodes.size() == 2,
               "recordings stay behind, and it has the project's encoders");

        // The other way, media where it is; and all of it at once.
        const auto finished = [&](bool begun) {
            QString at;
            bool done = false;
            const auto wire = QObject::connect(&document, &Document::collectionCopied, &window,
                                               [&](const QString& p) { at = p; done = true; });
            hands.until([&] { return done; });
            QObject::disconnect(wire);
            return begun ? at : QString{};
        };
        const auto loud = finished(document.copyCollectionTo(global, "Linked", {}, false));
        document.openCollection(loud);
        report(text("source.media", "localFile") == media + "/one/clip.mp4" &&
                   text("source.image", "file") == plain(loud) + "/SourceMedia/inside.png",
               "without the media a copy uses the same files");
        hands.click(heading("Scene Collection"));
        hands.wait(200);
        grab("collections-menu");
        hands.key(Qt::Key_Escape);
        choose("menuCollectionManager");
        hands.click(QStringLiteral("managerCopy"));
        hands.wait(200);
        report(dialog && dialog->property("collectionName") == QString("Linked (GLOBAL SC)") &&
                   dialog->property("folder") == shared,
               "Copy to Global suggests (GLOBAL SC) and a folder");
        hands.key(Qt::Key_Escape);
        hands.click(QStringLiteral("managerConsolidate"));
        hands.wait(200);
        report(dialog && dialog->property("mode") == QString("consolidate"), "Consolidate asks as well");
        dialog->setProperty("where", "global");
        dialog->setProperty("collectionName", "Whole");
        hands.wait(200);
        grab("collections-consolidate");
        hands.click(QStringLiteral("collectionAccept"));
        report(hands.until([&] { return dialog->property("mode") == QString("report"); }) &&
                   lists(document.globalCollections(), shared + "/Whole.munkicast") &&
                   contents(shared + "/Whole.munkicast/SourceMedia/clip.mp4") == "first clip",
               "and makes a global one with every file in its folder");
        hands.click(QStringLiteral("collectionAccept"));
        report(!document.copyCollectionTo(global, "Whole", shared, true), "never over one that is there");
        hands.click(QStringLiteral("managerClose"));

        // One that is stopped leaves nothing.
        QFile big(media + "/one/clip.mp4");
        static_cast<void>(big.open(QIODevice::ReadWrite) && big.resize(qint64(2) << 30));
        big.close();
        const bool begun = document.copyCollectionTo(global, "Stopped", shared, true);
        document.cancelCollectionCopy();
        report(begun && finished(true).isEmpty() && !QFileInfo::exists(shared + "/Stopped.munkicast") &&
                   !lists(document.globalCollections(), shared + "/Stopped.munkicast"),
               "a copy that is stopped is taken away again");
        write(media + "/one/clip.mp4", "first clip");

        // Two projects on one global collection, each with its own connections.
        const auto youtube = document.profile();
        const QString third = home.path() + "/Third";
        QString other;
        for (const auto& e : document.profiles())
            if (e.toMap()["id"] != youtube)
                other = e.toMap()["id"].toString();
        document.openCollection(global);
        document.addCanvas(QStringLiteral("Tall"), false);
        document.setEncodeCanvas(str(second), str(project().canvases.back().id));
        report(document.createProject(third, "Third", global, other) && document.projectDirectory() == global &&
                   document.profile() == other && rate() == 4400 && document.collections().isEmpty(),
               "a new project can start on a global collection and any profile");
        document.setEncodeBitrate(str(main_encoder), 3300);
        document.setEncodeCanvas(str(second), str(project().canvases.front().id));
        document.save();
        report(document.openProject(here) && document.projectDirectory() == global && rate() == 4400 &&
                   document.profile() == youtube &&
                   project().encode(second)->canvas == project().canvases.back().id &&
                   project().canvases.size() == 2,
               "the other project that uses it keeps its own encoders, connections and profile");
        report(document.openProject(third) && document.projectDirectory() == global && rate() == 3300 &&
                   document.profile() == other &&
                   project().encode(second)->canvas == project().canvases.front().id,
               "and so does the new one");
        document.openProject(here);
        report(document.renameCollectionAt(copy, "Renamed") && document.projectDirectory() == global &&
                   std::ranges::any_of(document.collections(), [](const QVariant& e) { return e.toMap()["name"] == "Renamed"; }),
               "one that is not open can be renamed");
        report(document.removeCollectionAt(copy) && !QFileInfo::exists(copy) && !lists(document.collections(), copy) &&
                   document.projectDirectory() == global,
               "or moved to the Trash");
        const auto whole = shared + "/Whole.munkicast";
        report(document.forgetCollection(whole) && QFileInfo::exists(whole + "/project.json") &&
                   !lists(document.globalCollections(), whole) && !document.forgetCollection(global) &&
                   document.addCollection(whole) && lists(document.globalCollections(), whole) &&
                   !document.addCollection(a),
               "a global one can leave the list and come back, its files staying");
        // On a disk that is away.
        document.openProject(elsewhere);
        const bool away = QFile::rename(global, global + ".away");
        report(away && document.openProject(here) && document.projectDirectory().startsWith(here) && left_on(here) == global,
               "without its global collection a project opens on one of its own, and remembers it");
        QFile::rename(global + ".away", global);
        document.openCollection(b);
    }

    // ---- a file that cannot be read ---------------------------------------------------------
    {
        QFile file(elsewhere + "/Encoders.json");
        const bool halved = file.open(QIODevice::ReadWrite) && file.resize(file.size() / 2);
        const auto left = file.size();
        file.close();
        document.openProject(elsewhere);
        document.setEncodeBitrate(str(project().encodes.front().id), 1234);
        document.save();
        document.openProject(here);
        report(halved && QFileInfo(elsewhere + "/Encoders.json").size() == left,
               "half of a project's encoder file is not written over");
    }

    // ---- renaming and removing --------------------------------------------------------------
    report(choose("menuProfileRename"), "Profile > Rename");
    hands.key(Qt::Key_A, kCtrl);
    hands.type(QStringLiteral("Kick"));
    hands.key(Qt::Key_Return);
    report(document.profileName() == "Kick", "gives the one in use another name");
    const auto count = document.profiles().size();
    choose("menuProfileRemove");
    grab("profiles-remove");
    report(document.profiles().size() == count && hands.one(QStringLiteral("profileDialog")),
           "Remove asks first");
    hands.key(Qt::Key_Escape);
    report(document.profiles().size() == count && !hands.one(QStringLiteral("profileDialog")),
           "Escape keeps it");
    choose("menuProfileRemove");
    hands.click(QStringLiteral("profileAccept"));
    hands.wait(100);
    report(document.profiles().size() == count - 1 && !document.profile().isEmpty() && rate() == 4400,
           "removing it turns to another, and the encoders stay");
    while (document.profiles().size() > 1 && document.removeProfile()) {}
    report(document.profiles().size() == 1 && !document.removeProfile() && !choose("menuProfileRemove"),
           "the last one stays");
    document.requireProject(false);

    std::fprintf(stderr, "profiles: %d checks, %d failed\n", checks, failures);
    return failures;
}

} // namespace munkicast::ui
