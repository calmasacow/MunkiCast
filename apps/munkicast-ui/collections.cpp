// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "document.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDesktopServices>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUrl>
#include <expected>
#include <ranges>
#include <ldoc/command.hpp>
#include <ldoc/project.hpp>
#include <ldoc/project_io.hpp>
#include <limport/obs.hpp>

namespace munkicast::ui {
namespace {
namespace fs = std::filesystem;
fs::path collectionRoot;
/// Where they went before there were projects: a folder nobody chose.
fs::path machineRoot;
QString catalogPath;

std::expected<QJsonObject, QString> readCatalog() {
    QFile file(catalogPath);
    if (!file.exists())
        return QJsonObject{{"version", 1}, {"collections", QJsonArray{}}};
    if (!file.open(QIODevice::ReadOnly) || file.size() > 1024 * 1024)
        return std::unexpected(QStringLiteral("Cannot read collection catalog."));
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject() ||
        doc.object().value("version").toInt() != 1 || !doc.object()["collections"].isArray())
        return std::unexpected(
            QStringLiteral("Collection catalog is invalid; it was not changed."));
    for (const auto& entry : doc.object()["collections"].toArray()) {
        const auto item = entry.toObject();
        if (!item["name"].isString() || !item["path"].isString() ||
            !QFileInfo(item["path"].toString()).isAbsolute())
            return std::unexpected(QStringLiteral("Invalid collection catalog entry."));
    }
    return doc.object();
}

bool validName(const QString& name) {
    return !name.trimmed().isEmpty() && name.size() <= 128 && !name.contains(QChar::Null) &&
           !name.contains('\n') && !name.contains('\r');
}

fs::path freshPath() {
    return collectionRoot / (ldoc::Id::generate().to_string() + ".munkicast");
}

/// Whether it is in a project's folder, this one's or another's, which may be gone by now.
bool in_some_project(const fs::path& path) {
    if (path.parent_path() != ldoc::collections_dir(path.parent_path().parent_path()))
        return false;
    const auto dir = path.parent_path().parent_path();
    static std::map<fs::path, bool> known;
    const auto it = known.find(dir);
    if (it != known.end())
        return it->second;
    std::error_code ec;
    return known[dir] = ldoc::is_project(dir) || !fs::exists(dir, ec);
}

// The project writer owns model files. Companion files retain their relative layout; session
// state must never be copied into a second project. No source directory is modified.
std::expected<void, std::string> copyCollection(const ldoc::Project& project,
                                                const fs::path& source, const fs::path& target) {
    if (target.empty() || !target.is_absolute())
        return std::unexpected("Choose an absolute destination path.");
    std::error_code ec;
    if (fs::exists(target, ec) || ec)
        return std::unexpected("Destination already exists or cannot be checked.");
    if (!source.empty()) {
        const auto from = fs::weakly_canonical(source, ec);
        if (ec)
            return std::unexpected(ec.message());
        const auto to = fs::weakly_canonical(target, ec);
        if (ec)
            return std::unexpected(ec.message());
        const auto relative = to.lexically_relative(from);
        if (!relative.empty() && *relative.begin() != "..")
            return std::unexpected("Destination cannot be inside the current collection.");
    }
    fs::create_directories(target.parent_path(), ec);
    if (ec || !fs::create_directory(target, ec))
        return std::unexpected("Cannot create new destination: " + ec.message());
    const auto created = ldoc::create_project(project, target);
    if (!created) {
        fs::remove_all(target, ec);
        return std::unexpected(created.error());
    }
    if (!source.empty()) {
        fs::directory_iterator entries(source, ec);
        if (!ec) {
            const fs::directory_iterator end;
            while (entries != end && !ec) {
                const auto name = entries->path().filename();
                if (name != ".munkicast" && name != "project.json" && name != "assets.json" &&
                    name != "scenes")
                    fs::copy(entries->path(), target / name,
                             fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
                if (!ec)
                    entries.increment(ec);
            }
        }
    }
    if (ec) {
        const auto why = ec.message();
        fs::remove_all(target, ec);
        return std::unexpected("Could not copy collection files: " + why);
    }
    return {};
}
} // namespace

void Document::useCollectionRoot(fs::path root) {
    collectionRoot = std::move(root);
    // The catalogue follows the root: a project's collections are listed from the project,
    // not from a machine-wide pile that would mix two projects' shows together.
    initCollections();
}

void Document::configureCollections(fs::path root, fs::path catalog) {
    collectionRoot = machineRoot = std::move(root);
    catalogPath = QString::fromStdString(catalog.string());
}

fs::path Document::lastCollection() {
    const auto catalog = readCatalog();
    if (!catalog)
        return {};
    const fs::path path = catalog->value("last").toString().toStdString();
    std::error_code ec;
    return !path.empty() && fs::is_regular_file(path / "project.json", ec) && !ec ? path
                                                                                  : fs::path{};
}

void Document::initCollections() {
    if (catalogPath.isEmpty())
        return;
    const auto catalog = readCatalog();
    if (!catalog) {
        collection_catalog_error_ = catalog.error();
        QMetaObject::invokeMethod(
            this, [this] { emit notice(collection_catalog_error_); }, Qt::QueuedConnection);
        return;
    }
    collection_items_ = catalog->value("collections").toArray().toVariantList();
    // A project brought from elsewhere has collections this computer has not opened yet.
    if (hasProject())
        for (const auto& dir : ldoc::project_collections(fs::path{project_dir_.toStdString()})) {
            const auto path = QString::fromStdString(dir.string());
            if (std::ranges::any_of(collection_items_, [&](const QVariant& entry) {
                    return entry.toMap()["path"] == path;
                }))
                continue;
            QFile file(path + "/project.json");
            if (file.open(QIODevice::ReadOnly))
                collection_items_.append(QVariantMap{
                    {"name", QJsonDocument::fromJson(file.readAll())["name"].toString()}, {"path", path}});
        }
    if (!session_->path().empty())
        rememberCollection();
}

QVariantList Document::collections() const {
    QVariantList out;
    std::ranges::copy_if(collection_items_, std::back_inserter(out), [&](const QVariant& entry) {
        return !hasProject() || inProject(entry.toMap()["path"].toString().toStdString());
    });
    return out;
}

QVariantList Document::globalCollections() const {
    QVariantList out;
    std::ranges::copy_if(collection_items_, std::back_inserter(out), [&](const QVariant& entry) {
        return !in_some_project(entry.toMap()["path"].toString().toStdString());
    });
    return out;
}

QString Document::collectionFolder() const {
    const auto chosen = [](const fs::path& path) {
        return !path.empty() && path.parent_path() != machineRoot && !in_some_project(path);
    };
    if (chosen(session_->path()))
        return QString::fromStdString(session_->path().parent_path().string());
    const auto all = globalCollections();
    for (const auto& entry : all | std::views::reverse)
        if (const fs::path path{entry.toMap()["path"].toString().toStdString()}; chosen(path))
            return QString::fromStdString(path.parent_path().string());
    return QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
}

std::optional<fs::path> Document::newCollectionPath(const QString& name, const QString& folder) {
    const auto clean = name.trimmed();
    if (!validName(clean)) {
        emit notice(QStringLiteral("Enter a collection name (1–128 characters)."));
        return std::nullopt;
    }
    if (folder.isEmpty())
        return freshPath();
    if (!QDir::isAbsolutePath(folder)) {
        emit notice(tr("Choose a folder for the scene collection."));
        return std::nullopt;
    }
    // Named for whoever looks in that folder, in a way every system can write.
    static const QRegularExpression unsafe(QStringLiteral(R"([\\/:*?"<>|\x00-\x1f]|[. ]+$)"));
    auto file = clean;
    file.replace(unsafe, QStringLiteral("_"));
    const auto path = QDir(folder).filePath(file + ".munkicast");
    if (QFileInfo::exists(path)) {
        emit notice(tr("There is already a “%1” in %2.").arg(QFileInfo(path).fileName(), folder));
        return std::nullopt;
    }
    return fs::path{path.toStdString()};
}

/// The project's go into it as it is opened.
ldoc::Project Document::withoutEncoders(ldoc::Project project) const {
    if (hasProject() && flow_.contains("encoders")) {
        project.outputs.clear();
        project.encodes.clear();
        project.audio_encodes.clear();
    }
    return project;
}

bool Document::rememberCollection() {
    keepFlow();
    if (!collection_catalog_error_.isEmpty()) {
        emit notice(collection_catalog_error_);
        return false;
    }
    if (catalogPath.isEmpty())
        return true;
    auto items = collection_items_;
    const auto path = QString::fromStdString(session_->path().string());
    bool found = false;
    for (auto& entry : items) {
        auto item = entry.toMap();
        if (item["path"] == path) {
            item["name"] = projectName();
            entry = item;
            found = true;
        }
    }
    if (!path.isEmpty() && !found)
        items.append(QVariantMap{{"name", projectName()}, {"path", path}});
    QSaveFile file(catalogPath);
    const auto bytes =
        QJsonDocument(QJsonObject{{"version", 1},
                                  {"last", path},
                                  {"collections", QJsonArray::fromVariantList(items)}})
            .toJson();
    if (!QDir().mkpath(QFileInfo(catalogPath).absolutePath()) || !file.open(QIODevice::WriteOnly) ||
        file.write(bytes) != bytes.size() || !file.commit()) {
        emit notice(QStringLiteral(
            "Could not save collection catalog. Current project remains available."));
        return false;
    }
    collection_items_ = items;
    emit collectionsChanged();
    return true;
}

void Document::installSession(std::unique_ptr<lsession::Session> session) {
    autosave_.stop();
    if (session_)
        session_->wait_for_save();
    keepFlow();
    applyFlow(*session);
    session_ = std::move(session);
    selected_scene_.clear();
    selected_node_.clear();
    also_selected_.clear();
    selection_anchor_.clear();
    current_canvas_.clear();
    copied_nodes_.clear();
    copied_scene_.reset();
    copied_transform_.reset();
    session_->set_notice_handler([this](ldoc::Severity, const std::string& text) {
        emit notice(QString::fromStdString(text));
    });
    session_->subscribe([this](const lsession::Change&) { rebuild(); });
    rebuild();
    emit canvasChanged();
    // After rebuild(), so anything that reacts by reading the project sees the new one.
    emit projectOpened(session_->path().empty()
                           ? QString{}
                           : QString::fromStdString(session_->path().string()));
    rememberCollection();
}

bool Document::saveCurrentCollection() {
    if (live_) {
        emit notice(QStringLiteral("Stop recording and streaming before switching collections."));
        return false;
    }
    if (!collection_catalog_error_.isEmpty()) {
        emit notice(collection_catalog_error_);
        return false;
    }
    if (session_->path().empty()) {
        const auto path = freshPath();
        const auto copied = copyCollection(session_->project(), {}, path);
        if (!copied) {
            emit notice(QString::fromStdString(copied.error()));
            return false;
        }
        auto created = lsession::LocalSession::open(path);
        if (!created) {
            emit notice(QString::fromStdString(created.error()));
            return false;
        }
        installSession(std::move(*created));
    } else {
        const auto saved = session_->save();
        if (!saved) {
            emit notice(QString::fromStdString(saved.error()));
            return false;
        }
    }
    return rememberCollection();
}

bool Document::leaveCollection() {
    return (session_->path().empty() && !session_->can_undo() && !live_) || saveCurrentCollection();
}

bool Document::openCollection(const QString& path) {
    const fs::path target = path.toStdString();
    std::error_code ec;
    if (!session_->path().empty() && fs::equivalent(target, session_->path(), ec) && !ec)
        return true;
    auto opened = lsession::LocalSession::open(target);
    if (!opened) {
        emit notice(QString::fromStdString(opened.error()));
        return false;
    }
    if (!leaveCollection())
        return false;
    installSession(std::move(*opened));
    collection_report_.clear();
    // The project remembers which collection was open, so reopening the project
    // comes back to the show that was being worked on rather than to whichever sorts first.
    noteOpenCollection();
    emit collectionsChanged();
    return true;
}

bool Document::createCollection(const QString& name, bool duplicate, const QString& folder) {
    const auto clean = name.trimmed();
    const auto path = newCollectionPath(name, folder);
    if (!path || !(duplicate ? saveCurrentCollection() : leaveCollection()))
        return false;
    auto project = withoutEncoders(duplicate ? session_->project() : studioProject(clean.toStdString()));
    project.name = clean.toStdString();
    project.id = ldoc::Id::generate();
    const auto target = *path;
    const auto copied = copyCollection(project, duplicate ? session_->path() : fs::path{}, target);
    if (!copied) {
        emit notice(QString::fromStdString(copied.error()));
        return false;
    }
    return openCollection(QString::fromStdString(target.string()));
}

bool Document::renameCollection(const QString& name) {
    const auto clean = name.trimmed();
    if (!validName(clean)) {
        emit notice(QStringLiteral("Enter a collection name (1–128 characters)."));
        return false;
    }
    // An unsaved collection gets its folder first: saving it installs a new session, which
    // would drop the rename from the undo history if the rename came first.
    if (session_->path().empty() && !saveCurrentCollection())
        return false;
    run(ldoc::SetProjectName{clean.toStdString()});
    return saveCurrentCollection();
}

bool Document::renameCollectionAt(const QString& path, const QString& name) {
    if (path == projectDirectory())
        return renameCollection(name);
    const auto clean = name.trimmed();
    if (!validName(clean)) {
        emit notice(QStringLiteral("Enter a collection name (1–128 characters)."));
        return false;
    }
    auto opened = lsession::LocalSession::open(fs::path{path.toStdString()});
    if (!opened) {
        emit notice(QString::fromStdString(opened.error()));
        return false;
    }
    if (const auto named = (*opened)->run(ldoc::SetProjectName{clean.toStdString()}); !named) {
        emit notice(QString::fromStdString(named.error()));
        return false;
    }
    if (const auto saved = (*opened)->save(); !saved) {
        emit notice(QString::fromStdString(saved.error()));
        return false;
    }
    for (auto& entry : collection_items_)
        if (auto item = entry.toMap(); item["path"] == path) {
            item["name"] = clean;
            entry = item;
        }
    return rememberCollection();
}

bool Document::addCollection(const QString& path) {
    const auto at = QDir::cleanPath(path);
    const auto project = readCollection(at);
    if (!project)
        return false;
    if (in_some_project(fs::path{at.toStdString()})) {
        emit notice(tr("That one belongs to a project. Open the project, and make it global from there."));
        return false;
    }
    if (std::ranges::none_of(collection_items_,
                             [&](const QVariant& entry) { return entry.toMap()["path"] == at; }))
        collection_items_.append(
            QVariantMap{{"name", QString::fromStdString(project->name)}, {"path", at}});
    return rememberCollection();
}

bool Document::forgetCollection(const QString& path) {
    if (path == projectDirectory()) {
        emit notice(tr("The open scene collection stays in the list. Open another one first."));
        return false;
    }
    collection_items_.removeIf([&](const QVariant& entry) { return entry.toMap()["path"] == path; });
    return rememberCollection();
}

bool Document::removeCollectionAt(const QString& path) {
    if (path == projectDirectory())
        return removeCollection();
    // Opened and closed again: one that another program has open is not taken from under it.
    if (!readCollection(path))
        return false;
    QString trashed;
    if (!QFile::moveToTrash(path, &trashed)) {
        emit notice(tr("“%1” could not be moved to the Trash.").arg(path));
        return false;
    }
    if (!forgetCollection(path))
        return false;
    emit notice(QStringLiteral("Collection moved to Trash: %1").arg(trashed));
    return true;
}

bool Document::removeCollection() {
    if (!saveCurrentCollection())
        return false;
    const auto path = QString::fromStdString(session_->path().string());
    QString trashed;
    if (!QFile::moveToTrash(path, &trashed)) {
        emit notice(QStringLiteral("Could not move collection to Trash; collection remains open."));
        return false;
    }
    collection_items_.removeIf([&](const QVariant& entry) { return entry.toMap()["path"] == path; });
    // Reuse a remaining collection so switching cannot save a new Untitled replacement.
    std::unique_ptr<lsession::Session> next;
    const auto remaining = collections();
    for (const auto& entry : remaining) {
        auto opened = lsession::LocalSession::open(entry.toMap().value("path").toString().toStdString());
        if (opened) {
            next = std::move(*opened);
            break;
        }
    }
    const bool another = next != nullptr;
    installSession(another ? std::move(next)
                           : lsession::LocalSession::in_memory(withoutEncoders(studioProject("Untitled"))));
    // A project always has one.
    if (hasProject() && !another && !saveCurrentCollection())
        return false;
    noteOpenCollection();
    emit notice(QStringLiteral("Collection moved to Trash: %1").arg(trashed));
    return true;
}

bool Document::importCollection(const QString& path, bool obs, const QString& name, int width,
                                int height, int fpsNum, int fpsDen, const QString& folder) {
    const auto clean = name.trimmed();
    const auto where = newCollectionPath(name, folder);
    if (!where || !saveCurrentCollection())
        return false;
    const auto target = *where;
    QString report;
    if (obs) {
        const auto imported =
            limport::import_obs(path.toStdString(), target, {width, height, {fpsNum, fpsDen}});
        if (!imported) {
            emit notice(QString::fromStdString(imported.error()));
            return false;
        }
        QFile file(QString::fromStdString((target / "obs-import-report.md").string()));
        if (file.open(QIODevice::ReadOnly))
            report = QString::fromUtf8(file.readAll());
    } else {
        const fs::path source = path.toStdString();
        std::error_code ec;
        if (!session_->path().empty() && fs::equivalent(source, session_->path(), ec) && !ec) {
            if (!createCollection(clean, true, folder))
                return false;
            return true;
        }
        auto opened = lsession::LocalSession::open(source);
        if (!opened) {
            emit notice(QString::fromStdString(opened.error()));
            return false;
        }
        auto project = (*opened)->project();
        project.id = ldoc::Id::generate();
        project.name = clean.toStdString();
        const auto copied = copyCollection(project, source, target);
        if (!copied) {
            emit notice(QString::fromStdString(copied.error()));
            return false;
        }
    }
    if (!openCollection(QString::fromStdString(target.string())) || !renameCollection(clean))
        return false;
    collection_report_ = report.isEmpty() ? QStringLiteral("Native collection imported.") : report;
    emit collectionsChanged();
    return true;
}

bool Document::exportCollection(const QString& path, bool obs) {
    if (!saveCurrentCollection())
        return false;
    if (obs) {
        const auto result =
            limport::export_obs(session_->project(), session_->path(), path.toStdString());
        if (!result) {
            emit notice(QString::fromStdString(result.error()));
            return false;
        }
        collection_report_ = QString::fromStdString(*result);
    } else {
        const auto result =
            copyCollection(session_->project(), session_->path(), path.toStdString());
        if (!result) {
            emit notice(QString::fromStdString(result.error()));
            return false;
        }
        collection_report_ =
            QStringLiteral(
                "Native collection exported to %1.\nCompanion files copied; absolute external "
                "media references remain external. Credentials stay in the secret store.")
                .arg(path);
    }
    emit collectionsChanged();
    emit notice(QStringLiteral("Collection exported to %1").arg(path));
    return true;
}
bool Document::showProjectFolder() {
    const QString dir = projectDirectory();
    if (dir.isEmpty()) {
        emit notice(QStringLiteral("This project has never been saved, so it has no folder yet."));
        return false;
    }
    // The desktop's own handler, not a file manager named here: which one is installed is the
    // operator's business, and the portal already knows.
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(dir))) {
        emit notice(QStringLiteral("Could not open %1.").arg(dir));
        return false;
    }
    return true;
}

} // namespace munkicast::ui
