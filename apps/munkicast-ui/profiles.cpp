// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Profiles: the encoders and destinations, kept apart from the scene collections, as OBS does.
//
// The encoders and destinations still live in the open collection's document, which is what the
// renderer, the graph and undo work on. A profile is a copy kept in one file for this computer,
// written into each collection as it is opened and read back as it is saved. With no profile in
// use every collection keeps its own, which is how it was before there were any; what a collection
// had of its own is put aside the first time a profile is written over it, and comes back.
//
// Stream keys are not here. A destination names its key in the system keyring, and so does this.

#include "document.hpp"
#include "preferences.hpp"

#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <algorithm>
#include <ldoc/command.hpp>
#include <ldoc/json.hpp>

namespace munkicast::ui {
namespace {
QString profilesPath;

/// What a profile keeps of a project. The canvases and buses are only there to say which of the
/// next collection's an encoder means.
ldoc::Project flow_of(const ldoc::Project& from) {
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
    out.outputs = from.outputs;
    return out;
}

/// As text inside the file rather than as part of it, so that ldoc alone reads and writes it.
QJsonObject written(const ldoc::Project& flow, const QString& path) {
    return {{"path", path}, {"flow", QString::fromStdString(ldoc::project_to_json(flow))}};
}

std::optional<ldoc::Project> read_flow(const QJsonObject& entry) {
    auto file = ldoc::project_from_json(entry["flow"].toString().toStdString());
    return file ? std::optional{std::move(file->project)} : std::nullopt;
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

void Document::configureProfiles(std::filesystem::path path) {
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

QString Document::projectProfile(const std::string& id) {
    const auto wanted = QString::fromStdString(id);
    if (wanted.isEmpty() || hasProfile(wanted))
        return wanted;
    if (!profiles_["removed"].toArray().contains(wanted))
        emit notice(tr("The profile this project uses is not on this computer. Its scene "
                       "collections use the encoders and destinations they were saved with."));
    return {};
}

void Document::loadProfiles() {
    QFile file(profilesPath);
    if (!profilesPath.isEmpty() && file.exists()) {
        const auto json = file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll())
                                                         : QJsonDocument{};
        file.close(); // Windows does not replace a file that is open, and applyProfile writes it.
        if (json["version"].toInt() != 1 || !json["profiles"].isObject()) {
            // Never written over: it is what knows which keys belong to which destination.
            profiles_error_ = tr("The profiles in %1 cannot be read, so they are off. The file was "
                                 "not changed.").arg(profilesPath);
            QMetaObject::invokeMethod(this, [this] { emit notice(profiles_error_); },
                                      Qt::QueuedConnection);
            return;
        }
        profiles_ = json.object();
    }
    if (const auto active = profiles_["active"].toString(); hasProfile(active))
        profile_ = active;
    // The collection it was last in is newer than the file after a crash: edits are journaled.
    if (!profile_.isEmpty() && !session_->path().empty() &&
        profiles_["held"].toString() == projectDirectory())
        profile_held_ = profile_;
    else
        applyProfile(*session_);
}

bool Document::writeProfiles() {
    if (!profiles_error_.isEmpty()) {
        emit notice(profiles_error_);
        return false;
    }
    if (profilesPath.isEmpty())
        return true;
    profiles_["version"] = 1;
    QSaveFile file(profilesPath);
    const auto bytes = QJsonDocument(profiles_).toJson();
    if (QDir().mkpath(QFileInfo(profilesPath).absolutePath()) && file.open(QIODevice::WriteOnly) &&
        file.write(bytes) == bytes.size() && file.commit())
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

void Document::keepProfile() {
    if (!hasProfile(profile_held_))
        return;
    const auto& project = session_->project();
    auto flow = flow_of(project);
    auto entry = profiles_["profiles"][profile_held_].toObject();
    // An encoder of a canvas this collection does not have arrived here unconnected. The profile
    // goes on knowing which one it meant, for the collection that has it.
    if (const auto before = read_flow(entry)) {
        for (auto& encode : flow.encodes) {
            const auto* was = encode.canvas.is_nil() ? before->encode(encode.id) : nullptr;
            const auto* canvas = was ? before->canvas(was->canvas) : nullptr;
            if (!canvas || !canvas_in(project, *before, canvas->id).is_nil())
                continue;
            encode.canvas = canvas->id;
            if (!flow.canvas(canvas->id))
                flow.canvases.push_back(*canvas);
        }
        for (auto& encode : flow.audio_encodes) {
            const auto* was = encode.bus.is_nil() ? before->audio_encode(encode.id) : nullptr;
            const auto* bus = was ? before->bus(was->bus) : nullptr;
            if (!bus || !bus_in(project, *before, bus->id).is_nil())
                continue;
            encode.bus = bus->id;
            if (!flow.bus(bus->id))
                flow.buses.push_back(*bus);
        }
    }
    const auto now = written(flow, projectDirectory());
    entry["path"] = now["path"];
    entry["flow"] = now["flow"];
    storeProfile(profile_held_, entry);
}

void Document::leaveProfile() {
    if (!hasProfile(profile_held_))
        return;
    keepProfile();
    auto entry = profiles_["profiles"][profile_held_].toObject();
    auto last = entry["collections"].toObject();
    last[project_dir_] = projectDirectory();
    entry["collections"] = last;
    storeProfile(profile_held_, entry);
}

bool Document::applyFlow(lsession::Session& session, const QJsonObject& entry) {
    const auto read = read_flow(entry);
    if (!read) {
        emit notice(tr("The profile “%1” cannot be read.").arg(entry["name"].toString()));
        return false;
    }
    const auto& project = session.project();
    auto next = *read;
    for (auto& encode : next.encodes)
        encode.canvas = canvas_in(project, *read, encode.canvas);
    for (auto& encode : next.audio_encodes)
        encode.bus = bus_in(project, *read, encode.bus);
    // Recordings beside one collection go beside the next. Any other folder is the operator's.
    const auto from = entry["path"].toString(), to = QString::fromStdString(session.path().string());
    for (auto& output : next.outputs) {
        const auto url = QString::fromStdString(output.destination.url);
        if (output.destination.kind == ldoc::DestinationKind::File && !from.isEmpty() &&
            !to.isEmpty() && url.startsWith(from) &&
            (url.mid(from.size()).startsWith('/') || url.mid(from.size()).startsWith('\\')))
            output.destination.url = (to + url.mid(from.size())).toStdString();
    }
    if (next.encodes == project.encodes && next.audio_encodes == project.audio_encodes &&
        next.outputs == project.outputs)
        return true;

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
    if (const auto done = session.run(ldoc::make_batch(std::move(steps), "Switch profile")); !done) {
        emit notice(QString::fromStdString(done.error()));
        return false;
    }
    // Undoing past here would put one profile's encoders into another.
    session.forget_history();
    return true;
}

void Document::applyProfile(lsession::Session& session) {
    const auto path = QString::fromStdString(session.path().string());
    const bool used = !profile_.isEmpty();
    auto own = profiles_["own"].toObject();
    profile_held_.clear();
    if (!used && !own.contains(path)) {
        if (!profiles_["active"].toString().isEmpty()) {
            profiles_["active"] = QString{};
            writeProfiles();
        }
        return;
    }
    if (used && !path.isEmpty() && !own.contains(path)) {
        own[path] = written(flow_of(session.project()), path);
        profiles_["own"] = own;
    }
    // Before the collection changes: what it had must be safe, and a crash from here on has to
    // apply the profile again rather than take the collection's encoders for the profile's.
    profiles_["active"] = profile_;
    profiles_["held"] = QString{};
    if (!writeProfiles()) {
        profile_.clear();
        return;
    }
    const auto entry = used ? profiles_["profiles"][profile_].toObject() : own[path].toObject();
    if (!applyFlow(session, entry)) {
        profile_.clear();
        return;
    }
    profile_held_ = profile_;
    if (used)
        profiles_["held"] = path;
    else {
        own.remove(path);
        profiles_["own"] = own;
    }
    writeProfiles();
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
    if (!profilesReady() || (!id.isEmpty() && !hasProfile(id)))
        return false;
    leaveProfile();
    profile_ = id;
    const auto last = profiles_["profiles"][id]["collections"][project_dir_].toString();
    const bool there = !last.isEmpty() && QFileInfo::exists(last + "/project.json");
    if (!last.isEmpty() && !there)
        emit notice(tr("The scene collection last used with “%1” is gone, so this one stays open.")
                        .arg(profileName()));
    // Opening a collection writes the profile into it.
    if (!there || last == projectDirectory() || !openCollection(last)) {
        applyProfile(*session_);
        rebuild();
        rememberCollection();
    }
    noteOpenCollection();
    emit profilesChanged();
    return profile_ == id && profile_held_ == id;
}

bool Document::validProfileName(const QString& name) {
    const auto clean = name.trimmed();
    if (clean.isEmpty() || clean.size() > 128 ||
        std::ranges::any_of(clean, [](QChar c) { return c.unicode() < 32; })) {
        emit notice(tr("Enter a profile name (1–128 characters)."));
        return false;
    }
    const auto all = profiles();
    if (std::ranges::any_of(all, [&](const QVariant& entry) {
            return entry.toMap()["name"].toString().compare(clean, Qt::CaseInsensitive) == 0 &&
                   entry.toMap()["id"] != profile_;
        })) {
        emit notice(tr("There is already a profile called “%1”.").arg(clean));
        return false;
    }
    return true;
}

bool Document::createProfile(const QString& name, bool copy) {
    if (!profilesReady() || !validProfileName(name))
        return false;
    if (name.trimmed().compare(profileName(), Qt::CaseInsensitive) == 0 && !profile_.isEmpty()) {
        emit notice(tr("There is already a profile called “%1”.").arg(name.trimmed()));
        return false;
    }
    keepProfile();
    QJsonObject entry;
    if (copy && !profile_held_.isEmpty())
        entry = profiles_["profiles"][profile_held_].toObject();
    else if (copy)
        entry = written(flow_of(session_->project()), projectDirectory());
    else {
        // What a new scene collection starts with. The recorder and the replay buffer are added
        // by initializeEncodeGraph, which arranges nothing in a graph that has been arranged.
        auto fresh = studioProject({});
        fresh.encodes.front().position = {400.0, 60.0};
        if (fresh.audio_encodes.empty()) {
            ldoc::AudioEncode audio;
            audio.id = ldoc::Id::generate();
            audio.name = "Program AAC";
            audio.bus = fresh.buses.front().id;
            audio.bitrate_kbps = preference("audioKbps").toInt();
            fresh.audio_encodes.push_back(audio);
        }
        fresh.audio_encodes.front().position = {400.0, 230.0};
        fresh.outputs.front().position = {760.0, 60.0};
        entry = written(flow_of(fresh), {});
    }
    entry["name"] = name.trimmed();
    entry["collections"] = QJsonObject{{project_dir_, projectDirectory()}};
    const auto id = QString::fromStdString(ldoc::Id::generate().to_string());
    storeProfile(id, entry);
    const bool made = switchProfile(id);
    if (made && !copy)
        initializeEncodeGraph();
    emit profilesChanged();
    return made;
}

bool Document::renameProfile(const QString& name) {
    if (!hasProfile(profile_) || !validProfileName(name))
        return false;
    auto entry = profiles_["profiles"][profile_].toObject();
    entry["name"] = name.trimmed();
    storeProfile(profile_, entry);
    emit profilesChanged();
    return true;
}

bool Document::removeProfile() {
    const auto gone = profile_;
    if (!profilesReady() || !hasProfile(gone))
        return false;
    QString next;
    for (const auto& entry : profiles())
        if (next.isEmpty() && entry.toMap()["id"] != gone)
            next = entry.toMap()["id"].toString();
    if (!switchProfile(next))
        return false;
    auto all = profiles_["profiles"].toObject();
    all.remove(gone);
    profiles_["profiles"] = all;
    auto removed = profiles_["removed"].toArray();
    removed.append(gone);
    profiles_["removed"] = removed;
    writeProfiles();
    emit profilesChanged();
    return true;
}

bool Document::credentialShared(const QString& ref) const {
    const auto names = [&](const QJsonValue& entry) { return entry["flow"].toString().contains(ref); };
    const auto all = profiles_["profiles"].toObject(), own = profiles_["own"].toObject();
    for (auto it = all.begin(); it != all.end(); ++it)
        if (it.key() != profile_held_ && names(it.value()))
            return true;
    return std::any_of(own.begin(), own.end(), names);
}
} // namespace munkicast::ui
