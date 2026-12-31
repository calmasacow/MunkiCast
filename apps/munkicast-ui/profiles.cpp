// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Profiles, and what a project keeps of the Encoder Flow page.
//
//   A profile, on this computer: where it streams to -- service, server, the name of the key.
//   A project, in its folder: the encoders, the recorders and the replay buffer, and what is
//   connected to what: each profile's destinations to encoders, each collection's canvases too.
//   A scene collection: canvases, scenes and sources.
//
// The open collection's document still holds a working copy of all of it, because that is what the
// renderer, the graph and undo work on. It is put together as a collection is opened and taken
// apart again as it is saved, whether it is the project's own or a global one. Without a project a
// collection is left as it is.
//
// Stream keys are not here. A destination names its key in the system's own store, and so does this.

#include "document.hpp"

#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <algorithm>
#include <ldoc/command.hpp>
#include <ldoc/json.hpp>
#include <ldoc/project.hpp>

namespace munkicast::ui {
namespace {
namespace fs = std::filesystem;
QString profilesPath;
/// What document.cpp notes in a collection: that its recorders say whether they are armed, and that
/// its Encoder Flow page has been arranged.
constexpr const char* kRecordersArmed = "recorders.arming";
constexpr const char* kArranged = "encode.graph.initialized";
/// Noted in one that has been used in a project: the encoders saved in it are only a working copy.
constexpr const char* kWorkingCopy = "encoders.in.project";

bool streams(const ldoc::Output& o) {
    return o.destination.kind != ldoc::DestinationKind::File &&
           o.destination.kind != ldoc::DestinationKind::Replay;
}

/// What of `from` belongs to the project. The canvases and buses are only there to say which of
/// another collection's an encoder means.
ldoc::Project encoders_of(const ldoc::Project& from) {
    ldoc::Project out;
    out.id = from.id;
    out.canvases = from.canvases;
    for (auto& canvas : out.canvases)
        canvas.emergency_scene.reset();
    for (const auto& bus : from.buses) {
        ldoc::Bus bare;
        bare.id = bus.id;
        bare.name = bus.name;
        bare.kind = bus.kind;
        out.buses.push_back(bare);
    }
    out.encodes = from.encodes;
    out.audio_encodes = from.audio_encodes;
    std::ranges::copy_if(from.outputs, std::back_inserter(out.outputs), std::not_fn(streams));
    // Recorders have not always had an arming switch, and without one every one records.
    if (!from.settings.extra.contains(kRecordersArmed))
        for (auto& o : out.outputs)
            o.enabled = o.enabled || o.destination.kind == ldoc::DestinationKind::File;
    return out;
}

/// What of it belongs to the profile: the destinations, connected to nothing.
ldoc::Project destinations_of(const ldoc::Project& from) {
    ldoc::Project out;
    out.id = ldoc::Id::generate();
    for (const auto& o : from.outputs)
        if (streams(o)) {
            ldoc::Output bare;
            bare.id = o.id;
            bare.name = o.name;
            bare.destination = o.destination;
            out.outputs.push_back(bare);
        }
    return out;
}

/// The rest of those destinations, which is the project's: the encoders they get, whether they are
/// armed and where they sit on the page.
QJsonObject wiring_of(const ldoc::Project& from) {
    QJsonObject out;
    for (const auto& o : from.outputs)
        if (streams(o))
            out[QString::fromStdString(o.id.to_string())] = QJsonObject{
                {"video", QString::fromStdString(o.encode.to_string())},
                {"audio", o.audio_encode ? QString::fromStdString(o.audio_encode->to_string())
                                         : QString{}},
                {"armed", o.enabled},
                {"x", o.position.x},
                {"y", o.position.y}};
    return out;
}

ldoc::Id read_id(const QJsonValue& value) {
    return ldoc::Id::parse(value.toString().toStdString()).value_or(ldoc::Id{});
}

/// As text inside the file rather than as part of it, so that ldoc alone reads and writes it.
QString written(const ldoc::Project& part) {
    return QString::fromStdString(ldoc::project_to_json(part));
}

std::optional<ldoc::Project> read(const QJsonValue& text) {
    auto file = ldoc::project_from_json(text.toString().toStdString());
    return file ? std::optional{std::move(file->project)} : std::nullopt;
}

bool write_json(const QString& path, const QJsonObject& json) {
    QSaveFile file(path);
    const auto bytes = QJsonDocument(json).toJson();
    return QDir().mkpath(QFileInfo(path).absolutePath()) && file.open(QIODevice::WriteOnly) &&
           file.write(bytes) == bytes.size() && file.commit();
}

/// The object in `path`, an empty one when there is no file, or nothing when it cannot be read.
/// Closed again here: Windows does not replace a file that is open.
std::optional<QJsonObject> read_json(const QString& path) {
    QFile file(path);
    if (!file.exists())
        return QJsonObject{};
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    const auto json = QJsonDocument::fromJson(file.readAll());
    return json.isObject() ? std::optional{json.object()} : std::nullopt;
}

/// The canvas of `target` that `from` calls `id`: itself, one of the same name, or the main one
/// for the main one. Nil, which is not connected, when there is none.
ldoc::Id canvas_in(const ldoc::Project& target, const ldoc::Project& from, const ldoc::Id& id) {
    if (target.canvas(id))
        return id;
    const auto* meant = from.canvas(id);
    if (!meant)
        return {};
    for (const auto& canvas : target.canvases)
        if (canvas.name == meant->name)
            return canvas.id;
    return meant == &from.canvases.front() && !target.canvases.empty() ? target.canvases.front().id
                                                                       : ldoc::Id{};
}

ldoc::Id bus_in(const ldoc::Project& target, const ldoc::Project& from, const ldoc::Id& id) {
    if (target.bus(id))
        return id;
    const auto* meant = from.bus(id);
    if (!meant)
        return {};
    for (const auto& bus : target.buses)
        if (bus.kind == meant->kind && (bus.name == meant->name || bus.kind == ldoc::BusKind::Program ||
                                        bus.kind == ldoc::BusKind::Vod))
            return bus.id;
    return {};
}
} // namespace

void Document::configureProfiles(fs::path path) {
    profilesPath = QString::fromStdString(path.string());
}

QVariantList Document::profiles() const {
    QVariantList out;
    const auto all = profiles_["profiles"].toObject();
    for (auto it = all.begin(); it != all.end(); ++it)
        out.append(QVariantMap{{"id", it.key()}, {"name", it.value().toObject()["name"].toString()}});
    return out;
}

QString Document::profileName() const {
    return profiles_["profiles"][profile_]["name"].toString();
}

bool Document::hasProfile(const QString& id) const {
    return profiles_["profiles"].toObject().contains(id);
}

void Document::loadProfiles() {
    if (profilesPath.isEmpty())
        return;
    const auto json = read_json(profilesPath);
    const int version = json ? (*json)["version"].toInt() : 0;
    if (!json || (!json->isEmpty() && version != 1 && version != 2)) {
        // Never written over: it is what knows which keys belong to which destination.
        profiles_error_ = tr("The profiles in %1 cannot be read, so they are off. The file was "
                             "not changed.").arg(profilesPath);
        QMetaObject::invokeMethod(this, [this] { emit notice(profiles_error_); },
                                  Qt::QueuedConnection);
        return;
    }
    profiles_ = *json;
    if (version == 1) {
        // They held the encoders as well, for a day. Those are in the collections too, where the
        // projects take them from.
        QFile::copy(profilesPath, profilesPath + ".1");
        QJsonObject all;
        const auto before = profiles_["profiles"].toObject();
        for (auto it = before.begin(); it != before.end(); ++it)
            all[it.key()] = QJsonObject{
                {"name", before[it.key()]["name"]},
                {"destinations",
                 written(destinations_of(read(before[it.key()]["flow"]).value_or(ldoc::Project{})))}};
        profiles_ = {{"active", profiles_["active"]}, {"profiles", all}};
        writeProfiles();
    }
    if (const auto active = profiles_["active"].toString(); hasProfile(active))
        profile_ = active;
}

bool Document::writeProfiles() {
    if (!profiles_error_.isEmpty()) {
        emit notice(profiles_error_);
        return false;
    }
    profiles_["version"] = 2;
    if (profilesPath.isEmpty() || write_json(profilesPath, profiles_))
        return true;
    emit notice(tr("Could not save the profiles."));
    return false;
}

void Document::storeProfile(const QString& id, const QJsonObject& entry) {
    auto all = profiles_["profiles"].toObject();
    if (all[id] == entry)
        return;
    all[id] = entry;
    profiles_["profiles"] = all;
    writeProfiles();
}

QString Document::flowPath() const { return project_dir_ + "/Encoders.json"; }

void Document::loadFlow() {
    flow_held_.clear();
    flow_error_.clear();
    const auto json = read_json(flowPath());
    if (json && (json->isEmpty() || (*json)["version"].toInt() == 1)) {
        flow_ = *json;
        return;
    }
    flow_ = {};
    flow_error_ = tr("%1 cannot be read, so each scene collection uses the encoders and "
                     "destinations it was saved with. The file was not changed.").arg(flowPath());
    emit notice(flow_error_);
}

void Document::startFlow(const QString& path) {
    keepFlow();
    QJsonObject flow{{"version", 1}, {"fresh", true}};
    for (const char* part : {"encoders", "folder", "arranged"})
        if (flow_.contains(part))
            flow[part] = flow_[part];
    if (!write_json(path + "/Encoders.json", flow))
        emit notice(tr("Could not save the project's encoders."));
}

bool Document::writeFlow() {
    flow_["version"] = 1;
    if (write_json(flowPath(), flow_))
        return true;
    emit notice(tr("Could not save the project's encoders."));
    return false;
}

bool Document::ownsCollection(const fs::path& path) const {
    return hasProject() && !path.empty() && flow_error_.isEmpty() && profiles_error_.isEmpty();
}

QString Document::flowKey(const QString& path) const {
    return inProject(fs::path{path.toStdString()}) ? QFileInfo(path).fileName() : path;
}

void Document::keepFlow() {
    if (flow_held_.isEmpty() || flow_held_ != projectDirectory() || !hasProfile(profile_))
        return;
    const auto& project = session_->project();
    auto next = flow_;
    const auto encoders = encoders_of(project);
    // A new project's stay replaceable by those of a collection copied into it, until one is changed.
    if (const auto before = read(next["encoders"]); before && next.contains("fresh") &&
        !std::ranges::equal(before->encodes, encoders.encodes, [](const auto& a, const auto& b) {
            return a.encoder == b.encoder && a.rescale == b.rescale;
        }))
        next.remove("fresh");
    next["encoders"] = written(encoders);
    next["arranged"] = project.settings.extra.contains(kArranged);
    next["folder"] = project_dir_;
    next["profile"] = profile_;
    auto wiring = next["destinations"].toObject();
    wiring[profile_] = wiring_of(project);
    next["destinations"] = wiring;
    QJsonObject inputs;
    for (const auto& e : project.encodes)
        inputs[QString::fromStdString(e.id.to_string())] = QString::fromStdString(e.canvas.to_string());
    for (const auto& e : project.audio_encodes)
        inputs[QString::fromStdString(e.id.to_string())] = QString::fromStdString(e.bus.to_string());
    auto collections = next["collections"].toObject();
    collections[flowKey(flow_held_)] = inputs;
    next["collections"] = collections;
    if (next != flow_) {
        flow_ = next;
        writeFlow();
    }

    auto entry = profiles_["profiles"][profile_].toObject();
    auto now = destinations_of(project);
    if (const auto before = read(entry["destinations"])) {
        if (before->outputs == now.outputs)
            return;
        now.id = before->id;
    }
    entry["destinations"] = written(now);
    storeProfile(profile_, entry);
}

/// The profile that has the destinations of `project`, made for them when there is none.
QString Document::profileFor(const ldoc::Project& project, const QString& wanted) {
    const auto mine = destinations_of(project);
    const auto has = [&](const QString& id) {
        const auto known = read(profiles_["profiles"][id]["destinations"]);
        return known && std::ranges::all_of(mine.outputs, [&](const ldoc::Output& o) {
            const auto& d = o.destination;
            return (d.url.empty() && d.credential_ref.empty()) ||
                   std::ranges::any_of(known->outputs, [&](const ldoc::Output& k) {
                       return k.destination.url == d.url &&
                              k.destination.credential_ref == d.credential_ref;
                   });
        });
    };
    if (has(profile_))
        return profile_;
    const auto all = profiles();
    for (const auto& entry : all)
        if (const auto id = entry.toMap()["id"].toString(); has(id))
            return id;
    const auto base = all.isEmpty() ? tr("Default") : wanted;
    auto name = base;
    for (int n = 2; std::ranges::any_of(all, [&](const QVariant& entry) {
             return entry.toMap()["name"].toString().compare(name, Qt::CaseInsensitive) == 0;
         }); ++n)
        name = QStringLiteral("%1 %2").arg(base).arg(n);
    const auto id = QString::fromStdString(ldoc::Id::generate().to_string());
    storeProfile(id, {{"name", name}, {"destinations", written(mine)}});
    return id;
}

/// The one the project being opened names. When it names none, or one that is not here, the one in
/// use, or whichever has the destinations its collection was made with before there were any.
void Document::chooseProfile(const ldoc::Project& project) {
    const auto named = std::exchange(profile_named_, std::nullopt);
    if (!named)
        return;
    if (hasProfile(*named))
        profile_ = *named;
    else if (!flow_.contains("encoders"))
        profile_ = profileFor(project, project_name_);
    else if (profile_.isEmpty())
        profile_ = profileFor({}, {});
    if (!named->isEmpty() && !hasProfile(*named) && !profiles_["removed"].toArray().contains(*named))
        emit notice(tr("The profile this project was used with is not on this computer. It uses “%1”.")
                        .arg(profileName()));
}

/// See to it that nothing a collection from elsewhere came with is lost: its destinations go into a
/// profile, and its encoders into a file unless they are the ones the project now starts with.
bool Document::keepOwnEncoders(const lsession::Session& session, bool taken) {
    const auto& project = session.project();
    const auto title = QString::fromStdString(project.name);
    const auto theirs = profileFor(project, title);
    QString said;
    if (taken) {
        flow_.remove("fresh");
        auto wiring = flow_["destinations"].toObject();
        wiring[theirs] = wiring_of(project);
        flow_["destinations"] = wiring;
    } else {
        std::error_code ec;
        const auto kept = session.path() / "own-encoders.json";
        fs::copy_file(session.path() / "project.json", kept, fs::copy_options::skip_existing, ec);
        if (ec) {
            emit notice(tr("“%1” stays as it was saved, because its encoders could not be kept: %2")
                            .arg(title, QString::fromStdString(ec.message())));
            return false;
        }
        said = tr("“%1” now uses this project's encoders. The ones it had are in %2.")
                   .arg(title, QString::fromStdString(kept.string()));
    }
    if (theirs != profile_) {
        emit profilesChanged();
        said += (said.isEmpty() ? QString{} : QStringLiteral(" ")) +
                tr("Its destinations are in the profile “%1”.")
                    .arg(profiles_["profiles"][theirs]["name"].toString());
    }
    if (!said.isEmpty())
        emit notice(said);
    return true;
}

void Document::applyFlow(lsession::Session& session) {
    flow_held_.clear();
    if (!ownsCollection(session.path()))
        return;
    chooseProfile(session.project());
    if (!hasProfile(profile_))
        return;
    const auto path = QString::fromStdString(session.path().string());
    // The collection it was last in is newer than the files after a crash: edits are journaled.
    if (profiles_["held"] == path && profiles_["project"] == project_dir_ &&
        profiles_["active"] == profile_ && flow_["profile"] == profile_) {
        flow_held_ = path;
        return;
    }

    const auto& project = session.project();
    const auto profile = read(profiles_["profiles"][profile_]["destinations"]);
    const auto name = flowKey(path);
    // One made before there were projects. A collection made in one starts without encoders.
    const bool foreign = flow_.contains("encoders") && !project.encodes.empty() &&
                         !project.settings.extra.contains(kWorkingCopy) &&
                         !flow_["collections"].toObject().contains(name);
    const bool own = !flow_.contains("encoders") || (foreign && flow_.contains("fresh"));
    const auto saved = own ? encoders_of(project) : read(flow_["encoders"]);
    if (!profile || !saved) {
        emit notice(tr("The encoders and destinations of this project cannot be read."));
        return;
    }
    auto next = *saved;
    const auto inputs = flow_["collections"][name].toObject();
    const auto input = [&](const ldoc::Id& id) -> std::optional<ldoc::Id> {
        const auto found = inputs.find(QString::fromStdString(id.to_string()));
        return found == inputs.end() ? std::nullopt : std::optional{read_id(*found)};
    };
    for (auto& e : next.encodes) {
        const auto was = input(e.id);
        e.canvas = !was ? canvas_in(project, *saved, e.canvas)
                        : project.canvas(*was) ? *was : ldoc::Id{};
    }
    for (auto& e : next.audio_encodes) {
        const auto was = input(e.id);
        e.bus = !was ? bus_in(project, *saved, e.bus) : project.bus(*was) ? *was : ldoc::Id{};
    }
    // Recordings go with the project, also when its folder was moved or its encoders are a copy of
    // another's. Any other folder is the operator's.
    const auto inside = [](const QString& url, const QString& folder) {
        return !folder.isEmpty() && url.startsWith(folder) &&
               (url.mid(folder.size()).startsWith('/') || url.mid(folder.size()).startsWith('\\'));
    };
    const auto from = flow_["folder"].toString();
    double below = 60.0;
    for (auto& o : next.outputs) {
        const auto url = QString::fromStdString(o.destination.url);
        if (o.destination.kind == ldoc::DestinationKind::File) {
            if (inside(url, path))
                o.destination.url = (project_dir_ + "/Recordings").toStdString();
            else if (inside(url, from))
                o.destination.url = (project_dir_ + url.mid(from.size())).toStdString();
        }
        below = std::max(below, o.position.y + 170.0);
    }
    const auto wiring = own ? wiring_of(project) : flow_["destinations"][profile_].toObject();
    std::vector<ldoc::Output> destinations = profile->outputs;
    for (auto& o : destinations) {
        const auto wire = wiring[QString::fromStdString(o.id.to_string())].toObject();
        if (wire.isEmpty())
            continue;
        o.encode = read_id(wire["video"]);
        if (!next.encode(o.encode))
            o.encode = {};
        const auto audio = read_id(wire["audio"]);
        if (next.audio_encode(audio))
            o.audio_encode = audio;
        o.enabled = wire["armed"].toBool() && !o.destination.url.empty();
        o.position = {wire["x"].toDouble(), wire["y"].toDouble()};
        below = std::max(below, o.position.y + 170.0);
    }
    // One this project has not seen yet arrives unconnected, as a new one does.
    for (auto& o : destinations)
        if (!wiring.contains(QString::fromStdString(o.id.to_string()))) {
            o.position = {760.0, below};
            below += 170.0;
        }
    next.outputs.insert(next.outputs.begin(), destinations.begin(), destinations.end());
    next.settings = project.settings;
    next.settings.extra[kRecordersArmed] = true;
    next.settings.extra[kWorkingCopy] = true;
    if (!own && flow_["arranged"].toBool())
        next.settings.extra[kArranged] = true;

    if (foreign && !keepOwnEncoders(session, own))
        return;
    if (next.encodes != project.encodes || next.audio_encodes != project.audio_encodes ||
        next.outputs != project.outputs || next.settings != project.settings) {
        // Not held from here on: after a crash halfway it is put together again.
        profiles_["held"] = QString{};
        if (!writeProfiles())
            return;
        std::vector<ldoc::Command> steps;
        for (const auto& output : project.outputs)
            steps.push_back(ldoc::RemoveOutput{output.id});
        for (const auto& encode : project.encodes)
            steps.push_back(ldoc::RemoveEncode{encode.id});
        for (const auto& encode : project.audio_encodes)
            steps.push_back(ldoc::RemoveAudioEncode{encode.id});
        for (std::size_t i = 0; i < next.encodes.size(); ++i)
            steps.push_back(ldoc::AddEncode{next.encodes[i], i});
        for (std::size_t i = 0; i < next.audio_encodes.size(); ++i)
            steps.push_back(ldoc::AddAudioEncode{next.audio_encodes[i], i});
        for (std::size_t i = 0; i < next.outputs.size(); ++i)
            steps.push_back(ldoc::AddOutput{next.outputs[i], i});
        steps.push_back(ldoc::SetProjectSettings{next.settings});
        if (const auto done = session.run(ldoc::make_batch(std::move(steps), "Switch profile")); !done) {
            emit notice(QString::fromStdString(done.error()));
            return;
        }
        // Undoing past here would put one profile's destinations into another.
        session.forget_history();
    }
    flow_held_ = path;
    if (profiles_["held"] != path || profiles_["project"] != project_dir_ ||
        profiles_["active"] != profile_) {
        profiles_["held"] = path;
        profiles_["project"] = project_dir_;
        profiles_["active"] = profile_;
        writeProfiles();
    }
}

bool Document::profilesReady() {
    if (!profiles_error_.isEmpty())
        emit notice(profiles_error_);
    else if (live_)
        emit notice(tr("Stop recording and streaming before switching profiles."));
    else
        return true;
    return false;
}

bool Document::switchProfile(const QString& id) {
    if (id == profile_)
        return true;
    if (!profilesReady() || !hasProfile(id))
        return false;
    keepFlow();
    profile_ = id;
    applyFlow(*session_);
    rebuild();
    rememberCollection();
    noteOpenCollection(true);
    emit profilesChanged();
    return !ownsCollection(session_->path()) || !flow_held_.isEmpty();
}

bool Document::validProfileName(const QString& name, const QString& except) {
    const auto clean = name.trimmed();
    if (clean.isEmpty() || clean.size() > 128 ||
        std::ranges::any_of(clean, [](QChar c) { return c.unicode() < 32; })) {
        emit notice(tr("Enter a profile name (1–128 characters)."));
        return false;
    }
    const auto all = profiles();
    if (std::ranges::any_of(all, [&](const QVariant& entry) {
            return entry.toMap()["name"].toString().compare(clean, Qt::CaseInsensitive) == 0 &&
                   entry.toMap()["id"] != except;
        })) {
        emit notice(tr("There is already a profile called “%1”.").arg(clean));
        return false;
    }
    return true;
}

bool Document::createProfile(const QString& name, bool copy) {
    if (!profilesReady() || !validProfileName(name, {}))
        return false;
    keepFlow();
    const auto id = QString::fromStdString(ldoc::Id::generate().to_string());
    auto entry = copy ? profiles_["profiles"][profile_].toObject() : QJsonObject{};
    if (!entry.contains("destinations"))
        entry["destinations"] = written(destinations_of({}));
    entry["name"] = name.trimmed();
    if (copy && hasProject()) {
        auto wiring = flow_["destinations"].toObject();
        wiring[id] = wiring[profile_];
        flow_["destinations"] = wiring;
    }
    storeProfile(id, entry);
    return switchProfile(id);
}

bool Document::renameProfile(const QString& name) {
    if (!hasProfile(profile_) || !validProfileName(name, profile_))
        return false;
    auto entry = profiles_["profiles"][profile_].toObject();
    entry["name"] = name.trimmed();
    storeProfile(profile_, entry);
    emit profilesChanged();
    return true;
}

bool Document::removeProfile() {
    const auto gone = profile_;
    QString next;
    for (const auto& entry : profiles())
        if (next.isEmpty() && entry.toMap()["id"] != gone)
            next = entry.toMap()["id"].toString();
    if (next.isEmpty()) {
        emit notice(tr("There is always one profile. Make another before removing this one."));
        return false;
    }
    if (!hasProfile(gone) || !switchProfile(next))
        return false;
    auto all = profiles_["profiles"].toObject();
    all.remove(gone);
    profiles_["profiles"] = all;
    // Other projects may still name it, which is then nothing to tell anybody about.
    auto removed = profiles_["removed"].toArray();
    removed.append(gone);
    profiles_["removed"] = removed;
    writeProfiles();
    emit profilesChanged();
    return true;
}

bool Document::credentialShared(const QString& ref) const {
    const auto all = profiles_["profiles"].toObject();
    for (auto it = all.begin(); it != all.end(); ++it)
        if (it.key() != profile_ && all[it.key()]["destinations"].toString().contains(ref))
            return true;
    return false;
}
} // namespace munkicast::ui
