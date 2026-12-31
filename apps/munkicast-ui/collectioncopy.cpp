// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Copying a scene collection into the project or out of it, with the files it uses or without.
//
// The original is only read. The copy's project.json is written last, so half a copy is never taken
// for a collection, and one that is stopped or fails is removed.

#include "document.hpp"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocale>
#include <QCoreApplication>
#include <QPointer>
#include <QThreadPool>
#include <QUrl>

#include <ldoc/project.hpp>
#include <ldoc/project_io.hpp>

namespace munkicast::ui {
namespace {
namespace fs = std::filesystem;

/// What is made with a collection rather than part of it, and what is written afresh.
bool left_behind(const std::string& top) {
    static const std::set<std::string> names{".munkicast", "project.json", "assets.json", "scenes",
                                             "CacheMedia", "Recordings",   "Exports"};
    return names.contains(top);
}

struct Plan {
    std::vector<std::pair<fs::path, fs::path>> files; ///< from, to
    std::vector<ldoc::Graphic> graphics;              ///< the ones that name a file that moves
    std::uintmax_t bytes = 0;
    int media = 0; ///< how many of the files are media from outside the collection
    std::uintmax_t media_bytes = 0;
    QStringList missing;
    QStringList pages; ///< web pages on this computer, which need the files around them
};

using Move = std::function<void(std::string&)>;

/// Everything in a collection that names a file, but for plug-ins, which are installed.
void each_file(ldoc::Project& project, QStringList& pages, const Move& move) {
    const auto text = [](ldoc::ParamMap& in, std::string_view key) -> std::string* {
        const auto it = in.find(key);
        return it == in.end() ? nullptr : std::get_if<std::string>(&it->second);
    };
    const auto effects = [&](std::vector<ldoc::Effect>& all) {
        for (auto& e : all)
            if (auto* path = text(e.params, "path"); path && e.type != "filter.vst")
                move(*path);
    };
    for (auto& source : project.sources) {
        effects(source.effects);
        if (source.type == "source.media" || source.type == "source.image") {
            if (auto* path = text(source.settings, source.type == "source.media" ? "localFile" : "file"))
                move(*path);
        } else if (source.type == "source.slideshow" || source.type == "source.playlist") {
            if (auto* list = text(source.settings, "files")) {
                auto all = QString::fromStdString(*list).split('\n');
                for (auto& line : all) {
                    auto path = line.toStdString();
                    move(path);
                    line = QString::fromStdString(path);
                }
                *list = all.join('\n').toStdString();
            }
        } else if (source.type == "source.browser") {
            if (auto* url = text(source.settings, "url"); url && url->starts_with("file:"))
                pages << QUrl(QString::fromStdString(*url)).toLocalFile();
        } else if (source.type == "source.graphic") {
            if (auto* values = text(source.settings, "fields")) {
                auto json = QJsonDocument::fromJson(QByteArray::fromStdString(*values)).object();
                bool moved = false;
                for (auto it = json.begin(); it != json.end(); ++it) {
                    const auto was = it.value().toString().toStdString();
                    // Text that happens to begin like a path is text.
                    std::error_code ec;
                    if (!fs::path{was}.is_absolute() || !fs::is_regular_file(was, ec))
                        continue;
                    auto path = was;
                    move(path);
                    if (path != was) {
                        it.value() = QString::fromStdString(path);
                        moved = true;
                    }
                }
                if (moved)
                    *values = QJsonDocument(json).toJson(QJsonDocument::Compact).toStdString();
            }
        }
    }
    for (auto& scene : project.scenes) {
        effects(scene.effects);
        ldoc::visit(scene.roots, [&](ldoc::Node& node) { effects(node.effects); });
    }
}

/// What a copy of `project` takes, and point it at where the files will be. Asks the disks, which
/// may be slow ones.
Plan plan(ldoc::Project& project, const fs::path& source, const fs::path& target, bool media) {
    Plan out;
    std::error_code ec;
    std::set<QString> taken;
    const auto key = [](const fs::path& path) { return QString::fromStdString(path.generic_string()).toLower(); };
    for (fs::recursive_directory_iterator it(source, ec), end; !ec && it != end; it.increment(ec)) {
        if (it.depth() == 0 && left_behind(it->path().filename().string())) {
            it.disable_recursion_pending();
            continue;
        }
        std::error_code none;
        if (!it->is_regular_file(none))
            continue;
        const auto to = target / it->path().lexically_relative(source);
        out.files.emplace_back(it->path(), to);
        out.bytes += it->file_size(none);
        taken.insert(key(to));
    }
    std::map<std::string, std::string> moved;
    const auto move = [&](std::string& path) {
        const fs::path from{path};
        if (path.empty() || !from.is_absolute())
            return;
        if (const auto known = moved.find(path); known != moved.end()) {
            path = known->second;
            return;
        }
        const auto was = path;
        std::error_code none;
        const auto inside = from.lexically_normal().lexically_relative(source.lexically_normal());
        if (!inside.empty() && *inside.begin() != ".." && !left_behind(inside.begin()->string())) {
            path = (target / inside).generic_string();
        } else if (!fs::is_regular_file(from, none)) {
            out.missing << QString::fromStdString(path);
        } else {
            ++out.media;
            const auto size = fs::file_size(from, none);
            out.media_bytes += size;
            if (media) {
                auto to = target / "SourceMedia" / from.filename();
                for (int n = 2; taken.contains(key(to)); ++n)
                    to = target / "SourceMedia" /
                         (from.stem().string() + " (" + std::to_string(n) + ")" + from.extension().string());
                taken.insert(key(to));
                out.files.emplace_back(from, to);
                out.bytes += size;
                path = to.generic_string();
            }
        }
        moved[was] = path;
    };
    each_file(project, out.pages, move);
    for (const auto& ref : project.graphics) {
        auto graphic = ldoc::load_graphic(source, ref.id);
        if (!graphic)
            continue;
        const auto before = *graphic;
        for (auto& font : graphic->fonts)
            move(font.file);
        for (auto& layer : graphic->layers)
            if (layer.kind == ldoc::LayerKind::Image)
                move(layer.source);
        for (auto& field : graphic->fields)
            if (field.type == "image")
                move(field.value);
        if (*graphic != before)
            out.graphics.push_back(std::move(*graphic));
    }
    out.missing.removeDuplicates();
    out.pages.removeDuplicates();
    return out;
}

/// Nothing when it went well.
QString copy_file(const fs::path& from, const fs::path& to, const std::stop_token& stop,
                  const std::function<void(qint64)>& moved) {
    const auto name = QString::fromStdString(from.string());
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    QFile in(name), out(QString::fromStdString(to.string()));
    if (!in.open(QIODevice::ReadOnly))
        return Document::tr("%1 could not be read: %2").arg(name, in.errorString());
    if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return Document::tr("%1 could not be written: %2").arg(out.fileName(), out.errorString());
    std::vector<char> block(4 * 1024 * 1024);
    for (;;) {
        if (stop.stop_requested())
            return Document::tr("stopped");
        const auto n = in.read(block.data(), qint64(block.size()));
        if (n < 0)
            return Document::tr("%1 could not be read: %2").arg(name, in.errorString());
        if (n == 0)
            break;
        if (out.write(block.data(), n) != n)
            return Document::tr("%1 could not be written: %2").arg(out.fileName(), out.errorString());
        moved(n);
    }
    out.setPermissions(in.permissions() | QFile::WriteOwner);
    if (!out.flush() || out.size() != in.size())
        return Document::tr("%1 could not be written: %2").arg(out.fileName(), out.errorString());
    out.setFileTime(QFileInfo(name).lastModified(), QFileDevice::FileModificationTime);
    return {};
}

} // namespace

std::optional<ldoc::Project> Document::readCollection(const QString& path) {
    if (path == projectDirectory())
        return session_->project();
    auto opened = lsession::LocalSession::open(fs::path{path.toStdString()});
    if (opened)
        return (*opened)->project();
    emit notice(QString::fromStdString(opened.error()));
    return std::nullopt;
}

void Document::measureCollection(const QString& path) {
    auto project = readCollection(path);
    if (!project)
        return;
    QThreadPool::globalInstance()->start([self = QPointer(this), path,
                                          project = std::move(*project)]() mutable {
        const auto found = plan(project, path.toStdString(), path.toStdString(), false);
        const auto size = [](std::uintmax_t bytes) { return QLocale().formattedDataSize(qint64(bytes)); };
        const QVariantMap said{{"path", path},
                               {"own", size(found.bytes)},
                               {"media", found.media},
                               {"mediaSize", size(found.media_bytes)},
                               {"missing", found.missing},
                               {"pages", found.pages}};
        QMetaObject::invokeMethod(
            qApp,
            [self, said] {
                if (self)
                    emit self->collectionMeasured(said);
            },
            Qt::QueuedConnection);
    });
}

bool Document::copyCollectionTo(const QString& from, const QString& name, const QString& folder,
                                bool media) {
    if (!collection_copy_.isEmpty())
        return false;
    if (live_) {
        emit notice(tr("Stop recording and streaming before copying a scene collection."));
        return false;
    }
    if (folder.isEmpty() && !hasProject()) {
        emit notice(tr("No project is open."));
        return false;
    }
    const auto target = newCollectionPath(name, folder);
    if (!target || (from == projectDirectory() && !saveCurrentCollection()))
        return false;
    auto project = readCollection(from);
    if (!project)
        return false;
    const fs::path source{from.toStdString()};
    if (const auto below = target->lexically_normal().lexically_relative(source.lexically_normal());
        !below.empty() && *below.begin() != "..") {
        emit notice(tr("A copy cannot be made inside the scene collection itself."));
        return false;
    }
    project->id = ldoc::Id::generate();
    project->name = name.trimmed().toStdString();
    collection_copy_ = {{"name", name.trimmed()}, {"file", QString{}}, {"progress", 0.0}};
    emit collectionCopyChanged();
    copying_ = std::jthread([this, from, source, target = *target, media,
                             project = std::move(*project)](const std::stop_token& stop) mutable {
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        const bool made = fs::create_directory(target, ec);
        QString wrong, said;
        if (!made)
            wrong = tr("%1 could not be made: %2")
                        .arg(QString::fromStdString(target.string()),
                             ec ? QString::fromStdString(ec.message()) : tr("it is there already"));
        else
            wrong = [&]() -> QString {
                const auto all = plan(project, source, target, media);
                if (const auto room = fs::space(target, ec); !ec && room.available < all.bytes)
                    return tr("there is not enough room: %1 is needed and %2 is free")
                        .arg(QLocale().formattedDataSize(qint64(all.bytes)),
                             QLocale().formattedDataSize(qint64(room.available)));
                std::uintmax_t done = 0;
                QElapsedTimer told;
                told.start();
                for (const auto& [file, to] : all.files)
                    if (const auto bad = copy_file(file, to, stop, [&](qint64 n) {
                            done += std::uintmax_t(n);
                            if (told.elapsed() < 100)
                                return;
                            told.restart();
                            QMetaObject::invokeMethod(
                                this,
                                [this, name = QString::fromStdString(file.filename().string()),
                                 part = double(done) / double(std::max<std::uintmax_t>(all.bytes, 1))] {
                                    collection_copy_["file"] = name;
                                    collection_copy_["progress"] = part;
                                    emit collectionCopyChanged();
                                },
                                Qt::QueuedConnection);
                        });
                        !bad.isEmpty())
                        return bad;
                for (const auto& graphic : all.graphics) {
                    const auto ref = std::ranges::find(project.graphics, graphic.id, &ldoc::SubdocRef::id);
                    fs::create_directories(ldoc::graphic_file(target, graphic.id).parent_path(), ec);
                    if (const auto saved = ldoc::save_graphic(target, graphic, ref->generation); !saved)
                        return QString::fromStdString(saved.error());
                }
                if (stop.stop_requested())
                    return tr("stopped");
                if (const auto created = ldoc::create_project(project, target); !created)
                    return QString::fromStdString(created.error());
                if (!all.missing.isEmpty())
                    said += tr("\n\nNot found, so still named where they were:\n%1").arg(all.missing.join('\n'));
                if (media && !all.pages.isEmpty())
                    said += tr("\n\nWeb pages on this computer, left where they are because they need the "
                               "files around them:\n%1").arg(all.pages.join('\n'));
                return {};
            }();
        if (made && !wrong.isEmpty())
            fs::remove_all(target, ec);
        QMetaObject::invokeMethod(
            this,
            [this, from, wrong, said, stopped = stop.stop_requested(),
             path = QString::fromStdString(target.string())] {
                const auto name = collection_copy_["name"].toString();
                collection_copy_.clear();
                emit collectionCopyChanged();
                if (!wrong.isEmpty()) {
                    emit notice(stopped ? tr("“%1” was not made.").arg(name)
                                        : tr("“%1” was not made: %2").arg(name, wrong));
                    emit collectionCopied({});
                    return;
                }
                collection_items_.append(QVariantMap{{"name", name}, {"path", path}});
                // The project's encoders get the same canvases in it as in the original.
                if (auto wired = flow_["collections"].toObject();
                    hasProject() && flow_error_.isEmpty() && wired.contains(flowKey(from))) {
                    wired[flowKey(path)] = wired[flowKey(from)];
                    flow_["collections"] = wired;
                    writeFlow();
                }
                rememberCollection();
                collection_report_ = tr("“%1” is in %2.").arg(name, path) + said;
                emit collectionsChanged();
                emit collectionCopied(path);
            },
            Qt::QueuedConnection);
    });
    return true;
}

void Document::cancelCollectionCopy() { copying_.request_stop(); }

} // namespace munkicast::ui
