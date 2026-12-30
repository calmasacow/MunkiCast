// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "assetcache.hpp"
#include "connectors.hpp"
#include "deliver.hpp"
#include "document.hpp"
#include "editcheck.hpp"
#include "graphics.hpp"
#include "ldoc/json.hpp"
#include "ldoc/project_io.hpp"
#include "mcpserver.hpp"
#include "onair.hpp"
#include "preferences.hpp"
#include "preview.hpp"
#include "replaywebsocket.hpp"
#include "shortcuts.hpp"
#include "telemetry.hpp"
#include "theme.hpp"
#include "workspace.hpp"

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QJSValue>
#include <QJsonDocument>
#include <QMouseEvent>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <QtWebEngineQuick/qquickwebengineprofile.h>
#include <QtWebEngineQuick/qtwebenginequickglobal.h>
#include <cmath>
#include <cstdio>
#include <filesystem>

namespace {
std::filesystem::path config_dir() {
    return QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation).toStdWString();
}

std::filesystem::path home_dir() {
    return QDir::homePath().toStdWString();
}

int fail(const char* message) {
    std::fprintf(stderr, "%s\n", message);
    return 1;
}
} // namespace

int main(int argc, char** argv) {
    // An export is this program too, in a process of its own and with nothing on screen.
    if (munkicast::ui::is_delivery(argc, argv))
        return munkicast::ui::run_delivery(argc, argv);
    bool check = false, native_check = false;
    for (int i = 1; i < argc; ++i) {
        check |= std::string_view(argv[i]) == "--check" ||
                 std::string_view(argv[i]) == "--check-telemetry" ||
                 std::string_view(argv[i]) == "--check-gpu-telemetry";
        native_check |= std::string_view(argv[i]) == "--check-native";
    }
    check |= native_check;
    if (!qEnvironmentVariableIsSet("QT_QUICK_CONTROLS_STYLE"))
        qputenv("QT_QUICK_CONTROLS_STYLE", "Basic");
    if (check)
        QStandardPaths::setTestModeEnabled(true);
    if (check && !native_check) {
        qputenv("QT_QPA_FONTDIR", qgetenv("WINDIR") + "/Fonts");
        qputenv("QT_QPA_PLATFORM", "offscreen");
        qputenv("QTWEBENGINE_CHROMIUM_FLAGS",
                qgetenv("QTWEBENGINE_CHROMIUM_FLAGS") + " --disable-gpu");
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    }
    QtWebEngineQuick::initialize();
    QApplication app(argc, argv);
    // A check starts from nothing: not from the operator's settings, nor from the last check's.
    app.setApplicationName(
        check ? "munkicast-check-" + QUuid::createUuid().toString(QUuid::WithoutBraces)
              : QStringLiteral("munkicast"));
    app.setOrganizationName("MunkiCast");
    app.setApplicationVersion("0.0.1");
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addVersionOption();
    const QCommandLineOption check_opt("check", "Validate native workspace headlessly.");
    const QCommandLineOption native_opt(
        "check-native", "Validate isolated workspace using the Windows graphics backend.");
    const QCommandLineOption project_opt("project", "Project directory to open.", "dir");
    const QCommandLineOption layout_opt("layout", "Workspace layout.", "path");
    const QCommandLineOption shot_opt("check-shot", "Save workspace screenshot with --check.",
                                      "file");
    const QCommandLineOption capture_opt("check-capture-card",
                                         "Verify live Elgato pixels during --check-native.");
    const QCommandLineOption websocket_opt(
        "check-websocket", "Validate Windows OBS WebSocket transport with --check.");
    const QCommandLineOption telemetry_opt("check-telemetry", "Validate native machine telemetry.");
    const QCommandLineOption gpu_telemetry_opt(
        "check-gpu-telemetry", "Validate telemetry requiring an installed NVIDIA GPU.");
    const QCommandLineOption edit_check_opt("check-edit", "With --check, work the Edit page.");
    const QCommandLineOption media_check_opt("check-media", "With --check, work the Media page.");
    const QCommandLineOption profiles_check_opt("check-profiles", "With --check, work profiles.");
    parser.addOptions({edit_check_opt, media_check_opt, profiles_check_opt});
    parser.addOptions({websocket_opt, telemetry_opt, gpu_telemetry_opt});
    parser.addOptions({check_opt, native_opt, project_opt, layout_opt, shot_opt, capture_opt});
    parser.process(app);
    if (parser.isSet(capture_opt) && !native_check)
        return fail("--check-capture-card requires --check-native");
    if (parser.isSet(telemetry_opt) || parser.isSet(gpu_telemetry_opt)) {
        munkicast::ui::Telemetry::configure(QDir::currentPath());
        munkicast::ui::Telemetry telemetry;
        QEventLoop interval;
        QTimer::singleShot(1100, &interval, &QEventLoop::quit);
        interval.exec();
        telemetry.sample();
        const auto percentage = [](double value) {
            return std::isfinite(value) && value >= 0 && value <= 100;
        };
        if (!telemetry.cpuAvailable() || !std::isfinite(telemetry.cpuPercent()) ||
            telemetry.cpuPercent() < 0 || !telemetry.systemCpuAvailable() ||
            !percentage(telemetry.systemCpuPercent()) || !telemetry.memoryAvailable() ||
            telemetry.memoryBytes() <= 0 || !telemetry.diskAvailable() ||
            telemetry.diskFreeBytes() <= 0)
            return fail("Native CPU/memory/disk telemetry failed");
        if (telemetry.gpuAvailable()) {
            if (telemetry.gpuName().isEmpty() || !percentage(telemetry.gpuPercent()) ||
                telemetry.vramTotalBytes() <= 0 || telemetry.vramUsedBytes() < 0 ||
                telemetry.vramUsedBytes() > telemetry.vramTotalBytes())
                return fail("Invalid GPU telemetry");
        } else if (telemetry.gpuNote().isEmpty()) {
            return fail("Unavailable GPU telemetry must explain why");
        }
        if (telemetry.encoderAvailable() && !percentage(telemetry.encoderPercent()))
            return fail("Invalid encoder telemetry");
        std::fprintf(stderr,
                     "GPU telemetry: available=%d name=%s gpu=%.1f encoder_available=%d "
                     "encoder=%.1f VRAM=%.0f/%.0f note=%s\n",
                     telemetry.gpuAvailable(), qPrintable(telemetry.gpuName()),
                     telemetry.gpuPercent(), telemetry.encoderAvailable(),
                     telemetry.encoderPercent(), telemetry.vramUsedBytes(),
                     telemetry.vramTotalBytes(), qPrintable(telemetry.gpuNote()));
        if (parser.isSet(gpu_telemetry_opt) &&
            (!telemetry.gpuAvailable() || !telemetry.encoderAvailable()))
            return fail("NVIDIA GPU/encoder telemetry required for this hardware check");
        std::fprintf(stderr, "Native telemetry: PASS\n");
        return 0;
    }
    QTemporaryDir checkLayout;
    const auto layout_path =
        parser.isSet(layout_opt) ? std::filesystem::path(parser.value(layout_opt).toStdWString())
        : check ? std::filesystem::path(checkLayout.path().toStdWString()) / "layout.toml"
                : config_dir() / "layout.toml";
    // The singletons are constructed by the QML engine, so everything they need that QML cannot
    // supply is handed over first.
    munkicast::ui::Workspace::configure(layout_path);
    QTemporaryDir checkCollections;
    if (check)
        qputenv("XDG_DATA_HOME", checkCollections.path().toUtf8());
    const auto collectionsBase =
        check
            ? std::filesystem::path(checkCollections.path().toStdWString())
            : std::filesystem::path(
                  QStandardPaths::writableLocation(QStandardPaths::AppDataLocation).toStdWString());
    munkicast::ui::Document::configureCollections(collectionsBase / "collections",
                                                  check ? collectionsBase / "collections.json"
                                                        : config_dir() / "collections.json");
    munkicast::ui::Document::configure(
        parser.isSet(project_opt)
            ? std::filesystem::path(parser.value(project_opt).toStdWString())
            : (check ? std::filesystem::path{} : munkicast::ui::Document::lastCollection()));
    QTemporaryDir checkPresets;
    const auto preset_path =
        (check ? std::filesystem::path(checkPresets.path().toStdWString()) : config_dir()) /
        "encoder-presets.json";
    munkicast::ui::Document::configurePresets(preset_path);
    munkicast::ui::Document::configureProfiles(preset_path.parent_path() / "profiles.json");
    // Before Preview: the render process reads preferences from the environment it inherits.
    QTemporaryDir checkPreferences;
    munkicast::ui::Preferences::configure(
        (check ? std::filesystem::path(checkPreferences.path().toStdWString()) : config_dir()) /
        "preferences.json");
    munkicast::ui::Preview::configure(
        std::filesystem::path(QCoreApplication::applicationDirPath().toStdWString()) /
        L"munkicast-render.exe");
    munkicast::ui::Shortcuts::configure(
        (check ? std::filesystem::path(checkPreferences.path().toStdWString()) : config_dir()) /
        "bindings.toml");
    // Free space is measured where recordings would land, which is beside the project. With no
    // project open there is nothing to measure against yet, so it falls back to the home
    // directory rather than reporting the build tree's filesystem.
    munkicast::ui::Telemetry::configure(parser.isSet(project_opt)
                                            ? parser.value(project_opt)
                                            : QString::fromStdString(home_dir().string()));

    if (!check) {
        auto* browser_profile = QQuickWebEngineProfile::defaultProfile();
        browser_profile->setStorageName(QStringLiteral("browser-docks"));
        browser_profile->setOffTheRecord(false);
        browser_profile->setPersistentCookiesPolicy(QQuickWebEngineProfile::ForcePersistentCookies);
    }
    QQmlApplicationEngine engine;

    // Touching them here forces construction, so the notice signals are connected before any QML
    // runs and a complaint from loading the layout is not lost.
    auto* workspace_ptr =
        engine.singletonInstance<munkicast::ui::Workspace*>("MunkiCast", "Workspace");
    auto* theme_ptr = engine.singletonInstance<munkicast::ui::Theme*>("MunkiCast", "Theme");
    auto* document_ptr =
        engine.singletonInstance<munkicast::ui::Document*>("MunkiCast", "Document");
    auto* preview_ptr = engine.singletonInstance<munkicast::ui::Preview*>("MunkiCast", "Preview");
    auto* shortcuts_ptr =
        engine.singletonInstance<munkicast::ui::Shortcuts*>("MunkiCast", "Shortcuts");
    if (!workspace_ptr || !theme_ptr || !document_ptr || !preview_ptr || !shortcuts_ptr)
        return fail("the singletons could not be created");
    munkicast::ui::Workspace& workspace = *workspace_ptr;
    munkicast::ui::Theme& theme = *theme_ptr;
    munkicast::ui::Document& document = *document_ptr;
    munkicast::ui::Preview& preview = *preview_ptr;
    munkicast::ui::Shortcuts& shortcuts = *shortcuts_ptr;

    const auto say = [](const QString& t) { std::fprintf(stderr, "notice: %s\n", qPrintable(t)); };
    QObject::connect(&workspace, &munkicast::ui::Workspace::notice, &app, say);
    QObject::connect(&theme, &munkicast::ui::Theme::notice, &app, say);
    QObject::connect(&document, &munkicast::ui::Document::notice, &app, say);
    QObject::connect(&preview, &munkicast::ui::Preview::notice, &app, say);

    // Reopen the project that was open at close, as the Linux shell does.
    if (!check && !parser.isSet(project_opt) &&
        munkicast::ui::preference("reopenProject").toBool()) {
        const QVariantList recent = document.recentProjects();
        const QString last =
            recent.isEmpty() ? QString{}
                             : recent.front().toMap().value(QStringLiteral("path")).toString();
        if (!last.isEmpty() && QFileInfo::exists(last))
            document.openProject(last);
    }
    auto* websocket =
        engine.singletonInstance<munkicast::ui::WebsocketServer*>("MunkiCast", "WebsocketServer");
    if (!websocket)
        return fail("the WebSocket settings could not be created");
    websocket->initialize(
        preview, document,
        (check ? std::filesystem::path(checkPreferences.path().toStdWString()) : config_dir()) /
            "websocket.json",
        !check, &shortcuts);
    if (!websocket->error().isEmpty())
        say(websocket->error());
    QObject::connect(&shortcuts, &munkicast::ui::Shortcuts::notice, &app, say);
    auto* preferences =
        engine.singletonInstance<munkicast::ui::Preferences*>("MunkiCast", "Preferences");
    if (preferences)
        QObject::connect(preferences, &munkicast::ui::Preferences::restartRenderer, &preview,
                         &munkicast::ui::Preview::restart);

    // The cache is instantiated here rather than waiting for QML to touch it: the row builder
    // and `Preview::publish` both ask for it by the time the first document is published, and
    // a null answer there would mean the first frames of a show read the mount.
    auto* cache = engine.singletonInstance<munkicast::ui::AssetCache*>("MunkiCast", "AssetCache");
    if (cache) {
        QObject::connect(cache, &munkicast::ui::AssetCache::notice, &app, say);
        // Changing the directory or the flag means a different set of prepared files, and a
        // different answer from `preparedPath` -- so re-read the index, then republish so the
        // renderer is handed the paths that answer now implies.
        if (preferences)
            QObject::connect(preferences, &munkicast::ui::Preferences::changed, cache,
                             [cache] { cache->reload(); });
        // Both, in this order. The rows carry the indicator's colour and the published project
        // carries the prepared paths; a prepared file appearing changes both, and nothing in
        // the document has moved to trigger the usual rebuild.
        QObject::connect(cache, &munkicast::ui::AssetCache::changed, &app, [&preview, &document] {
            document.refreshRows();
            preview.publish(document.projectForBindings());
        });
        cache->reload();
    }

    // Each canvas has its own Scenes and Sources panels, so the workspace has to be told
    // which canvases exist -- to title them "Scenes: Vertical", to offer the closed ones in
    // the status bar, to create a new canvas's pair, and to drop a gone canvas's. Kept as a
    // connection here rather than a pointer from one singleton to the other: the document
    // does not otherwise know there is a workspace, and should not learn.
    const auto sync_canvas_panels = [&workspace, &document] {
        workspace.syncCanvases(document.canvasIds(), document.canvasNames());
    };
    QObject::connect(&document, &munkicast::ui::Document::changed, &app, sync_canvas_panels);
    sync_canvas_panels();

    // From the notification, not from a command's return (ADR-0024). The first one is the
    // document the shell opened on; nothing has emitted `changed` since this connection existed.
    //
    // A document change also decides whether the preview has to keep republishing on its own. A
    // scene of colours and stills does not: nothing in it moves unless a command moves it, and a
    // timer there would recomposite a picture that cannot have changed. A scene holding a screen
    // does, because its picture changes when the desktop does and the document never hears about
    // it. Asked of the document rather than tracked here, so adding the next live type is one
    // answer in one place.
    const auto follow_live = [&preview, &document] {
        const ldoc::Project& project = document.projectForBindings();
        preview.setLive(document.hasLiveSource(),
                        project.canvases.empty() ? ldoc::Fps{} : project.canvases.front().fps);
    };
    QObject::connect(&document, &munkicast::ui::Document::changed, &app,
                     [&preview, &document, follow_live] {
                         preview.publish(document.projectForBindings());
                         follow_live();
                     });
    // Playing a graphic, and saving a new version of one, change what the renderer has to do and
    // nothing in the document.
    auto* on_air = engine.singletonInstance<munkicast::ui::OnAir*>("MunkiCast", "OnAir");
    auto* graphics_tab =
        engine.singletonInstance<munkicast::ui::Graphics*>("MunkiCast", "Graphics");
    if (on_air && graphics_tab) {
        const auto republish = [&preview, &document, follow_live] {
            preview.publish(document.projectForBindings());
            follow_live();
        };
        QObject::connect(on_air, &munkicast::ui::OnAir::commanded, &app, republish);
        QObject::connect(on_air, &munkicast::ui::OnAir::notice, &app, say);
        QObject::connect(graphics_tab, &munkicast::ui::Graphics::published, &app, republish);
        QObject::connect(graphics_tab, &munkicast::ui::Graphics::published, on_air,
                         &munkicast::ui::OnAir::changed);
    }
    preview.publish(document.projectForBindings());
    // Nothing is saved while recording or streaming (or about to); a save asked for meanwhile
    // runs once both have stopped.
    const auto sync_live = [&preview, &document] {
        document.setLive(preview.recording() || preview.streaming() || preview.recordingPending() ||
                         preview.streamingPending());
    };
    QObject::connect(&preview, &munkicast::ui::Preview::recordingChanged, &app, sync_live);
    sync_live();
    // A background save still running at quit finishes rather than being cut off.
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &document,
                     [&document] { document.flushSaves(); });
    follow_live();

    // Connected before the load, so a QML error says what was wrong and not only that it failed.
    QObject::connect(&engine, &QQmlEngine::warnings, &app, [](const QList<QQmlError>& warnings) {
        for (const QQmlError& error : warnings)
            std::fprintf(stderr, "qml: %s\n", qPrintable(error.toString()));
    });
    engine.load(QUrl(QStringLiteral("qrc:/qt/qml/MunkiCast/qml/Main.qml")));

    if (engine.rootObjects().isEmpty())
        return fail("the QML shell failed to load");

    auto* mcp = engine.singletonInstance<munkicast::ui::McpServer*>("MunkiCast", "McpServer");
    if (!mcp)
        return fail("the MCP server could not be created");
    mcp->initialize(
        engine, document,
        (check ? std::filesystem::path(checkPreferences.path().toStdWString()) : config_dir()) /
            "mcp.json",
        {{"document", &document},
         {"workspace", &workspace},
         {"preview", &preview},
         {"preferences", preferences},
         {"shortcuts", &shortcuts},
         {"cache", cache},
         {"graphics", graphics_tab},
         {"onair", on_air},
         {"theme", &theme},
         {"connectors", document.connectors()},
         {"websocket", websocket},
         {"telemetry",
          engine.singletonInstance<munkicast::ui::Telemetry*>("MunkiCast", "Telemetry")}});
    if (!mcp->error().isEmpty())
        say(mcp->error());

#ifdef MUNKICAST_WINDOWS_CHECK_PYTHON
    if (check && parser.isSet(websocket_opt)) {
        QTcpServer reservation;
        if (!reservation.listen(QHostAddress::LocalHost, 0))
            return fail("No local test port");
        const int port = reservation.serverPort();
        reservation.close();
        const auto password = QString::fromStdString(ldoc::Id::generate().to_string());
        if (!websocket->applyMode(true, port, password, "munkicast"))
            return fail(qPrintable(websocket->error()));
        auto* client = new QProcess(&app);
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("MUNKICAST_WEBSOCKET_PASSWORD", password);
        client->setProcessEnvironment(environment);
        client->setProcessChannelMode(QProcess::ForwardedChannels);
        QObject::connect(client, &QProcess::errorOccurred, &app, [&app] { app.exit(1); });
        QObject::connect(client, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), &app,
                         [&app](int code, QProcess::ExitStatus status) {
                             app.exit(status == QProcess::NormalExit ? code : 1);
                         });
        QTimer::singleShot(25000, &app, [client, &app] {
            client->kill();
            app.exit(1);
        });
        client->start(QStringLiteral(MUNKICAST_WINDOWS_CHECK_PYTHON),
                      {QStringLiteral(MUNKICAST_REPLAY_CHECK_SCRIPT), QString::number(port),
                       checkCollections.path(), "windows"});
        return app.exec();
    }
#endif

    if (check && (parser.isSet(edit_check_opt) || parser.isSet(media_check_opt) ||
                  parser.isSet(profiles_check_opt))) {
        auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().first());
        if (!window)
            return fail("the QML shell is not a window");
        const int failures = parser.isSet(profiles_check_opt)
                                 ? munkicast::ui::check_profiles(engine, *window, {})
                             : parser.isSet(media_check_opt)
                                 ? munkicast::ui::check_media_page(engine, *window, {})
                                 : munkicast::ui::check_edit_page(engine, *window, {});
        return failures == 0 ? 0 : 1;
    }

    if (check) {
        auto imported = document.projectForBindings();
        ldoc::Source screen;
        screen.id = ldoc::Id::generate();
        screen.name = "Imported screen";
        screen.type = "source.screen";
        screen.settings["showCursor"] = true;
        screen.settings["pauseWhenHidden"] = false;
        imported.sources.push_back(screen);
        const auto importedPath = checkCollections.path() + QStringLiteral("/Imported.munkicast");
        if (!ldoc::create_project(imported, std::filesystem::path(importedPath.toStdWString())) ||
            !document.openCollection(importedPath))
            return fail("Imported screen project failed to open");
        const auto* original = document.projectForBindings().source(screen.id);
        if (!original || !std::get<bool>(original->settings.at("showCursor")) ||
            std::get<bool>(original->settings.at("pauseWhenHidden")))
            return fail("Loading changed imported screen settings");
        const auto screenId = QString::fromStdString(screen.id.to_string());
        document.applySourceSettings(screenId, QStringLiteral("Imported screen"), {});
        const auto* applied = document.projectForBindings().source(screen.id);
        if (!applied || !std::get<bool>(applied->settings.at("showCursor")) ||
            !std::get<bool>(applied->settings.at("pauseWhenHidden")))
            return fail("Windows screen settings were not applied");
        document.removeSource(screenId);
        document.addNewSourceToScene("Windows smoke colour", "source.color");
        const auto scene =
            QString::fromStdString(document.projectForBindings().scenes.front().id.to_string());
        document.activateScene(scene);
        const auto saved = checkCollections.path() + QStringLiteral("/Smoke-ユニコード.munkicast");
        if (!document.exportCollection(saved, false) || !document.openCollection(saved))
            return fail("Workspace project save/reopen failed");
        document.activateScene(scene);
        auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().first());
        if (!window)
            return fail("Workspace window unavailable");
        const auto settle = [] {
            QEventLoop events;
            QTimer::singleShot(80, &events, &QEventLoop::quit);
            events.exec();
        };
        const auto find = [](auto&& self, QQuickItem* root, const QString& name) -> QQuickItem* {
            if (root->objectName() == name)
                return root;
            for (auto* child : root->childItems())
                if (auto* found = self(self, child, name))
                    return found;
            return nullptr;
        };
        const auto item = [&](const char* name) {
            return find(find, window->contentItem(), QString::fromLatin1(name));
        };
        const auto click = [&](QQuickItem* target) {
            if (!target || !target->isVisible() || !target->isEnabled())
                return false;
            const auto point =
                target->mapToScene(QPointF(target->width() / 2, target->height() / 2));
            for (auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
                QMouseEvent event(type, point, window->mapToGlobal(point), Qt::LeftButton,
                                  type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton,
                                  Qt::NoModifier);
                QCoreApplication::sendEvent(window, &event);
            }
            settle();
            return true;
        };
        settle();
        if (!click(item("addStinger")))
            return fail("Stinger setup is disabled");
        QWindow* stinger = nullptr;
        for (auto* candidate : QGuiApplication::topLevelWindows())
            if (candidate->objectName() == QLatin1String("stingerDialog"))
                stinger = candidate;
        if (!stinger || !stinger->isVisible() || !stinger->close())
            return fail("Stinger setup cannot open/close");
        auto* bar = item("broadcastBar");
        if (!bar || !bar->setProperty("streamTarget", QVariantMap{{"outputId", "check"}}) ||
            !bar->setProperty("replayEnabled", true) || !item("goLiveButton") ||
            !item("goLiveButton")->isEnabled() || !item("replayButton") ||
            !item("replayButton")->isEnabled() || !QMetaObject::invokeMethod(bar, "refresh"))
            return fail("Configured streaming/replay actions are disabled");
        QVariant projectorRows;
        if (!QMetaObject::invokeMethod(item("programOverlay"), "projectorRows",
                                       Q_RETURN_ARG(QVariant, projectorRows)))
            return fail("Projector menu missing");
        if (projectorRows.metaType() == QMetaType::fromType<QJSValue>())
            projectorRows = projectorRows.value<QJSValue>().toVariant();
        if (projectorRows.toList().isEmpty() ||
            projectorRows.toList().first().toMap().value("children").toList().isEmpty())
            return fail("Projector choices disabled");
        std::fprintf(stderr, "Stinger/streaming/replay/projector UI availability: PASS\n");
        if (native_check) {
            if (!preview.openProjector(QString{}, false, false, QString{}))
                return fail("Native projector request failed");
            bool ready = false;
            for (int attempt = 0; attempt < 250 && !ready; ++attempt) {
                settle();
                for (const auto& row : preview.projectors())
                    ready |= row.toMap().value("ready").toBool();
            }
            if (!ready)
                return fail("Asynchronous projector UI did not reach ready state");
            preview.closeProjectors();
            for (int attempt = 0; attempt < 250 && !preview.projectors().empty(); ++attempt)
                settle();
            if (!preview.projectors().empty())
                return fail("Asynchronous projector UI did not close");
            std::fprintf(stderr, "Native projector asynchronous UI open/ready/close: PASS\n");
        }
        settle();
        for (qsizetype index = 0; const auto& kind : document.sourceTypes()) {
            const auto type = kind.toMap().value("id").toString();
            if (!click(item("addSourceButton")))
                return fail("Add Source button disabled or missing");
            auto* picker = item("addSourceDialog");
            auto* list = item("addSourceTypeList");
            if (!picker || !picker->isVisible() || !list)
                return fail("Add Source button did not open the source dialog");
            list->setProperty("contentY",
                              std::min(double(index * 30),
                                       std::max(0.0, list->property("contentHeight").toDouble() -
                                                         list->height())));
            settle();
            QQuickItem* row = nullptr;
            const auto find_row = [&](auto&& self, QQuickItem* root) -> void {
                if (root->objectName() == QLatin1String("addSourceType")) {
                    auto data = root->property("modelData");
                    if (data.metaType() == QMetaType::fromType<QJSValue>())
                        data = data.value<QJSValue>().toVariant();
                    if (data.toMap().value("id").toString() == type)
                        row = root;
                }
                for (auto* child : root->childItems())
                    self(self, child);
            };
            find_row(find_row, list);
            if (!click(row) || picker->property("selectedType").toString() != type)
                return fail(qPrintable("Source type cannot be selected: " + type));
            if (type == QLatin1String("source.v4l2") && parser.isSet(shot_opt)) {
                const auto path = parser.value(shot_opt) + QStringLiteral("-sources.png");
                if (!window->grabWindow().save(path))
                    return fail("Source dialog screenshot failed");
            }
            const auto before = document.projectForBindings().sources.size();
            if (!click(item("addNewSourceTile")))
                return fail("Add new source tile disabled or missing");
            auto* settings = item("sourceSettingsDialog");
            if (document.projectForBindings().sources.size() != before + 1 || picker->isVisible() ||
                !settings || !settings->isVisible() ||
                settings->property("typeId").toString() != type)
                return fail(qPrintable("Source creation/settings failed: " + type));
            const auto sourceId = settings->property("sourceId").toString();
            if (type == QLatin1String("source.slideshow")) {
                QImage fixture(64, 64, QImage::Format_RGBA8888);
                fixture.fill(QColor("#e73529"));
                const auto path = checkCollections.path() + QStringLiteral("/slide.png");
                if (!fixture.save(path) ||
                    !QMetaObject::invokeMethod(settings, "setValue",
                                               Q_ARG(QVariant, QStringLiteral("files")),
                                               Q_ARG(QVariant, path)) ||
                    !click(item("sourceSettingsOkButton")) || !click(item("sourceSettingsButton")))
                    return fail("Slideshow UI apply/reopen failed");
                auto* live = item("sourceSettingsLive");
                bool shown = false;
                for (int attempt = 0; attempt < 125 && !shown; ++attempt) {
                    settle();
                    const auto frame =
                        preview.snapshot(settings->property("previewKey").toString());
                    shown = live && live->isVisible() && !frame.isNull() &&
                            frame.pixelColor(frame.width() / 2, frame.height() / 2) ==
                                QColor("#e73529");
                }
                if (!shown)
                    return fail("First worker frame did not appear in the settings UI");
                std::fprintf(stderr, "Settings UI first worker frame: PASS\n");
            }
            if (type == QLatin1String("source.v4l2")) {
                for (const auto& field : document.sourceSettingsSchema(type)) {
                    const auto schema = field.toMap();
                    if (schema.value("key") == QLatin1String("device"))
                        for (const auto& label : schema.value("choiceLabels").toMap())
                            std::fprintf(stderr, "Video Capture device choice: %s\n",
                                         qPrintable(label.toString()));
                }
                if (parser.isSet(capture_opt)) {
                    QString device;
                    for (const auto& field : document.sourceSettingsSchema(type)) {
                        const auto schema = field.toMap();
                        if (schema.value("key") != QLatin1String("device"))
                            continue;
                        const auto labels = schema.value("choiceLabels").toMap();
                        for (auto it = labels.cbegin(); it != labels.cend(); ++it)
                            if (it.value().toString().contains("Game Capture 4K60 Pro MK.2"))
                                device = it.key();
                    }
                    if (device.isEmpty() ||
                        !QMetaObject::invokeMethod(settings, "setValue",
                                                   Q_ARG(QVariant, QStringLiteral("device")),
                                                   Q_ARG(QVariant, device)) ||
                        !QMetaObject::invokeMethod(settings, "setValue",
                                                   Q_ARG(QVariant, QStringLiteral("resolution")),
                                                   Q_ARG(QVariant, QStringLiteral("1920x1080"))) ||
                        !QMetaObject::invokeMethod(settings, "setValue",
                                                   Q_ARG(QVariant, QStringLiteral("frameRate")),
                                                   Q_ARG(QVariant, QStringLiteral("Auto"))) ||
                        !click(item("sourceSettingsOkButton")) ||
                        !click(item("sourceSettingsButton")) || !settings->isVisible())
                        return fail("Elgato selection/apply/reopen failed");
                    const auto key = settings->property("previewKey").toString();
                    bool pixels = false;
                    auto* live = item("sourceSettingsLive");
                    for (int attempt = 0; attempt < 250 && (!pixels || !live || !live->isVisible());
                         ++attempt) {
                        settle();
                        const auto frame = preview.snapshot(key);
                        if (frame.isNull())
                            continue;
                        const auto first = frame.pixel(0, 0);
                        for (int y = 0; y < frame.height() && !pixels; y += 31)
                            for (int x = 0; x < frame.width() && !pixels; x += 31)
                                pixels = frame.pixel(x, y) != first;
                    }
                    if (!pixels || !live || !live->isVisible()) {
                        const auto frame = preview.snapshot(key);
                        std::fprintf(stderr,
                                     "Elgato UI key=%s pixels=%d visible=%d frame=%dx%d caption=%s "
                                     "stats=%s\n",
                                     qPrintable(key), pixels, live && live->isVisible(),
                                     frame.width(), frame.height(),
                                     qPrintable(preview.caption(key)),
                                     QJsonDocument::fromVariant(preview.captureStats())
                                         .toJson(QJsonDocument::Compact)
                                         .constData());
                        if (parser.isSet(shot_opt))
                            window->grabWindow().save(parser.value(shot_opt) + "-failure.png");
                        return fail("Elgato live picture did not reach the settings UI");
                    }
                    std::fprintf(stderr, "Elgato UI select/apply/live picture: PASS\n");
                }
                if (parser.isSet(shot_opt) &&
                    !window->grabWindow().save(parser.value(shot_opt) + "-capture.png"))
                    return fail("Capture settings screenshot failed");
            }
            if (!click(item("sourceSettingsCancelButton")) || settings->isVisible())
                return fail("Source settings could not be closed");
            document.removeSourceAndUses(sourceId);
            settle();
            std::fprintf(stderr, "Source dialog select/create/settings: %s PASS\n",
                         qPrintable(type));
            ++index;
        }
        auto* timer = new QTimer(&app);
        QObject::connect(
            timer, &QTimer::timeout, &app,
            [&, attempts = 0, phase = 0, recorded_ticks = 0,
             recordPath =
                 checkCollections.path() + QStringLiteral("/Workspace-recording.mp4")]() mutable {
                const auto image = preview.snapshot({});
                const bool pixels =
                    !image.isNull() &&
                    image.pixelColor(image.width() / 2, image.height() / 2) == QColor("#3b82f6");
                ++attempts;
                if (attempts > 200) {
                    std::fprintf(stderr, "Windows workspace recording smoke: timed out\n");
                    app.exit(1);
                    return;
                }
                if (attempts < 10 || (!pixels && attempts < 150))
                    return;
                const bool passed = preview.rendererAttached() && pixels &&
                                    qobject_cast<QQuickWindow*>(engine.rootObjects().first());
                if (!passed) {
                    app.exit(1);
                    return;
                }
                if (phase == 0) {
                    if (parser.isSet(shot_opt) &&
                        !qobject_cast<QQuickWindow*>(engine.rootObjects().first())
                             ->grabWindow()
                             .save(parser.value(shot_opt))) {
                        app.exit(1);
                        return;
                    }
                    const auto target = document.recordingEncodeId();
                    if (target.isEmpty()) {
                        std::fprintf(stderr,
                                     "Windows workspace AAC recording target unavailable\n");
                        app.exit(1);
                        return;
                    }
                    const auto canvasId = QString::fromStdString(
                        document.projectForBindings().canvases.front().id.to_string());
                    document.setCanvasSize(canvasId, 64, 64);
                    document.setCanvasFps(canvasId, 30, 1);
                    preview.startRecording(target, recordPath);
                    phase = 1;
                    return;
                }
                if (preview.recordingPending())
                    return;
                if (phase == 1) {
                    if (!preview.recording()) {
                        app.exit(1);
                        return;
                    }
                    if (++recorded_ticks < 5)
                        return;
                    preview.stopRecording(document.recordingEncodeId());
                    phase = 2;
                    return;
                }
                const bool recorded = !preview.recording() && QFileInfo(recordPath).size() > 1000;
                std::fprintf(stderr,
                             "Windows workspace save/reopen/render/AAC recording smoke: %s\n",
                             recorded ? "PASS" : "FAIL");
                app.exit(recorded ? 0 : 1);
            });
        timer->start(100);
    }
    return app.exec();
}
