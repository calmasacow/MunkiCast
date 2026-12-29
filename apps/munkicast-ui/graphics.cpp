// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "graphics.hpp"
#include "preferences.hpp"

#include "document.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRectF>
#include <QSet>
#include <QUrl>

#include <ldoc/json.hpp>
#include <ldoc/project_io.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

namespace munkicast::ui {
namespace {

QString to_qt(const ldoc::Id& id) {
    return id.is_nil() ? QString{} : QString::fromStdString(id.to_string());
}

ldoc::Id from_qt(const QString& text) {
    const auto parsed = lc::Ulid::parse(text.toStdString());
    return parsed ? *parsed : ldoc::Id{};
}

QString hex(std::uint32_t rgb) {
    return QStringLiteral("#%1").arg(rgb & 0xFFFFFF, 6, 16, QLatin1Char('0'));
}

/// The channels a layer has, by the names the UI uses.
const std::pair<const char*, ldoc::ChannelId> kChannels[] = {
    {"x", ldoc::ChannelId::X},
    {"y", ldoc::ChannelId::Y},
    {"width", ldoc::ChannelId::Width},
    {"height", ldoc::ChannelId::Height},
    {"rotation", ldoc::ChannelId::Rotation},
    {"opacity", ldoc::ChannelId::Opacity},
};

const ldoc::Channel* channel_of(const ldoc::Layer& l, ldoc::ChannelId which) {
    switch (which) {
    case ldoc::ChannelId::X:
        return &l.x;
    case ldoc::ChannelId::Y:
        return &l.y;
    case ldoc::ChannelId::Width:
        return &l.width;
    case ldoc::ChannelId::Height:
        return &l.height;
    case ldoc::ChannelId::Rotation:
        return &l.rotation;
    case ldoc::ChannelId::Opacity:
        return &l.opacity;
    }
    return nullptr;
}

QVariantMap channel_map(const ldoc::Channel& c) {
    QVariantList keys;
    for (const ldoc::Keyframe& k : c.keys) {
        keys.append(QVariantMap{{QStringLiteral("at"), static_cast<qlonglong>(k.at)},
                                {QStringLiteral("value"), k.value},
                                {QStringLiteral("ease"),
                                 QString::fromStdString(std::string{to_string(k.ease)})}});
    }
    return QVariantMap{{QStringLiteral("constant"), c.constant},
                       {QStringLiteral("animated"), c.animated()},
                       {QStringLiteral("keys"), keys}};
}

const std::pair<const char*, bool ldoc::Look::*> kLookFlags[] = {
    {"gradient", &ldoc::Look::gradient}, {"italic", &ldoc::Look::italic},
    {"wrap", &ldoc::Look::wrap},         {"fit", &ldoc::Look::fit},
};
const std::pair<const char*, std::uint32_t ldoc::Look::*> kLookColours[] = {
    {"color2", &ldoc::Look::color2},
    {"borderColor", &ldoc::Look::border_color},
    {"shadowColor", &ldoc::Look::shadow_color},
};
const std::pair<const char*, std::string ldoc::Look::*> kLookTexts[] = {
    {"font", &ldoc::Look::font},
    {"align", &ldoc::Look::align},
    {"imageFit", &ldoc::Look::image_fit},
};
const std::pair<const char*, double ldoc::Look::*> kLookNumbers[] = {
    {"gradientAngle", &ldoc::Look::gradient_angle},
    {"radius", &ldoc::Look::radius},
    {"border", &ldoc::Look::border},
    {"shadowOpacity", &ldoc::Look::shadow_opacity},
    {"shadowX", &ldoc::Look::shadow_x},
    {"shadowY", &ldoc::Look::shadow_y},
    {"shadowBlur", &ldoc::Look::shadow_blur},
    {"blur", &ldoc::Look::blur},
    {"letterSpacing", &ldoc::Look::letter_spacing},
    {"lineHeight", &ldoc::Look::line_height},
};

QVariantMap look_map(const ldoc::Look& look) {
    QVariantMap m{{"weight", look.weight}};
    for (const auto& [name, field] : kLookFlags)
        m.insert(QLatin1String(name), look.*field);
    for (const auto& [name, field] : kLookColours)
        m.insert(QLatin1String(name), hex(look.*field));
    for (const auto& [name, field] : kLookTexts)
        m.insert(QLatin1String(name), QString::fromStdString(look.*field));
    for (const auto& [name, field] : kLookNumbers)
        m.insert(QLatin1String(name), look.*field);
    return m;
}

bool set_look(ldoc::Look& look, const QString& key, const QVariant& value) {
    const auto set = [&](const auto& table, const auto& convert) {
        for (const auto& [name, field] : table)
            if (key == QLatin1String(name)) {
                look.*field = convert();
                return true;
            }
        return false;
    };
    if (key == QLatin1String("weight")) {
        look.weight = std::clamp(value.toInt(), 100, 900);
        return true;
    }
    return set(kLookFlags, [&] { return value.toBool(); }) ||
           set(kLookColours,
               [&] { return value.toString().mid(1).toUInt(nullptr, 16) & 0xFFFFFFU; }) ||
           set(kLookTexts, [&] { return value.toString().toStdString(); }) ||
           set(kLookNumbers, [&] { return value.toDouble(); });
}

std::filesystem::path g_templates;
const QString kBuiltIn = QStringLiteral(":/graphics/data/graphic-templates");

QString quoted(const QString& text) {
    return QString::fromUtf8(QJsonDocument(QJsonArray{text}).toJson(QJsonDocument::Compact));
}

} // namespace

Graphics* Graphics::create(QQmlEngine* engine, QJSEngine*) {
    auto* g = new Graphics;
    if (engine) {
        g->document_ = engine->singletonInstance<Document*>("MunkiCast", "Document");
        if (g->document_) {
            connect(g->document_, &Document::projectOpened, g, [g](const QString& dir) {
                g->setProject(dir.isEmpty() ? std::filesystem::path{}
                                            : std::filesystem::path{dir.toStdString()});
            });
            // A QML singleton is created the first time something asks for it, which may be
            // long after the project was opened. Seeding it here is what stops it starting
            // with no project in a session that already has one.
            connect(g->document_, &Document::saving, g, &Graphics::saveAll);
            connect(qApp, &QCoreApplication::aboutToQuit, g, &Graphics::saveAll);
            const QString open = g->document_->projectDirectory();
            if (!open.isEmpty())
                g->setProject(std::filesystem::path{open.toStdString()});
        }
    }
    return g;
}

Graphics::Graphics(QObject* parent) : QObject(parent) {
    connect(this, &Graphics::changed, this, &Graphics::frameChanged);
    connect(this, &Graphics::changed, this, &Graphics::stageChanged);
    connect(this, &Graphics::changed, this, &Graphics::historyChanged);
    connect(this, &Graphics::changed, this, &Graphics::playheadChanged);
    connect(this, &Graphics::changed, this, &Graphics::fieldsChanged);
    // An edit is made to the graphic, not to the performance of it: the stage goes back to it.
    connect(this, &Graphics::changed, this, [this] { rehearse(false); });
}

void Graphics::invalidateCaches() {
    graphic_stale_ = true;
    frame_stale_ = true;
    stage_script_stale_ = true;
}

void Graphics::emitAllChanged() {
    invalidateCaches();
    font_families_stale_ = true;
    emit changed();
    emit fontsChanged();
    emit scriptChanged();
}

void Graphics::configure(std::filesystem::path templates) { g_templates = std::move(templates); }

ldoc::GraphicHistory* Graphics::history() {
    return open_.is_nil() ? nullptr : bench_.graphic(open_);
}

const ldoc::GraphicHistory* Graphics::history() const {
    return open_.is_nil() ? nullptr : bench_.graphic(open_);
}

const ldoc::Layer* Graphics::selected() const {
    const ldoc::GraphicHistory* h = history();
    return h && !selected_layer_.is_nil() ? h->document().layer(selected_layer_) : nullptr;
}

QVariantMap Graphics::graphic() const {
    const ldoc::GraphicHistory* h = history();
    if (!h)
        return {};
    if (!graphic_stale_)
        return graphic_cache_;
    const ldoc::Graphic& g = h->document();

    QVariantList layers;
    layers.reserve(static_cast<qsizetype>(g.layers.size()));
    for (const ldoc::Layer& l : g.layers) {
        QVariantMap channels;
        for (const auto& [name, which] : kChannels)
            channels.insert(QLatin1String(name), channel_map(*channel_of(l, which)));
        layers.append(QVariantMap{
            {QStringLiteral("id"), to_qt(l.id)},
            {QStringLiteral("name"), QString::fromStdString(l.name)},
            {QStringLiteral("kind"), QString::fromStdString(std::string{to_string(l.kind)})},
            {QStringLiteral("visible"), l.visible},
            {QStringLiteral("locked"), l.locked},
            {QStringLiteral("in"), static_cast<qlonglong>(l.in)},
            {QStringLiteral("out"), static_cast<qlonglong>(l.out.value_or(-1))},
            {QStringLiteral("channels"), channels},
        });
    }

    graphic_cache_ = QVariantMap{
        {QStringLiteral("id"), to_qt(g.id)},
        {QStringLiteral("name"), QString::fromStdString(g.name)},
        {QStringLiteral("fps"), g.fps.hz()},
        {QStringLiteral("width"), g.width},
        {QStringLiteral("height"), g.height},
        {QStringLiteral("duration"), static_cast<qlonglong>(g.duration)},
        {QStringLiteral("playhead"), static_cast<qlonglong>(g.playhead)},
        {QStringLiteral("stop"), static_cast<qlonglong>(g.stop.value_or(-1))},
        {QStringLiteral("loop"), static_cast<qlonglong>(g.loop.value_or(-1))},
        {QStringLiteral("layers"), layers},
    };
    graphic_stale_ = false;
    return graphic_cache_;
}

QVariantList Graphics::frame() const {
    const ldoc::GraphicHistory* h = history();
    if (!h)
        return {};
    if (!frame_stale_)
        return frame_cache_;
    const ldoc::Graphic& g = h->document();
    const ldoc::Frame at = g.playhead;

    QVariantList out;
    out.reserve(static_cast<qsizetype>(g.layers.size()));
    for (const ldoc::Layer& l : g.layers) {
        // Every channel evaluated at the playhead, which is the whole of what the stage needs
        // to draw. Doing it here rather than in QML keeps one interpolator in the project
        // instead of a second one that could disagree with the exported page.
        out.append(QVariantMap{
            {QStringLiteral("id"), to_qt(l.id)},
            {QStringLiteral("name"), QString::fromStdString(l.name)},
            {QStringLiteral("kind"), QString::fromStdString(std::string{to_string(l.kind)})},
            {QStringLiteral("visible"), l.visible && at >= l.in && (!l.out || at < *l.out)},
            {QStringLiteral("locked"), l.locked},
            {QStringLiteral("x"), l.x.value_at(at)},
            {QStringLiteral("y"), l.y.value_at(at)},
            {QStringLiteral("width"), l.width.value_at(at)},
            {QStringLiteral("height"), l.height.value_at(at)},
            {QStringLiteral("rotation"), l.rotation.value_at(at)},
            {QStringLiteral("opacity"), std::clamp(l.opacity.value_at(at), 0.0, 1.0)},
            {QStringLiteral("color"), hex(l.color)},
            {QStringLiteral("text"), QString::fromStdString(l.text)},
            {QStringLiteral("dataField"), QString::fromStdString(l.data_field)},
            {QStringLiteral("fontSize"), l.font_size},
            {QStringLiteral("source"), QString::fromStdString(l.source)},
            {QStringLiteral("selected"), l.id == selected_layer_},
            {QStringLiteral("chosen"),
             l.id == selected_layer_ || std::ranges::contains(also_selected_, l.id)},
        });
    }
    frame_cache_ = std::move(out);
    frame_stale_ = false;
    return frame_cache_;
}

QString Graphics::stagePage() const {
    return graphic_page(QStringLiteral("Stage"), {});
}

std::optional<ldoc::Graphic> Graphics::find(const ldoc::Id& id) const {
    if (const ldoc::GraphicHistory* h = bench_.graphic(id))
        return h->document();
    auto loaded = ldoc::load_graphic(dir_, id);
    return loaded ? std::optional{std::move(*loaded)} : std::nullopt;
}

GraphicBundle Graphics::bundle(const ldoc::Graphic& root) const {
    return bundle_graphic(root, [this](const ldoc::Id& id) { return find(id); });
}

QString Graphics::stageScript() const {
    const ldoc::GraphicHistory* h = history();
    if (!h)
        return {};
    if (!stage_script_stale_)
        return stage_script_cache_;
    GraphicBundle all = bundle(h->document());
    all.root.fonts.clear();
    for (auto& [id, g] : all.nested)
        g.fonts.clear();
    stage_script_cache_ =
        QStringLiteral("showGraphic(%1);").arg(show_arguments(all, h->document().playhead));
    stage_script_stale_ = false;
    return stage_script_cache_;
}

QString Graphics::stageFonts() const {
    const ldoc::GraphicHistory* h = history();
    if (!h)
        return {};
    GraphicBundle all = bundle(h->document());
    if (all.root.fonts.empty() &&
        std::ranges::all_of(all.nested, [](const auto& n) { return n.second.fonts.empty(); }))
        return {};
    embed_files(all, false);
    QJsonArray fonts;
    for (const ldoc::GraphicFont& f : all.root.fonts)
        fonts.append(QJsonObject{{"family", QString::fromStdString(f.family)},
                                 {"file", QString::fromStdString(f.file)}});
    return QStringLiteral("loadGraphicFonts(%1);")
        .arg(QString::fromUtf8(QJsonDocument(fonts).toJson(QJsonDocument::Compact)));
}

int Graphics::playhead() const {
    const ldoc::GraphicHistory* h = history();
    return h ? static_cast<int>(h->document().playhead) : 0;
}

QStringList Graphics::dataFields() const {
    const ldoc::GraphicHistory* h = history();
    if (!h)
        return {};
    QStringList fields;
    for (const std::string& field : h->document().data_fields())
        fields << QString::fromStdString(field);
    return fields;
}

QVariantList Graphics::graphics() const {
    QVariantList rows;
    if (!document_)
        return rows;
    for (const ldoc::SubdocRef& ref : document_->projectForBindings().graphics) {
        rows.append(QVariantMap{{QStringLiteral("id"), to_qt(ref.id)},
                                {QStringLiteral("name"), QString::fromStdString(ref.name)},
                                {QStringLiteral("open"), ref.id == open_}});
    }
    return rows;
}

std::vector<const ldoc::Layer*> Graphics::all_selected() const {
    std::vector<const ldoc::Layer*> out;
    if (const ldoc::GraphicHistory* h = history())
        for (const ldoc::Layer& l : h->document().layers)
            if (l.id == selected_layer_ || std::ranges::contains(also_selected_, l.id))
                out.push_back(&l);
    return out;
}

QStringList Graphics::selectedLayers() const {
    QStringList out;
    for (const ldoc::Layer* l : all_selected())
        out << to_qt(l->id);
    return out;
}

QString Graphics::selectedLayer() const {
    return to_qt(selected_layer_);
}

QVariantMap Graphics::selectedLayerDetails() const {
    const ldoc::Layer* l = selected();
    if (!l)
        return {};
    QVariantMap channels;
    for (const auto& [name, which] : kChannels)
        channels.insert(QLatin1String(name), channel_map(*channel_of(*l, which)));
    return QVariantMap{
        {QStringLiteral("id"), to_qt(l->id)},
        {QStringLiteral("name"), QString::fromStdString(l->name)},
        {QStringLiteral("kind"), QString::fromStdString(std::string{to_string(l->kind)})},
        {QStringLiteral("visible"), l->visible},
        {QStringLiteral("locked"), l->locked},
        {QStringLiteral("color"), hex(l->color)},
        {QStringLiteral("text"), QString::fromStdString(l->text)},
        {QStringLiteral("dataField"), QString::fromStdString(l->data_field)},
        {QStringLiteral("fontSize"), l->font_size},
        {QStringLiteral("source"), QString::fromStdString(l->source)},
        {QStringLiteral("mask"), to_qt(l->mask)},
        {QStringLiteral("look"), look_map(l->look)},
        {QStringLiteral("channels"), channels},
    };
}

bool Graphics::canUndo() const {
    const ldoc::GraphicHistory* h = history();
    return h && h->can_undo();
}

bool Graphics::canRedo() const {
    const ldoc::GraphicHistory* h = history();
    return h && h->can_redo();
}

bool Graphics::dirty() const {
    const ldoc::GraphicHistory* h = history();
    return h && h->dirty();
}

void Graphics::setProject(const std::filesystem::path& dir) {
    saveAll();
    rehearse(false);
    bench_.clear();
    open_ = {};
    selected_layer_ = {};
    also_selected_.clear();
    dir_ = dir;
    // A project from another machine, or from a build with an older renderer.
    write_pages();
    emitAllChanged();
    emit listChanged();
    emit selectionChanged();
}

QString Graphics::adopt(GraphicBundle bundle) {
    if (dir_.empty()) {
        emit notice(tr("Open a project before making a graphic."));
        return {};
    }
    // New ids throughout: the same template used twice is two graphics.
    std::map<std::string, ldoc::Id> renamed;
    for (const auto& [id, g] : bundle.nested)
        renamed.emplace(id.to_string(), ldoc::Id::generate());
    std::vector<ldoc::Graphic> all;
    for (auto& [id, g] : bundle.nested) {
        g.id = renamed.at(id.to_string());
        all.push_back(std::move(g));
    }
    bundle.root.id = ldoc::Id::generate();
    all.push_back(std::move(bundle.root));

    for (ldoc::Graphic& g : all) {
        for (ldoc::Layer& l : g.layers)
            if (const auto it = renamed.find(l.source);
                l.kind == ldoc::LayerKind::Composition && it != renamed.end())
                l.source = it->second.to_string();
        if (const auto r = ldoc::save_graphic(dir_, g, 0); !r) {
            emit notice(tr("The graphic could not be written: %1")
                            .arg(QString::fromStdString(r.error())));
            return {};
        }
    }
    if (document_) {
        std::vector<ldoc::Command> commands;
        std::size_t at = document_->projectForBindings().graphics.size();
        for (const ldoc::Graphic& g : all) {
            ldoc::SubdocRef ref;
            ref.id = g.id;
            ref.name = g.name;
            commands.push_back(ldoc::AddGraphicRef{std::move(ref), at++});
        }
        document_->runCommand(commands.size() == 1
                                  ? commands.front()
                                  : ldoc::make_batch(std::move(commands),
                                                     "Add '" + all.back().name + "'"));
    }
    write_pages();
    const QString id = to_qt(all.back().id);
    openGraphic(id);
    return id;
}

QString Graphics::createGraphic(const QString& name) {
    ldoc::Graphic g;
    g.name = name.isEmpty() ? tr("Graphic").toStdString() : name.toStdString();
    g.width = preference("graphicWidth").toInt();
    g.height = preference("graphicHeight").toInt();
    const QString rate = preference("graphicRate").toString();
    g.fps = {rate.section(QLatin1Char('/'), 0, 0).toInt(), rate.section(QLatin1Char('/'), 1).toInt()};
    g.duration = std::max<ldoc::Frame>(
        1, std::llround(preference("graphicSeconds").toDouble() * g.fps.hz()));
    return adopt({std::move(g), {}});
}

QString Graphics::duplicateGraphic() {
    const ldoc::GraphicHistory* h = history();
    if (!h)
        return {};
    // What it plays is shared with the original, not copied.
    ldoc::Graphic g = h->document();
    g.name = tr("%1 copy").arg(QString::fromStdString(g.name)).toStdString();
    return adopt({std::move(g), {}});
}

void Graphics::renameGraphic(const QString& name) {
    if (!history() || name.trimmed().isEmpty())
        return;
    if (run(ldoc::SetGraphicName{name.trimmed().toStdString()}) && document_)
        document_->runCommand(ldoc::RenameGraphicRef{open_, name.trimmed().toStdString()});
    emit listChanged();
}

void Graphics::removeGraphic() {
    ldoc::GraphicHistory* h = history();
    if (!h || !document_)
        return;
    write(*h);
    const ldoc::Id gone = open_;
    rehearse(false);
    open_ = {};
    selected_layer_ = {};
    also_selected_.clear();
    bench_.close_graphic(gone);
    document_->runCommand(ldoc::RemoveGraphicRef{gone});
    emitAllChanged();
    emit listChanged();
    emit selectionChanged();
}

void Graphics::setFormat(int width, int height, double fps, int duration) {
    const ldoc::GraphicHistory* h = history();
    if (!h)
        return;
    const ldoc::Graphic& g = h->document();
    ldoc::Fps rate = g.fps;
    if (std::abs(fps - g.fps.hz()) > 0.005) {
        // 29.97 and its relations are fractions, and rounding them drifts a frame a minute.
        const double whole = std::round(fps);
        rate = std::abs(fps - whole) < 0.005
                   ? ldoc::Fps{static_cast<std::int32_t>(whole), 1}
                   : ldoc::Fps{static_cast<std::int32_t>(std::ceil(fps)) * 1000, 1001};
    }
    duration = std::max(1, duration);
    std::vector<ldoc::GraphicCommand> commands;
    // Shortened past where it holds, it holds on its last frame.
    if (g.stop && *g.stop > duration)
        commands.push_back(ldoc::SetGraphicPlayout{
            duration, g.loop && *g.loop < duration ? g.loop : std::nullopt});
    else if (g.loop && *g.loop >= duration)
        commands.push_back(ldoc::SetGraphicPlayout{g.stop, std::nullopt});
    commands.push_back(
        ldoc::SetGraphicFormat{rate, std::max(1, width), std::max(1, height), duration});
    run(ldoc::make_graphic_batch(std::move(commands), "Change the graphic's format"));
    if (playhead() > duration)
        setPlayhead(duration);
}

void Graphics::openGraphic(const QString& id) {
    const ldoc::Id wanted = from_qt(id);
    if (wanted.is_nil())
        return;
    if (!bench_.graphic(wanted)) {
        auto loaded = ldoc::load_graphic(dir_, wanted);
        if (!loaded) {
            emit notice(tr("That graphic could not be opened: %1")
                            .arg(QString::fromStdString(loaded.error())));
            return;
        }
        bench_.open_graphic(std::move(*loaded));
    }
    if (open_ != wanted) {
        rehearse(false);
        test_values_.clear();
    }
    open_ = wanted;
    selected_layer_ = {};
    also_selected_.clear();
    for (const ldoc::GraphicFont& f : history()->document().fonts)
        QFontDatabase::addApplicationFont(QString::fromStdString(f.file));
    emitAllChanged();
    emit listChanged();
    emit selectionChanged();
}

bool Graphics::write(ldoc::GraphicHistory& h) {
    if (const auto r = ldoc::save_graphic(dir_, h.document(), 0); !r) {
        emit notice(tr("The graphic could not be saved: %1")
                        .arg(QString::fromStdString(r.error())));
        return false;
    }
    h.note_saved();
    return true;
}

void Graphics::save() {
    ldoc::GraphicHistory* h = history();
    if (!h || dir_.empty())
        return;
    if (write(*h))
        write_pages(open_);
    emit historyChanged();
}

void Graphics::saveAll() {
    if (dir_.empty())
        return;
    std::vector<ldoc::Id> saved_ids;
    for (const ldoc::Id& id : bench_.open_graphics())
        if (ldoc::GraphicHistory* h = bench_.graphic(id); h && h->dirty())
            if (write(*h))
                saved_ids.push_back(id);
    if (saved_ids.empty())
        return;
    if (saved_ids.size() == 1)
        write_pages(saved_ids.front());
    else
        write_pages();
    emit historyChanged();
}

void Graphics::write_pages(const ldoc::Id& only) {
    if (dir_.empty() || !document_)
        return;
    // From the files and not from what is being edited: unsaved work does not go on air.
    std::map<ldoc::Id, std::optional<ldoc::Graphic>> loaded_cache;
    const auto saved = [&](const ldoc::Id& id) -> std::optional<ldoc::Graphic> {
        if (const auto it = loaded_cache.find(id); it != loaded_cache.end())
            return it->second;
        auto loaded = ldoc::load_graphic(dir_, id);
        auto res = loaded ? std::optional{std::move(*loaded)} : std::nullopt;
        loaded_cache.emplace(id, res);
        return res;
    };
    bool wrote = false;
    for (const ldoc::SubdocRef& ref : document_->projectForBindings().graphics) {
        auto root = saved(ref.id);
        if (!root)
            continue;
        // Where the editor was looking is no reason for a source to load its page again.
        root->playhead = 0;
        GraphicBundle all = bundle_graphic(std::move(*root), saved);
        if (!only.is_nil() && ref.id != only && !all.nested.contains(only))
            continue;
        for (auto& [id, g] : all.nested)
            g.playhead = 0;
        embed_files(all, false);
        const QByteArray page =
            graphic_page(QString::fromStdString(all.root.name),
                         QStringLiteral("openGraphic(%1);").arg(open_arguments(all)))
                .toUtf8();
        const QString path = QString::fromStdString(air_page_path(dir_, ref.id).string());
        QFile old(path);
        if (page.isEmpty() || (old.open(QIODevice::ReadOnly) && old.readAll() == page))
            continue;
        old.close();
        QDir().mkpath(QFileInfo(path).path());
        if (write_whole(path, page))
            wrote = true;
        else
            emit notice(tr("The page could not be written to %1.").arg(path));
    }
    if (wrote)
        emit published();
}

bool Graphics::run(const ldoc::GraphicCommand& command, const QString& gesture,
                   bool transform_only) {
    ldoc::GraphicHistory* h = history();
    if (!h)
        return false;
    const bool was_undo = h->can_undo();
    const bool was_redo = h->can_redo();
    const bool was_dirty = h->dirty();
    const auto applied = gesture.isEmpty() ? h->run(command)
                                           : h->run(command, gesture.toStdString());
    if (!applied) {
        emit notice(QString::fromStdString(applied.error()));
        return false;
    }
    invalidateCaches();
    if (transform_only) {
        if (rehearsing_)
            rehearse(false);
        emit frameChanged();
        emit stageChanged();
        if (was_undo != h->can_undo() || was_redo != h->can_redo() || was_dirty != h->dirty())
            emit historyChanged();
        return true;
    }
    emit changed();
    emit selectionChanged();
    return true;
}

void Graphics::undo() {
    ldoc::GraphicHistory* h = history();
    if (!h)
        return;
    if (const auto r = h->undo(); !r) {
        emit notice(QString::fromStdString(r.error()));
        return;
    }
    emitAllChanged();
    emit selectionChanged();
}

void Graphics::redo() {
    ldoc::GraphicHistory* h = history();
    if (!h)
        return;
    if (const auto r = h->redo(); !r) {
        emit notice(QString::fromStdString(r.error()));
        return;
    }
    emitAllChanged();
    emit selectionChanged();
}

void Graphics::endGesture() {
    if (ldoc::GraphicHistory* h = history())
        h->end_gesture();
}

void Graphics::setPlayhead(int frame) {
    ldoc::GraphicHistory* h = history();
    if (!h)
        return;
    const ldoc::Frame next = std::clamp<ldoc::Frame>(frame, 0, h->document().duration);
    if (h->document().playhead == next)
        return;
    // Not a command, for the same reason the timeline's playhead is not one.
    const_cast<ldoc::Graphic&>(h->document()).playhead = next;
    frame_stale_ = true;
    stage_script_stale_ = true;
    emit playheadChanged();
    emit frameChanged();
}

void Graphics::addLayer(const QString& kind) {
    const ldoc::GraphicHistory* h = history();
    if (!h)
        return;
    const ldoc::Graphic& g = h->document();

    ldoc::Layer l;
    l.id = ldoc::Id::generate();
    if (kind == QLatin1String("image")) {
        emit notice(tr("Choose a picture, or drop one on the stage."));
        return;
    }
    l.kind = kind == QLatin1String("text")      ? ldoc::LayerKind::Text
             : kind == QLatin1String("ellipse") ? ldoc::LayerKind::Ellipse
                                                : ldoc::LayerKind::Rect;
    l.name = QStringLiteral("%1 %2")
                 .arg(kind.isEmpty() ? QStringLiteral("Layer") : kind)
                 .arg(g.layers.size() + 1)
                 .toStdString();

    // Something visible, placed in the lower third where a broadcast graphic usually lands.
    // A layer added at 0x0 looks like nothing happened.
    l.x.constant = g.width * 0.08;
    l.y.constant = g.height * 0.72;
    l.width.constant = g.width * 0.40;
    l.height.constant = l.kind == ldoc::LayerKind::Text ? 64.0 : g.height * 0.10;
    l.opacity.constant = 1.0;
    if (l.kind == ldoc::LayerKind::Text) {
        l.text = tr("Text").toStdString();
        l.color = 0xFFFFFF;
    } else {
        l.color = 0x1D4E89;
    }

    insert_layer(std::move(l));
}

void Graphics::insert_layer(ldoc::Layer l) {
    const ldoc::Id id = l.id;
    if (run(ldoc::AddLayer{std::move(l), history()->document().layers.size()}))
        selectLayer(to_qt(id));
}

void Graphics::addImage(const QString& path) {
    const ldoc::GraphicHistory* h = history();
    const QString file = path.startsWith(QLatin1String("file:")) ? QUrl(path).toLocalFile() : path;
    if (!h || file.isEmpty())
        return;
    if (!QFileInfo(file).isFile()) {
        emit notice(tr("There is no picture at %1.").arg(file));
        return;
    }
    const ldoc::Graphic& g = h->document();
    ldoc::Layer l;
    l.id = ldoc::Id::generate();
    l.kind = ldoc::LayerKind::Image;
    l.name = QFileInfo(file).completeBaseName().toStdString();
    l.source = QFileInfo(file).absoluteFilePath().toStdString();
    l.opacity.constant = 1.0;
    // Its own size, or as much of it as fits.
    QSizeF size = QImageReader(file).size();
    if (size.isEmpty())
        size = {g.width * 0.25, g.width * 0.25};
    if (size.width() > g.width || size.height() > g.height)
        size.scale(g.width, g.height, Qt::KeepAspectRatio);
    l.width.constant = std::round(size.width());
    l.height.constant = std::round(size.height());
    l.x.constant = std::round((g.width - size.width()) / 2);
    l.y.constant = std::round((g.height - size.height()) / 2);
    insert_layer(std::move(l));
}

QVariantList Graphics::compositionChoices() const {
    QVariantList out;
    if (!history() || !document_)
        return out;
    const auto look = [this](const ldoc::Id& id) { return find(id); };
    for (const ldoc::SubdocRef& ref : document_->projectForBindings().graphics)
        if (!would_nest_itself(open_, ref.id, look))
            out.append(QVariantMap{{"id", to_qt(ref.id)},
                                   {"name", QString::fromStdString(ref.name)}});
    return out;
}

void Graphics::addComposition(const QString& graphicId) {
    const ldoc::Id id = from_qt(graphicId);
    if (!history() || id.is_nil())
        return;
    const auto inner = find(id);
    if (!inner)
        return;
    if (would_nest_itself(open_, id, [this](const ldoc::Id& i) { return find(i); })) {
        emit notice(tr("'%1' already plays this graphic, so it cannot play inside it.")
                        .arg(QString::fromStdString(inner->name)));
        return;
    }
    ldoc::Layer l;
    l.id = ldoc::Id::generate();
    l.kind = ldoc::LayerKind::Composition;
    l.name = inner->name;
    l.source = id.to_string();
    l.width.constant = inner->width;
    l.height.constant = inner->height;
    l.opacity.constant = 1.0;
    insert_layer(std::move(l));
}

void Graphics::duplicateSelectedLayer() {
    std::vector<ldoc::GraphicCommand> commands;
    QStringList copies;
    for (const ldoc::Layer* l : all_selected()) {
        ldoc::Layer copy = *l;
        copy.id = ldoc::Id::generate();
        copy.name += " copy";
        copy.locked = false;
        copies << to_qt(copy.id);
        commands.push_back(
            ldoc::AddLayer{std::move(copy), history()->document().layers.size() + commands.size()});
    }
    if (!commands.empty() && run(ldoc::make_graphic_batch(std::move(commands), "Duplicate")))
        selectLayers(copies);
}

void Graphics::reorderLayer(const QString& id, int index) {
    const ldoc::GraphicHistory* h = history();
    if (!h || h->document().layers.empty())
        return;
    const auto& layers = h->document().layers;
    const auto at = std::ranges::find(layers, from_qt(id), &ldoc::Layer::id);
    const auto to = std::clamp<std::ptrdiff_t>(index, 0, std::ssize(layers) - 1);
    if (at != layers.end() && at - layers.begin() != to)
        run(ldoc::MoveLayer{at->id, static_cast<std::size_t>(to)});
}

void Graphics::removeSelectedLayer() {
    const auto gone = all_selected();
    if (gone.empty())
        return;
    // Whatever they masked is shown whole again, in the same step.
    std::vector<ldoc::GraphicCommand> commands;
    for (const ldoc::Layer& l : history()->document().layers)
        if (std::ranges::contains(gone, l.mask, &ldoc::Layer::id))
            commands.push_back(ldoc::SetLayer{l.id, l.name, l.visible, l.locked, l.color, l.text,
                                              l.data_field, l.font_size, l.source, l.look, {}});
    for (const ldoc::Layer* l : gone)
        commands.push_back(ldoc::RemoveLayer{l->id});
    if (!run(ldoc::make_graphic_batch(std::move(commands), "Remove layer")))
        return;
    selected_layer_ = {};
    also_selected_.clear();
    emit selectionChanged();
}

void Graphics::selectLayer(const QString& id) {
    selectLayers({id});
}

void Graphics::selectLayers(const QStringList& ids) {
    also_selected_.clear();
    for (const QString& id : ids)
        also_selected_.push_back(from_qt(id));
    selected_layer_ = {};
    if (!also_selected_.empty()) {
        selected_layer_ = also_selected_.back();
        also_selected_.pop_back();
    }
    frame_stale_ = true;
    rehearse(false); // Picking a layer is going back to work on it.
    emit selectionChanged();
    emit frameChanged();
}

void Graphics::toggleLayer(const QString& id) {
    QStringList ids = selectedLayers();
    // The leading one last, where `selectLayers` looks for it.
    if (ids.removeOne(selectedLayer()))
        ids << selectedLayer();
    if (!ids.removeOne(id))
        ids << id;
    selectLayers(ids);
}

void Graphics::leadWith(const QString& id) {
    QStringList ids = selectedLayers();
    if (ids.removeOne(id))
        selectLayers(ids << id);
}

namespace {

/// Give one channel of a layer this value at a frame, if it does not have it already.
/// Returns true if a new keyframe was inserted (so the timeline must rebuild its key rows).
bool change_at(std::vector<ldoc::GraphicCommand>& commands, const ldoc::Layer& l,
               ldoc::ChannelId which, double value, ldoc::Frame at) {
    const ldoc::Channel& current = *channel_of(l, which);
    // A drag straight across changes x and not y. Writing y anyway would put a keyframe on
    // a channel nobody touched.
    if (current.value_at(at) == value)
        return false;
    // A layer with keyframes changes at the playhead rather than in its constant, because
    // the curve would go on overriding the constant and the drag would appear to do nothing.
    ldoc::Channel next = current;
    bool inserted = false;
    if (next.keys.empty()) {
        next.constant = value;
    } else {
        const auto key = std::ranges::find(next.keys, at, &ldoc::Keyframe::at);
        if (key != next.keys.end()) {
            key->value = value;
        } else {
            const auto after = std::ranges::upper_bound(next.keys, at, {}, &ldoc::Keyframe::at);
            next.keys.insert(after, ldoc::Keyframe{at, value, true});
            inserted = true;
        }
    }
    commands.push_back(ldoc::SetChannel{l.id, which, std::move(next)});
    return inserted;
}

/// The upright box around a layer, which for a turned one is bigger than the layer.
QRectF bounds_at(const ldoc::Layer& l, ldoc::Frame at) {
    const double width = l.width.value_at(at), height = l.height.value_at(at);
    const double turn = l.rotation.value_at(at) * std::numbers::pi / 180;
    const double c = std::abs(std::cos(turn)), s = std::abs(std::sin(turn));
    const double w = width * c + height * s, h = width * s + height * c;
    return {l.x.value_at(at) + (width - w) / 2, l.y.value_at(at) + (height - h) / 2, w, h};
}

} // namespace

void Graphics::setAtPlayhead(
    std::initializer_list<std::pair<ldoc::ChannelId, double>> values,
    const QString& description, const QString& gesture) {
    const ldoc::Layer* l = selected();
    if (!l)
        return;
    std::vector<ldoc::GraphicCommand> commands;
    bool inserted_key = false;
    for (const auto& [which, value] : values)
        inserted_key =
            change_at(commands, *l, which, value, history()->document().playhead) || inserted_key;
    if (!commands.empty())
        run(ldoc::make_graphic_batch(std::move(commands), description.toStdString()), gesture,
            !inserted_key);
}

void Graphics::setChannelValue(const QString& channel, double value) {
    for (const auto& [name, which] : kChannels)
        if (channel == QLatin1String(name)) {
            if (which == ldoc::ChannelId::Width || which == ldoc::ChannelId::Height)
                value = std::max(1.0, value);
            setAtPlayhead({{which, value}}, tr("Change %1").arg(channel), {});
        }
}

void Graphics::moveSelectedLayer(double x, double y) {
    const ldoc::Layer* lead = selected();
    if (!lead)
        return;
    const ldoc::Frame at = history()->document().playhead;
    const double dx = x - lead->x.value_at(at), dy = y - lead->y.value_at(at);
    const auto layers = all_selected();
    std::vector<ldoc::GraphicCommand> commands;
    bool inserted_key = false;
    for (const ldoc::Layer* l : layers) {
        if (l != lead && l->locked)
            continue;
        inserted_key = change_at(commands, *l, ldoc::ChannelId::X,
                                 l == lead ? x : l->x.value_at(at) + dx, at) ||
                       inserted_key;
        inserted_key = change_at(commands, *l, ldoc::ChannelId::Y,
                                 l == lead ? y : l->y.value_at(at) + dy, at) ||
                       inserted_key;
    }
    if (commands.empty())
        return;
    const QString what = layers.size() > 1 ? tr("Move %1 layers").arg(layers.size())
                                           : tr("Move '%1'").arg(QString::fromStdString(lead->name));
    run(ldoc::make_graphic_batch(std::move(commands), what.toStdString()),
        QStringLiteral("layer.move:%1").arg(to_qt(selected_layer_)), !inserted_key);
}

void Graphics::alignSelectedLayers(bool across, int side) {
    const auto layers = all_selected();
    if (layers.empty())
        return;
    const ldoc::Graphic& g = history()->document();
    const ldoc::Frame at = g.playhead;
    QRectF whole{0, 0, static_cast<double>(g.width), static_cast<double>(g.height)};
    if (layers.size() > 1) {
        whole = bounds_at(*layers.front(), at);
        for (const ldoc::Layer* l : layers)
            whole |= bounds_at(*l, at);
    }
    const double share = (std::clamp(side, -1, 1) + 1) / 2.0;
    std::vector<ldoc::GraphicCommand> commands;
    for (const ldoc::Layer* l : layers) {
        if (l->locked)
            continue;
        // As far as what is seen of it has to go, so has the layer.
        const QRectF b = bounds_at(*l, at);
        if (across)
            change_at(commands, *l, ldoc::ChannelId::X,
                      l->x.value_at(at) - b.x() + whole.x() + (whole.width() - b.width()) * share,
                      at);
        else
            change_at(commands, *l, ldoc::ChannelId::Y,
                      l->y.value_at(at) - b.y() + whole.y() + (whole.height() - b.height()) * share,
                      at);
    }
    endGesture();
    if (!commands.empty())
        run(ldoc::make_graphic_batch(std::move(commands), tr("Align").toStdString()));
}

void Graphics::resizeSelectedLayer(double x, double y, double width, double height) {
    if (const ldoc::Layer* l = selected()) {
        setAtPlayhead({{ldoc::ChannelId::X, x},
                       {ldoc::ChannelId::Y, y},
                       {ldoc::ChannelId::Width, std::max(1.0, width)},
                       {ldoc::ChannelId::Height, std::max(1.0, height)}},
                      tr("Resize '%1'").arg(QString::fromStdString(l->name)),
                      QStringLiteral("layer.resize:%1").arg(to_qt(selected_layer_)));
    }
}

void Graphics::setLayerProperty(const QString& key, const QVariant& value) {
    const ldoc::Layer* l = selected();
    if (!l)
        return;
    // SetLayer carries the whole value, so every field has to be filled from the current one or
    // the ones not being edited would be reset.
    ldoc::SetLayer edit{l->id,    l->name,       l->visible,     l->locked,
                        l->color, l->text,       l->data_field,  l->font_size,
                        l->source, l->look,      l->mask};

    if (key == QLatin1String("name"))
        edit.name = value.toString().toStdString();
    else if (key == QLatin1String("text"))
        edit.text = value.toString().toStdString();
    else if (key == QLatin1String("dataField"))
        edit.data_field = value.toString().toStdString();
    else if (key == QLatin1String("fontSize"))
        edit.font_size = value.toDouble();
    else if (key == QLatin1String("visible"))
        edit.visible = value.toBool();
    else if (key == QLatin1String("locked"))
        edit.locked = value.toBool();
    else if (key == QLatin1String("color"))
        edit.color = value.toString().mid(1).toUInt(nullptr, 16) & 0xFFFFFF;
    else if (key == QLatin1String("source"))
        edit.source = value.toString().toStdString();
    else if (key == QLatin1String("mask"))
        edit.mask = from_qt(value.toString());
    else if (!set_look(edit.look, key, value))
        return;

    run(edit);
}

bool Graphics::hasKeyframe(const QString& channel) const {
    const ldoc::Layer* l = selected();
    const ldoc::GraphicHistory* h = history();
    if (!l || !h)
        return false;
    for (const auto& [name, which] : kChannels) {
        if (channel != QLatin1String(name))
            continue;
        const ldoc::Channel* c = channel_of(*l, which);
        return std::ranges::any_of(c->keys, [at = h->document().playhead](
                                                const ldoc::Keyframe& k) { return k.at == at; });
    }
    return false;
}

void Graphics::setKeyframe(const QString& channel, bool on) {
    const ldoc::Layer* l = selected();
    ldoc::GraphicHistory* h = history();
    if (!l || !h)
        return;
    const ldoc::Frame at = h->document().playhead;

    for (const auto& [name, which] : kChannels) {
        if (channel != QLatin1String(name))
            continue;
        const ldoc::Channel* current = channel_of(*l, which);
        ldoc::Channel next = *current;
        const auto existing = std::ranges::find(next.keys, at, &ldoc::Keyframe::at);

        if (on) {
            if (existing != next.keys.end())
                return; // already keyed here
            // The value it has at this frame, so adding a key never moves anything: the curve
            // through it is the same curve until the operator drags it.
            const double value = current->value_at(at);
            const auto after = std::ranges::upper_bound(next.keys, at, {}, &ldoc::Keyframe::at);
            next.keys.insert(after, ldoc::Keyframe{at, value, true});
        } else {
            if (existing == next.keys.end())
                return;
            // Removing the last key leaves the constant at the value the layer had, rather
            // than snapping back to whatever it was before it was ever animated.
            const double value = current->value_at(at);
            next.keys.erase(existing);
            if (next.keys.empty())
                next.constant = value;
        }
        run(ldoc::SetChannel{selected_layer_, which, std::move(next)});
        return;
    }
}

// ---- the timeline ----------------------------------------------------------------------------

void Graphics::edit_channels(const ldoc::Layer& layer, const QString& channel,
                             const std::function<bool(ldoc::Channel&)>& edit,
                             const QString& description, const QString& gesture) {
    std::vector<ldoc::GraphicCommand> commands;
    for (const auto& [name, which] : kChannels) {
        if (!channel.isEmpty() && channel != QLatin1String(name))
            continue;
        ldoc::Channel next = *channel_of(layer, which);
        if (edit(next))
            commands.push_back(ldoc::SetChannel{layer.id, which, std::move(next)});
    }
    if (!commands.empty())
        run(ldoc::make_graphic_batch(std::move(commands), description.toStdString()), gesture);
}

bool Graphics::moveKeyframe(const QString& layer, const QString& channel, int from, int to) {
    const ldoc::GraphicHistory* h = history();
    const ldoc::Layer* l = h ? h->document().layer(from_qt(layer)) : nullptr;
    if (!l || l->locked || from == to)
        return false;
    to = std::clamp(to, 0, static_cast<int>(h->document().duration));
    // Two keys cannot share a frame, and landing on one must not erase it: the drag passes over.
    for (const auto& [name, which] : kChannels) {
        const ldoc::Channel& c = *channel_of(*l, which);
        const auto at = [&c](int f) {
            return std::ranges::contains(c.keys, ldoc::Frame{f}, &ldoc::Keyframe::at);
        };
        if ((channel.isEmpty() || channel == QLatin1String(name)) && at(from) && at(to))
            return false;
    }
    edit_channels(*l, channel, [&](ldoc::Channel& c) {
        const auto key = std::ranges::find(c.keys, ldoc::Frame{from}, &ldoc::Keyframe::at);
        if (key == c.keys.end())
            return false;
        key->at = to;
        std::ranges::sort(c.keys, {}, &ldoc::Keyframe::at);
        return true;
    }, tr("Move keyframe"), QStringLiteral("key.move:%1:%2").arg(layer, channel));
    return true;
}

void Graphics::removeKeyframe(const QString& layer, const QString& channel, int at) {
    const ldoc::GraphicHistory* h = history();
    const ldoc::Layer* l = h ? h->document().layer(from_qt(layer)) : nullptr;
    if (!l)
        return;
    edit_channels(*l, channel, [at](ldoc::Channel& c) {
        const auto key = std::ranges::find(c.keys, ldoc::Frame{at}, &ldoc::Keyframe::at);
        if (key == c.keys.end())
            return false;
        // The last one leaves the layer where it was, as unkeying from the footer does.
        if (c.keys.size() == 1)
            c.constant = key->value;
        c.keys.erase(key);
        return true;
    }, tr("Remove keyframe"));
}

void Graphics::setKeyframeEase(const QString& layer, const QString& channel, int at,
                               const QString& ease) {
    const ldoc::GraphicHistory* h = history();
    const ldoc::Layer* l = h ? h->document().layer(from_qt(layer)) : nullptr;
    const auto curve = ldoc::ease_from_string(ease.toStdString());
    if (!l || !curve)
        return;
    edit_channels(*l, channel, [&](ldoc::Channel& c) {
        const auto key = std::ranges::find(c.keys, ldoc::Frame{at}, &ldoc::Keyframe::at);
        if (key == c.keys.end() || key->ease == *curve)
            return false;
        key->ease = *curve;
        return true;
    }, tr("Change easing"));
}

void Graphics::setLayerSpan(const QString& layer, int in, int out, bool withKeys) {
    const ldoc::GraphicHistory* h = history();
    const ldoc::Layer* l = h ? h->document().layer(from_qt(layer)) : nullptr;
    if (!l)
        return;
    in = std::max(0, in);
    ldoc::Frame shift = withKeys ? in - l->in : 0;
    for (const auto& [name, which] : kChannels)
        if (const auto& keys = channel_of(*l, which)->keys; !keys.empty())
            shift = std::max(shift, -keys.front().at);
    if (withKeys) {
        // A key already at zero stops the whole layer, rather than the bar sliding off its keys.
        in = static_cast<int>(l->in + shift);
        if (out >= 0 && l->out)
            out = static_cast<int>(*l->out + shift);
    }
    std::vector<ldoc::GraphicCommand> commands;
    commands.push_back(ldoc::SetLayerSpan{
        l->id, in, out < 0 ? std::nullopt
                           : std::optional<ldoc::Frame>{std::max(out, in + 1)}});
    if (withKeys && shift != 0)
        for (const auto& [name, which] : kChannels) {
            ldoc::Channel next = *channel_of(*l, which);
            if (next.keys.empty())
                continue;
            for (ldoc::Keyframe& k : next.keys)
                k.at += shift;
            commands.push_back(ldoc::SetChannel{l->id, which, std::move(next)});
        }
    run(ldoc::make_graphic_batch(std::move(commands), "Retime '" + l->name + "'"),
        QStringLiteral("layer.span:%1").arg(layer));
}

void Graphics::setPlayout(int stop, int loop) {
    const auto frame = [](int f) {
        return f < 0 ? std::nullopt : std::optional<ldoc::Frame>{f};
    };
    run(ldoc::SetGraphicPlayout{frame(stop), frame(loop)}, QStringLiteral("graphic.playout"));
}

// ---- fields, script and rehearsal ------------------------------------------------------------

QVariantList Graphics::fields() const {
    QVariantList out;
    const ldoc::GraphicHistory* h = history();
    if (!h)
        return out;
    const ldoc::Graphic& g = h->document();
    const auto add = [&](const ldoc::GraphicField& f, bool declared) {
        const QString key = QString::fromStdString(f.key);
        QStringList options;
        for (const std::string& option : f.options)
            options << QString::fromStdString(option);
        const QString value = QString::fromStdString(f.value);
        out.append(QVariantMap{{"key", key},
                               {"label", QString::fromStdString(f.label)},
                               {"type", QString::fromStdString(f.type)},
                               {"value", value},
                               {"options", options},
                               {"declared", declared},
                               {"test", test_values_.value(key, value)}});
    };
    for (const ldoc::GraphicField& f : g.fields)
        add(f, true);
    for (const std::string& key : g.data_fields())
        if (!std::ranges::contains(g.fields, key, &ldoc::GraphicField::key)) {
            const auto l = std::ranges::find(g.layers, key, &ldoc::Layer::data_field);
            add({key, {}, l->kind == ldoc::LayerKind::Image ? "image" : "text", l->text, {}},
                false);
        }
    return out;
}

QString Graphics::script() const {
    const ldoc::GraphicHistory* h = history();
    return h ? QString::fromStdString(h->document().script) : QString{};
}

void Graphics::setFields(const QVariantList& fields) {
    const ldoc::GraphicHistory* h = history();
    if (!h)
        return;
    ldoc::SetGraphicData data{{}, h->document().script, h->document().fonts};
    for (const QVariant& v : fields) {
        const QVariantMap m = v.toMap();
        ldoc::GraphicField f;
        f.key = m.value("key").toString().trimmed().toStdString();
        f.label = m.value("label").toString().toStdString();
        const QString type = m.value("type", "text").toString();
        f.type = type.toStdString();
        f.value = m.value("value").toString().toStdString();
        for (const QString& option : m.value("options").toStringList())
            if (!option.trimmed().isEmpty())
                f.options.push_back(option.trimmed().toStdString());
        data.fields.push_back(std::move(f));
    }
    run(std::move(data));
}

void Graphics::setScript(const QString& script) {
    const ldoc::GraphicHistory* h = history();
    if (h && script.toStdString() != h->document().script) {
        if (run(ldoc::SetGraphicData{h->document().fields, script.toStdString(),
                                     h->document().fonts}))
            emit scriptChanged();
    }
}

QStringList Graphics::fontFamilies() const {
    if (!font_families_stale_)
        return font_families_cache_;
    QStringList out;
    if (const ldoc::GraphicHistory* h = history())
        for (const ldoc::GraphicFont& f : h->document().fonts)
            out << QString::fromStdString(f.family);
    out.sort();
    static const QStringList installed = QFontDatabase::families();
    QSet<QString> seen(out.begin(), out.end());
    for (const QString& family : installed)
        if (!seen.contains(family))
            out << family;
    font_families_cache_ = std::move(out);
    font_families_stale_ = false;
    return font_families_cache_;
}

QString Graphics::addFont(const QString& path) {
    const ldoc::GraphicHistory* h = history();
    if (!h || path.isEmpty())
        return {};
    const int id = QFontDatabase::addApplicationFont(path);
    const QStringList families = QFontDatabase::applicationFontFamilies(id);
    if (id < 0 || families.isEmpty()) {
        emit notice(tr("%1 is not a font this machine can read.").arg(path));
        return {};
    }
    const std::string family = families.front().toStdString();
    auto fonts = h->document().fonts;
    if (!std::ranges::contains(fonts, ldoc::GraphicFont{family, path.toStdString()})) {
        fonts.push_back({family, path.toStdString()});
        if (run(ldoc::SetGraphicData{h->document().fields, h->document().script,
                                     std::move(fonts)})) {
            font_families_stale_ = true;
            emit fontsChanged();
        }
    }
    return families.front();
}

QString Graphics::values_json() const {
    QJsonObject values;
    for (const QVariant& v : fields()) {
        const QVariantMap f = v.toMap();
        values[f.value("key").toString()] = f.value("test").toString();
    }
    return QString::fromUtf8(QJsonDocument(values).toJson(QJsonDocument::Compact));
}

void Graphics::rehearse(bool on) {
    on = on && hasGraphic();
    if (rehearsing_ == on)
        return;
    rehearsing_ = on;
    problems_.clear();
    emit rehearsingChanged();
    emit problemsChanged();
    if (on) {
        GraphicBundle all = bundle(history()->document());
        for (auto& [id, g] : all.nested)
            g.fonts.clear();
        all.root.fonts.clear();
        emit stageCommand(QStringLiteral("openGraphic(%1, %2);")
                              .arg(open_arguments(all), values_json()));
    } else {
        emit stageCommand(stageScript());
    }
}

void Graphics::rehearsalCommand(const QString& command) {
    if (!rehearsing_)
        rehearse(true);
    if (!rehearsing_)
        return;
    if (command != QLatin1String("stop"))
        emit stageCommand(QStringLiteral("setFields(%1);").arg(values_json()));
    if (command == QLatin1String("play"))
        emit stageCommand(QStringLiteral("play();"));
    else if (command == QLatin1String("stop"))
        emit stageCommand(QStringLiteral("stop();"));
}

void Graphics::setTestValue(const QString& key, const QString& value) {
    test_values_.insert(key, value);
    emit fieldsChanged();
}

void Graphics::reportProblems(const QStringList& problems) {
    if (problems == problems_)
        return;
    problems_ = problems;
    emit problemsChanged();
}

// ---- templates and export --------------------------------------------------------------------

QVariantList Graphics::templates() const {
    QVariantList out;
    const auto list = [&out](const QString& folder, bool mine) {
        for (const QFileInfo& file :
             QDir(folder).entryInfoList({QStringLiteral("*.json")}, QDir::Files, QDir::Name))
            out.append(QVariantMap{{"id", file.filePath()},
                                   {"name", file.completeBaseName()},
                                   {"mine", mine}});
    };
    list(kBuiltIn, false);
    if (!g_templates.empty())
        list(QString::fromStdString(g_templates.string()), true);
    return out;
}

QString Graphics::createFromTemplate(const QString& id) {
    QFile file(id);
    if (!std::ranges::any_of(templates(), [&](const QVariant& t) {
            return t.toMap().value("id").toString() == id;
        }) || !file.open(QIODevice::ReadOnly)) {
        emit notice(tr("That template is no longer there."));
        return {};
    }
    auto bundle = bundle_from_json(file.readAll());
    if (!bundle) {
        emit notice(bundle.error());
        return {};
    }
    return adopt(std::move(*bundle));
}

void Graphics::saveAsTemplate() {
    const ldoc::GraphicHistory* h = history();
    if (!h || g_templates.empty())
        return;
    GraphicBundle all = bundle(h->document());
    // Its pictures and fonts go with it: a template is used in projects that never had them.
    if (const QStringList missing = embed_files(all, true); !missing.isEmpty()) {
        emit notice(tr("These files are missing: %1").arg(missing.join(QStringLiteral(", "))));
        return;
    }
    QString name = QString::fromStdString(all.root.name);
    name.replace(QLatin1Char('/'), QLatin1Char('-'));
    const QDir dir(QString::fromStdString(g_templates.string()));
    QDir().mkpath(dir.path());
    // Never over one already kept.
    QString path = dir.filePath(name + QStringLiteral(".json"));
    for (int i = 2; QFile::exists(path); ++i)
        path = dir.filePath(QStringLiteral("%1 %2.json").arg(name).arg(i));
    if (!write_whole(path, bundle_to_json(all))) {
        emit notice(tr("The template could not be written to %1.").arg(path));
        return;
    }
    emit notice(tr("Saved '%1' as a template.").arg(name));
    emit templatesChanged();
}

void Graphics::removeTemplate(const QString& id) {
    const auto all = templates();
    if (std::ranges::any_of(all, [&](const QVariant& t) {
            return t.toMap().value("id").toString() == id && t.toMap().value("mine").toBool();
        }) && QFile::moveToTrash(id))
        emit templatesChanged();
}

QString Graphics::exportAs(const QString& format) {
    const ldoc::GraphicHistory* h = history();
    if (!h || dir_.empty())
        return {};
    const auto path = export_graphic(
        bundle(h->document()), format,
        QString::fromStdString((dir_ / "Exports" / "Graphics").string()));
    if (!path) {
        emit notice(tr("Not exported. %1").arg(path.error()));
        return {};
    }
    emit notice(tr("Exported %1").arg(*path));
    return *path;
}

QString Graphics::exportHtml() { return exportAs(QStringLiteral("html")); }

} // namespace munkicast::ui
