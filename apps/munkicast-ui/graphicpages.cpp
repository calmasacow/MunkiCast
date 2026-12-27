// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "graphicpages.hpp"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeDatabase>
#include <QRegularExpression>
#include <QSaveFile>

#include <ldoc/json.hpp>

#include <set>

namespace munkicast::ui {
namespace {

ldoc::Id id_of(const std::string& text) {
    const auto parsed = lc::Ulid::parse(text);
    return parsed ? *parsed : ldoc::Id{};
}

QString qs(const std::string& s) { return QString::fromStdString(s); }

QJsonObject object_of(const ldoc::Graphic& g) {
    return QJsonDocument::fromJson(QByteArray::fromStdString(ldoc::graphic_to_json(g, 0)))
        .object();
}

/// A JSON value as script. `<` is escaped because a page carries this inside a <script>, and a
/// layer whose text is "</script>" would otherwise end it.
QString script_of(const QJsonObject& o) {
    return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact))
        .replace(QLatin1Char('<'), QStringLiteral("\\u003c"));
}

/// Escape `<` in a JSON string so it can sit inside a `<script>` tag safely without round-
/// tripping through QJsonDocument.
QString script_from_json(const std::string& json) {
    QString out = QString::fromStdString(json);
    out.replace(QLatin1Char('<'), QStringLiteral("\\u003c"));
    return out;
}

QString nested_script(const GraphicBundle& bundle) {
    if (bundle.nested.empty())
        return QStringLiteral("{}");
    QString out = QStringLiteral("{");
    bool first = true;
    for (const auto& [id, g] : bundle.nested) {
        if (!first)
            out += QLatin1Char(',');
        first = false;
        out += QLatin1Char('"') + qs(id.to_string()) + QStringLiteral("\":") +
               script_from_json(ldoc::graphic_to_json(g, 0));
    }
    out += QLatin1Char('}');
    return out;
}

const QString& runtime() {
    static const QString cached = [] {
        QFile file(QStringLiteral(":/graphics/data/graphics-runtime.js"));
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString{};
    }();
    return cached;
}

QString data_url(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QStringLiteral("data:%1;base64,%2")
        .arg(QMimeDatabase().mimeTypeForFile(path).name(),
             QString::fromLatin1(file.readAll().toBase64()));
}

/// Every field an operator can fill, declared or only bound, with the text it starts as.
std::vector<ldoc::GraphicField> all_fields(const GraphicBundle& bundle) {
    std::vector<ldoc::GraphicField> out = bundle.root.fields;
    const auto add = [&out](const ldoc::Graphic& g) {
        for (const ldoc::Layer& l : g.layers) {
            if (l.data_field.empty() ||
                std::ranges::contains(out, l.data_field, &ldoc::GraphicField::key))
                continue;
            const bool image = l.kind == ldoc::LayerKind::Image;
            out.push_back({l.data_field, {}, image ? "image" : "text",
                           image ? std::string{} : l.text, {}});
        }
    };
    add(bundle.root);
    for (const auto& [id, g] : bundle.nested)
        add(g);
    return out;
}

QString label_of(const ldoc::GraphicField& f) { return qs(f.label.empty() ? f.key : f.label); }

QString safe_name(const std::string& name) {
    QString out = qs(name).trimmed();
    static const QRegularExpression bad(QStringLiteral("[^\\w .-]"),
                                        QRegularExpression::UseUnicodePropertiesOption);
    out.replace(bad, QStringLiteral("_"));
    while (out.startsWith(QLatin1Char('.')))
        out.remove(0, 1);
    return out.isEmpty() ? QStringLiteral("graphic") : out;
}

/// The definition SPX reads to build its form: one entry per field, by its own name.
QString spx_head(const GraphicBundle& bundle) {
    QJsonArray fields;
    for (const ldoc::GraphicField& f : all_fields(bundle)) {
        QJsonObject o{{"field", qs(f.key)}, {"title", label_of(f)}, {"value", qs(f.value)}};
        if (f.type == "number")
            o["ftype"] = "number";
        else if (f.type == "bool")
            o["ftype"] = "checkbox";
        else if (f.type == "choice") {
            o["ftype"] = "dropdown";
            QJsonArray items;
            for (const std::string& option : f.options)
                items.append(QJsonObject{{"text", qs(option)}, {"value", qs(option)}});
            o["items"] = items;
        } else
            o["ftype"] = "textfield";
        fields.append(o);
    }
    const QJsonObject definition{
        {"description", qs(bundle.root.name)}, {"playserver", "OVERLAY"}, {"playchannel", "1"},
        {"playlayer", "7"},  {"webplayout", "7"}, {"out", "manual"},
        {"dataformat", "json"}, {"steps", "1"}, {"uicolor", "2"}, {"DataFields", fields},
    };
    return QStringLiteral("<script>window.SPXGCTemplateDefinition = %1;</script>\n")
        .arg(script_of(definition));
}

QJsonObject ograf_schema(const GraphicBundle& bundle) {
    QJsonObject properties;
    int order = 0;
    for (const ldoc::GraphicField& f : all_fields(bundle)) {
        QJsonObject o{{"title", label_of(f)}, {"order", order++}};
        if (f.type == "number") {
            o["type"] = "number";
            bool ok = false;
            const double value = qs(f.value).toDouble(&ok);
            if (ok)
                o["default"] = value;
        } else if (f.type == "bool") {
            o["type"] = "boolean";
            o["default"] = f.value == "true";
        } else {
            o["type"] = "string";
            o["default"] = qs(f.value);
            if (f.type == "color") {
                o["gddType"] = "color-rrggbb";
                static const QRegularExpression rgb(QStringLiteral("^#[0-9a-f]{6}$"));
                if (!rgb.match(qs(f.value)).hasMatch())
                    o["default"] = "#ffffff";
            } else if (f.type == "image") {
                o["gddType"] = "file-path/image-path";
            } else if (f.type == "choice" && !f.options.empty()) {
                QJsonArray options;
                for (const std::string& option : f.options)
                    options.append(qs(option));
                o["enum"] = options;
                o["gddType"] = "select";
            } else {
                o["gddType"] = "single-line";
            }
        }
        properties[qs(f.key)] = o;
    }
    return {{"type", "object"}, {"properties", properties}};
}

/// An OGraf graphic is a web component. This one is a thin coat over the same renderer.
QString ograf_module(const GraphicBundle& bundle) {
    return runtime() + QStringLiteral(R"JS(
const GRAPHIC = %1;
const NESTED = %2;

export default class extends HTMLElement {
  async load(params) {
    const stage = document.createElement('div');
    this.style.cssText += ';display:block;position:absolute;inset:0;overflow:hidden';
    this.replaceChildren(stage);
    this.player = globalThis.MunkicastGraphic.create(stage, {
      size: () => ({ width: this.clientWidth || GRAPHIC.width,
                     height: this.clientHeight || GRAPHIC.height }),
    });
    this.resized = new ResizeObserver(() => this.player && this.player.fit());
    this.resized.observe(this);
    this.player.open(GRAPHIC, NESTED, (params && params.data) || {});
    await document.fonts.ready;
    return { statusCode: 200 };
  }
  async dispose() {
    if (this.resized) this.resized.disconnect();
    if (this.player) this.player.clear();
    this.player = null;
    this.replaceChildren();
    return { statusCode: 200 };
  }
  async updateAction(params) {
    if (!this.player) return { statusCode: 409, statusMessage: 'not loaded' };
    this.player.setFields((params && params.data) || {});
    return { statusCode: 200 };
  }
  async playAction(params) {
    if (!this.player) return { statusCode: 409, statusMessage: 'not loaded' };
    const p = params || {};
    const target = p.goto >= 0 ? p.goto
      : (this.step === undefined ? -1 : this.step) + (p.delta === undefined ? 1 : p.delta);
    // One step: playing past it is how a controller takes the graphic off.
    if (target >= 1) {
      await this.stopAction(p);
      return { statusCode: 200, currentStep: undefined };
    }
    this.step = 0;
    this.player.play();
    if (p.skipAnimation) this.player.skip();
    return { statusCode: 200, currentStep: 0 };
  }
  async stopAction(params) {
    this.step = undefined;
    if (!this.player) return { statusCode: 200 };
    if (params && params.skipAnimation) this.player.clear();
    else this.player.stop();
    return { statusCode: 200 };
  }
  async customAction() {
    return { statusCode: 404, statusMessage: 'this graphic has no custom actions' };
  }
}
)JS").arg(script_of(object_of(bundle.root)), nested_script(bundle));
}

} // namespace

bool write_whole(const QString& path, const QByteArray& bytes) {
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

GraphicBundle bundle_graphic(ldoc::Graphic root, const GraphicLookup& find) {
    GraphicBundle out{std::move(root), {}};
    const auto gather = [&](const auto& self, const ldoc::Graphic& g) -> void {
        for (const ldoc::Layer& l : g.layers) {
            if (l.kind != ldoc::LayerKind::Composition)
                continue;
            const ldoc::Id id = id_of(l.source);
            if (id.is_nil() || id == out.root.id || out.nested.contains(id))
                continue;
            if (auto inner = find(id)) {
                const auto at = out.nested.emplace(id, std::move(*inner)).first;
                self(self, at->second);
            }
        }
    };
    gather(gather, out.root);
    return out;
}

bool would_nest_itself(const ldoc::Id& outer, const ldoc::Id& inside, const GraphicLookup& find) {
    if (outer == inside)
        return true;
    const auto inner = find(inside);
    return inner && bundle_graphic(*inner, find).nested.contains(outer);
}

QStringList embed_files(GraphicBundle& bundle, bool pictures) {
    QStringList missing;
    const auto embed = [&missing](std::string& path) {
        if (path.empty() || path.starts_with("data:"))
            return !path.empty();
        const QString url = data_url(qs(path));
        if (url.isEmpty()) {
            missing << qs(path);
            return false;
        }
        path = url.toStdString();
        return true;
    };

    std::vector<ldoc::GraphicFont> fonts;
    std::set<std::string> known;
    const auto take = [&](ldoc::Graphic& g) {
        for (ldoc::GraphicFont& f : g.fonts)
            if (known.insert(f.family + '\n' + f.file).second && embed(f.file))
                fonts.push_back(f);
        g.fonts.clear();
        if (!pictures)
            return;
        for (ldoc::Layer& l : g.layers)
            if (l.kind == ldoc::LayerKind::Image)
                embed(l.source);
        for (ldoc::GraphicField& f : g.fields)
            if (f.type == "image" && !f.value.empty())
                embed(f.value);
    };
    take(bundle.root);
    for (auto& [id, g] : bundle.nested)
        take(g);
    bundle.root.fonts = std::move(fonts);
    missing.removeDuplicates();
    return missing;
}

QString show_arguments(const GraphicBundle& bundle, ldoc::Frame frame) {
    return QStringLiteral("%1, %2, %3")
        .arg(script_from_json(ldoc::graphic_to_json(bundle.root, 0)), QString::number(frame),
             nested_script(bundle));
}

QString open_arguments(const GraphicBundle& bundle) {
    return QStringLiteral("%1, %2")
        .arg(script_from_json(ldoc::graphic_to_json(bundle.root, 0)), nested_script(bundle));
}

QString graphic_page(const QString& title, const QString& body, const QString& head) {
    const QString player = runtime();
    if (player.isEmpty())
        return {};
    // The policy is what "offline" means: a graphic, its script included, can read the files it
    // was made from and reach nothing else.
    return QStringLiteral(R"HTML(<!doctype html>
<html>
<head>
<meta charset="utf-8">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; script-src 'unsafe-inline' 'unsafe-eval'; style-src 'unsafe-inline'; img-src file: data: blob:; font-src file: data:">
<title>%1</title>
%2<style>html,body{margin:0;padding:0;background:transparent;overflow:hidden}</style>
</head>
<body>
<div id="stage"></div>
<script>
)HTML").arg(title.toHtmlEscaped(), head) + player + body +
           QStringLiteral("\n</script>\n</body>\n</html>\n");
}

std::filesystem::path air_page_path(const std::filesystem::path& project,
                                    const ldoc::Id& graphic) {
    return project / "Graphics" / (graphic.to_string() + ".html");
}

std::expected<QString, QString> export_graphic(GraphicBundle bundle, const QString& format,
                                               const QString& folder) {
    const QStringList missing = embed_files(bundle, true);
    if (!missing.isEmpty())
        return std::unexpected(
            QStringLiteral("These files are missing: %1").arg(missing.join(QStringLiteral(", "))));
    const QString name = safe_name(bundle.root.name);
    const QDir dir(folder);
    if (!QDir().mkpath(folder))
        return std::unexpected(QStringLiteral("%1 could not be made.").arg(folder));
    const auto write = [](const QString& path, const QString& text)
        -> std::expected<QString, QString> {
        if (text.isEmpty())
            return std::unexpected(
                QStringLiteral("The graphics renderer is missing from this build."));
        if (!write_whole(path, text.toUtf8()))
            return std::unexpected(QStringLiteral("%1 could not be written.").arg(path));
        return path;
    };

    const QString open = QStringLiteral("openGraphic(%1);").arg(open_arguments(bundle));
    if (format == QLatin1String("html"))
        // Plays by itself, because nothing is there to tell it to.
        return write(dir.filePath(name + QStringLiteral(".html")),
                     graphic_page(qs(bundle.root.name), open + QStringLiteral("\nplay();")));
    if (format == QLatin1String("casparcg"))
        return write(dir.filePath(name + QStringLiteral("-casparcg.html")),
                     graphic_page(qs(bundle.root.name), open));
    if (format == QLatin1String("spx"))
        return write(dir.filePath(name + QStringLiteral("-spx.html")),
                     graphic_page(qs(bundle.root.name), open, spx_head(bundle)));
    if (format == QLatin1String("ograf")) {
        const QString into = dir.filePath(name + QStringLiteral("-ograf"));
        if (!QDir().mkpath(into))
            return std::unexpected(QStringLiteral("%1 could not be made.").arg(into));
        if (runtime().isEmpty())
            return write({}, {});
        if (const auto module = write(QDir(into).filePath(QStringLiteral("graphic.mjs")),
                                      ograf_module(bundle)); !module)
            return module;
        const QJsonObject manifest{
            {"$schema",
             "https://ograf.ebu.io/v1/specification/json-schemas/graphics/schema.json"},
            {"id", qs(bundle.root.id.to_string())},
            {"name", qs(bundle.root.name)},
            {"main", "graphic.mjs"},
            {"supportsRealTime", true},
            {"supportsNonRealTime", false},
            {"stepCount", 1},
            {"schema", ograf_schema(bundle)},
        };
        return write(QDir(into).filePath(name + QStringLiteral(".ograf.json")),
                     QString::fromUtf8(QJsonDocument(manifest).toJson()));
    }
    return std::unexpected(QStringLiteral("'%1' is not a format this build exports.").arg(format));
}

QByteArray bundle_to_json(const GraphicBundle& bundle) {
    QJsonArray nested;
    for (const auto& [id, g] : bundle.nested)
        nested.append(object_of(g));
    return QJsonDocument(QJsonObject{{"format", "munkicast.graphic-template"},
                                     {"graphic", object_of(bundle.root)},
                                     {"nested", nested}})
        .toJson();
}

std::expected<GraphicBundle, QString> bundle_from_json(const QByteArray& text) {
    const QJsonObject root = QJsonDocument::fromJson(text).object();
    if (root["format"].toString() != QLatin1String("munkicast.graphic-template"))
        return std::unexpected(QStringLiteral("That file is not a graphic template."));
    const auto read = [](const QJsonValue& value) {
        return ldoc::graphic_from_json(
            QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact).toStdString());
    };
    auto graphic = read(root["graphic"]);
    if (!graphic)
        return std::unexpected(qs(graphic.error()));
    GraphicBundle out{std::move(graphic->document), {}};
    for (const QJsonValue& value : root["nested"].toArray()) {
        auto inner = read(value);
        if (!inner)
            return std::unexpected(qs(inner.error()));
        const ldoc::Id id = inner->document.id;
        out.nested.insert_or_assign(id, std::move(inner->document));
    }
    return out;
}

} // namespace munkicast::ui
