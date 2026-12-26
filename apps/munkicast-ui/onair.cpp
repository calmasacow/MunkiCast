// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "onair.hpp"

#include "document.hpp"
#include "graphicpages.hpp"
#include "graphics.hpp"

#include <QJsonDocument>
#include <QJsonObject>

#include <ldoc/project_io.hpp>

namespace munkicast::ui {
namespace {

OnAir* g_instance = nullptr;

std::string text(const ldoc::Source& s, const char* key) {
    const auto it = s.settings.find(key);
    const auto* value = it == s.settings.end() ? nullptr : std::get_if<std::string>(&it->second);
    return value ? *value : std::string{};
}

QJsonObject values_of(const ldoc::Source& s) {
    return QJsonDocument::fromJson(QByteArray::fromStdString(text(s, "fields"))).object();
}

ldoc::Id graphic_of(const ldoc::Source& s) {
    const auto parsed = lc::Ulid::parse(text(s, "graphic"));
    return parsed ? *parsed : ldoc::Id{};
}

} // namespace

OnAir* OnAir::create(QQmlEngine* engine, QJSEngine*) {
    auto* air = new OnAir;
    if (engine) {
        air->document_ = engine->singletonInstance<Document*>("MunkiCast", "Document");
        if (air->document_) {
            air->project_ = air->document_->projectForBindings().id;
            connect(air->document_, &Document::changed, air, [air] {
                // Another show's graphics are not this one's: nothing carries over, on air least
                // of all.
                const ldoc::Id now = air->document_->projectForBindings().id;
                if (now != air->project_) {
                    air->project_ = now;
                    air->commands_.clear();
                    air->typed_.clear();
                }
                emit air->changed();
            });
        }
    }
    return air;
}

OnAir::OnAir(QObject* parent) : QObject(parent) { g_instance = this; }

OnAir::~OnAir() {
    if (g_instance == this)
        g_instance = nullptr;
}

OnAir* OnAir::instance() { return g_instance; }

const ldoc::Source* OnAir::source(const QString& id) const {
    const auto parsed = lc::Ulid::parse(id.toStdString());
    const auto* found =
        parsed && document_ ? document_->projectForBindings().source(*parsed) : nullptr;
    return found && found->type == "source.graphic" ? found : nullptr;
}

const ldoc::Graphic* OnAir::saved(const ldoc::Id& id) const {
    if (id.is_nil() || !document_)
        return nullptr;
    const std::filesystem::path dir = document_->projectDirectory().toStdString();
    std::error_code ec;
    const auto at = std::filesystem::last_write_time(ldoc::graphic_file(dir, id), ec);
    if (ec)
        return nullptr;
    const auto it = saved_.find(id);
    if (it != saved_.end() && it->second.at == at)
        return &it->second.graphic;
    auto loaded = ldoc::load_graphic(dir, id);
    if (!loaded)
        return nullptr;
    return &saved_.insert_or_assign(id, Saved{at, std::move(*loaded)}).first->second.graphic;
}

QVariantList OnAir::graphics() const {
    QVariantList out;
    if (!document_)
        return out;
    for (const ldoc::Source& s : document_->projectForBindings().sources) {
        if (s.type != "source.graphic")
            continue;
        const QString id = QString::fromStdString(s.id.to_string());
        const QJsonObject values = values_of(s);
        const auto typed = typed_.find(id);
        const ldoc::Graphic* g = saved(graphic_of(s));

        std::vector<ldoc::GraphicField> fields = g ? g->fields : std::vector<ldoc::GraphicField>{};
        if (g)
            for (const ldoc::Layer& l : g->layers)
                if (!l.data_field.empty() &&
                    !std::ranges::contains(fields, l.data_field, &ldoc::GraphicField::key))
                    fields.push_back({l.data_field, {},
                                      l.kind == ldoc::LayerKind::Image ? "image" : "text",
                                      l.text, {}});

        QVariantList rows;
        for (const ldoc::GraphicField& f : fields) {
            const QString key = QString::fromStdString(f.key);
            QString value = values.contains(key) ? values[key].toVariant().toString()
                                                 : QString::fromStdString(f.value);
            if (typed != typed_.end() && typed->second.contains(key))
                value = typed->second.value(key).toString();
            QStringList options;
            for (const std::string& option : f.options)
                options << QString::fromStdString(option);
            rows.append(QVariantMap{
                {"key", key},
                {"label", QString::fromStdString(f.label.empty() ? f.key : f.label)},
                {"type", QString::fromStdString(f.type)},
                {"value", value},
                {"options", options}});
        }
        const auto command = commands_.find(s.id.to_string());
        out.append(QVariantMap{
            {"id", id},
            {"name", QString::fromStdString(s.name)},
            {"graphicId", QString::fromStdString(text(s, "graphic"))},
            {"found", g != nullptr},
            {"onAir", command != commands_.end() && command->second.name == "play"},
            {"auto", s.settings.contains("autoPlay") &&
                         s.settings.at("autoPlay") == ldoc::ParamValue{true}},
            {"pending", typed != typed_.end() && !typed->second.isEmpty()},
            {"fields", rows}});
    }
    return out;
}

void OnAir::setField(const QString& sourceId, const QString& key, const QString& value) {
    if (!source(sourceId))
        return;
    typed_[sourceId].insert(key, value);
    emit changed();
}

void OnAir::update(const QString& sourceId) {
    const ldoc::Source* s = source(sourceId);
    const auto typed = typed_.find(sourceId);
    if (!s || typed == typed_.end())
        return;
    QJsonObject values = values_of(*s);
    for (auto it = typed->second.cbegin(); it != typed->second.cend(); ++it)
        values[it.key()] = it.value().toString();
    typed_.erase(typed);
    ldoc::Source next = *s;
    next.settings.insert_or_assign(
        "fields", QJsonDocument(values).toJson(QJsonDocument::Compact).toStdString());
    if (next == *s)
        emit changed();
    else
        document_->runCommand(ldoc::SetSource{std::move(next)});
}

void OnAir::command(const QString& sourceId, const std::string& name) {
    commands_.insert_or_assign(sourceId.toStdString(), Command{name, ++serial_});
    emit changed();
    emit commanded();
}

void OnAir::play(const QString& sourceId) {
    const ldoc::Source* s = source(sourceId);
    if (!s)
        return;
    if (!saved(graphic_of(*s))) {
        emit notice(tr("'%1' has no graphic to play. Choose one in its settings.")
                        .arg(QString::fromStdString(s->name)));
        return;
    }
    update(sourceId);
    command(sourceId, "play");
}

void OnAir::stop(const QString& sourceId) {
    if (source(sourceId))
        command(sourceId, "stop");
}

void OnAir::toggle(const QString& sourceId) {
    const auto it = commands_.find(sourceId.toStdString());
    it != commands_.end() && it->second.name == "play" ? stop(sourceId) : play(sourceId);
}

void OnAir::clearAll() {
    if (!document_)
        return;
    // Every one, not only those played from here: a graphic set to play with its scene has to
    // go too.
    for (const ldoc::Source& s : document_->projectForBindings().sources)
        if (s.type == "source.graphic")
            commands_.insert_or_assign(s.id.to_string(), Command{"clear", ++serial_});
    emit changed();
    emit commanded();
}

void OnAir::addToScene(const QString& graphicId) {
    const auto id = lc::Ulid::parse(graphicId.toStdString());
    if (!id || !document_)
        return;
    const ldoc::Project& project = document_->projectForBindings();
    const auto existing = std::ranges::find_if(project.sources, [&](const ldoc::Source& s) {
        return s.type == "source.graphic" && graphic_of(s) == *id;
    });
    if (existing != project.sources.end()) {
        document_->addExistingSourceToScene(QString::fromStdString(existing->id.to_string()));
        return;
    }
    const auto ref = std::ranges::find(project.graphics, *id, &ldoc::SubdocRef::id);
    if (ref == project.graphics.end())
        return;
    const ldoc::Graphic* g = saved(*id);
    ldoc::Source s;
    s.id = ldoc::Id::generate();
    s.name = ref->name;
    s.type = "source.graphic";
    s.settings = {{"graphic", id->to_string()},
                  {"autoPlay", false},
                  {"width", std::int64_t{g ? g->width : 1920}},
                  {"height", std::int64_t{g ? g->height : 1080}},
                  {"fps", std::int64_t{60}}};
    const QString made = QString::fromStdString(s.id.to_string());
    document_->runCommand(ldoc::AddSource{std::move(s), project.sources.size()});
    document_->addExistingSourceToScene(made);
}

void OnAir::decorate(std::vector<ldoc::Source>& sources) const {
    if (!document_)
        return;
    const std::filesystem::path dir = document_->projectDirectory().toStdString();
    for (ldoc::Source& s : sources) {
        if (s.type != "source.graphic")
            continue;
        const ldoc::Id id = graphic_of(s);
        const auto page = air_page_path(dir, id);
        std::error_code ec;
        const auto at = std::filesystem::last_write_time(page, ec);
        s.settings.insert_or_assign("page", id.is_nil() || ec ? std::string{} : page.string());
        s.settings.insert_or_assign(
            "live.revision",
            ec ? std::int64_t{0} : static_cast<std::int64_t>(at.time_since_epoch().count()));
        const auto command = commands_.find(s.id.to_string());
        s.settings.insert_or_assign(
            "live.command", command == commands_.end() ? std::string{} : command->second.name);
        s.settings.insert_or_assign(
            "live.serial", command == commands_.end() ? std::int64_t{0} : command->second.serial);
    }
}

} // namespace munkicast::ui
