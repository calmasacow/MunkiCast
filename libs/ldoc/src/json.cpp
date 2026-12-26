// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ldoc/json.hpp"

#include "json_detail.hpp"

#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>

namespace ldoc {
namespace detail {

using Jv = Json::Value;

// Declared up front because `enc_array` is a template: at its point of instantiation only the
// declarations visible at its definition are considered, and argument-dependent lookup does not
// reach into this unnamed namespace.
Jv enc(const Send& s);
Jv enc(const Effect& e);
Jv enc(const Canvas& c);
Jv enc(const Bus& b);
Jv enc(const Deck& d);
Jv enc(const Source& s);
Jv enc(const Asset& a);
Jv enc(const Output& o);
Jv enc(const Encode& e);
Jv enc(const AudioEncode& e);
Jv enc(const SceneLink& l);

// ---- writing --------------------------------------------------------------------------------

Jv enc(const Id& id) { return Jv{id.to_string()}; }

Jv enc(const Vec2& v) {
    Jv o{Json::objectValue};
    o["x"] = v.x;
    o["y"] = v.y;
    return o;
}

Jv enc(const Rgba& c) {
    Jv o{Json::objectValue};
    o["r"] = c.r;
    o["g"] = c.g;
    o["b"] = c.b;
    o["a"] = c.a;
    return o;
}

Jv enc(const Fps& f) {
    Jv o{Json::objectValue};
    o["num"] = f.num;
    o["den"] = f.den;
    return o;
}

/// A ULID is wrapped as `{"id": "..."}` rather than written bare.
///
/// A bare 26-character string is indistinguishable from a string parameter that happens to look
/// like one, so a project with a text field containing an id-shaped value would not survive a
/// round trip. The wrapper costs eight characters and removes the ambiguity entirely.
Jv enc_param_id(const Id& id) {
    Jv o{Json::objectValue};
    o["id"] = id.to_string();
    return o;
}

/// Whole numbers are tagged the same way, for the same reason.
///
/// JSON has one number type, and jsoncpp writes a double of 3.0 as `3` -- which parses back as an
/// integer. A parameter declared as a float in an effect manifest would silently become an
/// integer on the first save and stay one. The rule here is therefore: a bare JSON number is
/// always a double, and anything else carries a tag. Floats are overwhelmingly the common case in
/// parameters, so the untagged form is the readable one.
Jv enc_param_int(std::int64_t v) {
    Jv o{Json::objectValue};
    o["int"] = static_cast<Json::Int64>(v);
    return o;
}

Jv enc(const ParamValue& v) {
    return std::visit(
        [](const auto& x) -> Jv {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::monostate>)
                return Jv{Json::nullValue};
            else if constexpr (std::is_same_v<T, bool>)
                return Jv{x};
            else if constexpr (std::is_same_v<T, std::int64_t>)
                return enc_param_int(x);
            else if constexpr (std::is_same_v<T, double>)
                return Jv{x};
            else if constexpr (std::is_same_v<T, std::string>)
                return Jv{x};
            else if constexpr (std::is_same_v<T, Vec2>)
                return enc(x);
            else if constexpr (std::is_same_v<T, Rgba>)
                return enc(x);
            else
                return enc_param_id(x);
        },
        v);
}

Jv enc(const ParamMap& m) {
    Jv o{Json::objectValue};
    for (const auto& [k, v] : m)
        o[k] = enc(v);
    return o;
}

Jv enc(const Transform& t) {
    Jv o{Json::objectValue};
    o["position"] = enc(t.position);
    o["rotation_deg"] = t.rotation_deg;
    o["scale"] = enc(t.scale);
    o["pivot"] = enc(t.pivot);
    o["skew_deg"] = enc(t.skew_deg);
    return o;
}

Jv enc(const CropRect& c) {
    Jv o{Json::objectValue};
    o["left"] = c.left;
    o["top"] = c.top;
    o["right"] = c.right;
    o["bottom"] = c.bottom;
    return o;
}

Jv enc(const Layout& l) {
    Jv o{Json::objectValue};
    o["fit"] = std::string{to_string(l.fit)};
    o["crop"] = enc(l.crop);
    o["size"] = enc(l.size);
    o["alignment"] = enc(l.alignment);
    o["anchor"] = enc(l.anchor);
    return o;
}

Jv enc(const Blend& b) {
    Jv o{Json::objectValue};
    o["mode"] = std::string{to_string(b.mode)};
    o["opacity"] = b.opacity;
    o["clip_to_below"] = b.clip_to_below;
    o["pass_through_group"] = b.pass_through_group;
    return o;
}

Jv enc(const Effect& e) {
    Jv o{Json::objectValue};
    o["id"] = enc(e.id);
    o["type"] = e.type;
    if (!e.name.empty())
        o["name"] = e.name;
    o["enabled"] = e.enabled;
    o["params"] = enc(e.params);
    o["mask"] = e.mask ? enc(*e.mask) : Jv{Json::nullValue};
    o["blend"] = e.blend ? enc(*e.blend) : Jv{Json::nullValue};
    return o;
}

template <typename T> Jv enc_array(const std::vector<T>& items) {
    Jv a{Json::arrayValue};
    for (const T& item : items)
        a.append(enc(item));
    return a;
}

Jv enc(const Send& s) {
    Jv o{Json::objectValue};
    o["to"] = enc(s.to);
    o["gain_db"] = s.gain_db;
    o["pre_fader"] = s.pre_fader;
    return o;
}

Jv enc(const AudioRouting& a) {
    Jv o{Json::objectValue};
    o["bus"] = a.bus ? enc(*a.bus) : Jv{Json::nullValue};
    o["sends"] = enc_array(a.sends);
    o["gain_db"] = a.gain_db;
    o["mute"] = a.mute;
    o["monitor"] = a.monitor;
    o["hidden"] = a.hidden;
    o["level_locked"] = a.level_locked;
    return o;
}

Jv enc(const Node& n);

Jv enc_node_data(const Node& n) {
    Jv o{Json::objectValue};
    std::visit(
        [&o](const auto& d) {
            using T = std::decay_t<decltype(d)>;
            if constexpr (std::is_same_v<T, GroupData>) {
                Jv kids{Json::arrayValue};
                for (const Node& c : d.children)
                    kids.append(enc(c));
                o["children"] = kids;
                o["isolate"] = d.isolate;
                if (d.size)
                    o["size"] = enc(*d.size);
            } else if constexpr (std::is_same_v<T, SourceData>) {
                o["source"] = d.source ? enc(*d.source) : Jv{Json::nullValue};
                o["audio"] = enc(d.audio);
            } else if constexpr (std::is_same_v<T, AdjustmentData>) {
                // Nothing of its own; the effect stack is the whole point of the kind.
            } else if constexpr (std::is_same_v<T, MaskData>) {
                o["mask_kind"] = std::string{to_string(d.kind)};
                o["invert"] = d.invert;
                o["shape"] = enc(d.shape);
            } else if constexpr (std::is_same_v<T, ReferenceData>) {
                o["target"] = enc(d.target);
                o["mode"] = std::string{to_string(d.mode)};
            } else {
                o["scene"] = enc(d.scene);
                o["size"] = enc(d.size);
                o["color_space"] = std::string{to_string(d.color_space)};
            }
        },
        n.data);
    return o;
}

Jv enc(const Node& n) {
    Jv o{Json::objectValue};
    o["id"] = enc(n.id);
    o["kind"] = std::string{to_string(n.kind())};
    o["name"] = n.name;
    o["visible"] = n.visible;
    o["locked"] = n.locked;
    o["transform"] = enc(n.transform);
    o["layout"] = enc(n.layout);
    o["blend"] = enc(n.blend);
    o["effects"] = enc_array(n.effects);
    o["data"] = enc_node_data(n);
    return o;
}

Jv enc(const Canvas& c) {
    Jv o{Json::objectValue};
    o["id"] = enc(c.id);
    o["name"] = c.name;
    o["width"] = c.width;
    o["height"] = c.height;
    o["fps"] = enc(c.fps);
    o["color_space"] = std::string{to_string(c.color_space)};
    o["emergency_scene"] = c.emergency_scene ? enc(*c.emergency_scene) : Jv{Json::nullValue};
    return o;
}

Jv enc(const Bus& b) {
    Jv o{Json::objectValue};
    o["id"] = enc(b.id);
    o["name"] = b.name;
    o["kind"] = std::string{to_string(b.kind)};
    o["channels"] = b.channels;
    o["inserts"] = enc_array(b.inserts);
    o["sends"] = enc_array(b.sends);
    o["gain_db"] = b.gain_db;
    o["pan"] = b.pan;
    o["mute"] = b.mute;
    o["monitor"] = b.monitor;
    o["hidden"] = b.hidden;
    o["level_locked"] = b.level_locked;
    o["delay_ms"] = b.delay_ms;
    return o;
}

Jv enc(const Deck& d) {
    Jv o{Json::objectValue};
    o["id"] = enc(d.id);
    o["name"] = d.name;
    o["canvas"] = enc(d.canvas);
    o["program_scene"] = d.program_scene ? enc(*d.program_scene) : Jv{Json::nullValue};
    o["preview_scene"] = d.preview_scene ? enc(*d.preview_scene) : Jv{Json::nullValue};
    o["studio_mode"] = d.studio_mode;
    o["transition"] = d.transition;
    o["transition_ms"] = d.transition_ms;
    return o;
}

Jv enc(const Source& s) {
    Jv o{Json::objectValue};
    o["id"] = enc(s.id);
    o["name"] = s.name;
    o["type"] = s.type;
    o["settings"] = enc(s.settings);
    o["asset"] = s.asset ? enc(*s.asset) : Jv{Json::nullValue};
    if (!s.effects.empty())
        o["effects"] = enc_array(s.effects);
    return o;
}

Jv enc(const Asset& a) {
    Jv o{Json::objectValue};
    o["id"] = enc(a.id);
    o["path"] = a.path;
    o["sha256"] = a.sha256;
    o["bytes"] = static_cast<Json::UInt64>(a.bytes);
    Jv hints{Json::arrayValue};
    for (const std::string& h : a.relocation_hints)
        hints.append(h);
    o["relocation_hints"] = hints;
    return o;
}

Jv enc(const EncoderConfig& e) {
    Jv o{Json::objectValue};
    o["codec"] = e.codec;
    o["implementation"] = e.implementation;
    o["bitrate_kbps"] = e.bitrate_kbps;
    o["keyframe_interval_ms"] = e.keyframe_interval_ms;
    o["preset"] = e.preset;
    o["rate_control"] = e.rate_control;
    o["extra"] = enc(e.extra);
    return o;
}

Jv enc(const Destination& d) {
    Jv o{Json::objectValue};
    o["kind"] = std::string{to_string(d.kind)};
    o["url"] = d.url;
    // The *name* of a credential. See the comment on Destination: there is deliberately nowhere
    // here to put the secret itself.
    o["credential_ref"] = d.credential_ref;
    if (!d.service.empty()) o["service"] = d.service;
    if (d.kind == DestinationKind::Replay) {
        o["replay_seconds"] = d.replay_seconds;
        o["replay_memory_mb"] = d.replay_memory_mb;
    }
    return o;
}

Jv enc(const Encode& e) {
    Jv o{Json::objectValue};
    o["id"] = enc(e.id);
    o["name"] = e.name;
    o["canvas"] = enc(e.canvas);
    o["encoder"] = enc(e.encoder);
    o["rescale"] = e.rescale ? enc(*e.rescale) : Jv{Json::nullValue};
    o["position"] = enc(e.position);
    return o;
}

Jv enc(const AudioEncode& e) {
    Jv o{Json::objectValue};
    o["id"] = enc(e.id);
    o["name"] = e.name;
    o["bus"] = enc(e.bus);
    o["codec"] = e.codec;
    o["bitrate_kbps"] = e.bitrate_kbps;
    o["extra"] = enc(e.extra);
    o["position"] = enc(e.position);
    return o;
}

Jv enc(const Output& o_) {
    Jv o{Json::objectValue};
    o["id"] = enc(o_.id);
    o["name"] = o_.name;
    o["encode"] = enc(o_.encode);
    o["audio_encode"] = o_.audio_encode ? enc(*o_.audio_encode) : Jv{Json::nullValue};
    o["destination"] = enc(o_.destination);
    o["enabled"] = o_.enabled;
    o["position"] = enc(o_.position);
    return o;
}

Jv enc_scene(const Scene& scene) {
    Jv root{Json::objectValue};
    root["id"] = enc(scene.id);
    root["name"] = scene.name;
    root["canvas"] = enc(scene.canvas);
    root["favourite"] = scene.favourite;
    if (!scene.effects.empty())
        root["effects"] = enc_array(scene.effects);

    Jv roots{Json::arrayValue};
    for (const Node& n : scene.roots)
        roots.append(enc(n));
    root["roots"] = roots;

    Jv overrides{Json::objectValue};
    for (const auto& [node_id, ov] : scene.audio_overrides) {
        Jv o{Json::objectValue};
        o["bus"] = ov.bus ? enc(*ov.bus) : Jv{Json::nullValue};
        o["gain_db"] = ov.gain_db ? Jv{*ov.gain_db} : Jv{Json::nullValue};
        o["mute"] = ov.mute ? Jv{*ov.mute} : Jv{Json::nullValue};
        if (ov.sends) {
            Jv sends{Json::arrayValue};
            for (const Send& s : *ov.sends)
                sends.append(enc(s));
            o["sends"] = sends;
        } else {
            o["sends"] = Jv{Json::nullValue};
        }
        overrides[node_id.to_string()] = o;
    }
    root["audio_overrides"] = overrides;
    return root;
}

Jv enc(const SceneLink& l) {
    Jv o{Json::objectValue};
    o["id"] = enc(l.id);
    o["from"] = enc(l.from);
    o["to"] = enc(l.to);
    return o;
}

Jv enc(const Settings& s) {
    Jv o{Json::objectValue};
    o["sample_rate"] = s.sample_rate;
    o["render_queue_frames"] = s.render_queue_frames;
    o["extra"] = enc(s.extra);
    return o;
}

std::string write(const Jv& root) {
    Json::StreamWriterBuilder b;
    b["indentation"] = "  ";
    // Enough digits that a double survives the round trip exactly.
    b["precision"] = 17;
    b["precisionType"] = "significant";
    b["emitUTF8"] = true;
    const std::unique_ptr<Json::StreamWriter> w{b.newStreamWriter()};
    std::ostringstream out;
    w->write(root, &out);
    out << '\n';
    return out.str();
}

} // namespace detail

using namespace detail;

std::string scene_to_json(const Scene& scene, std::uint64_t generation) {
    Jv root = detail::enc_scene(scene);
    root["schema_version"] = kSchemaVersion;
    root["generation"] = static_cast<Json::UInt64>(generation);
    return write(root);
}

std::string assets_to_json(const std::vector<Asset>& assets) {
    Jv root{Json::objectValue};
    root["schema_version"] = kSchemaVersion;
    root["assets"] = enc_array(assets);
    return write(root);
}

std::string project_to_json(const Project& project) {
    Jv root{Json::objectValue};
    root["schema_version"] = project.schema_version;
    root["id"] = enc(project.id);
    root["name"] = project.name;
    root["generation"] = static_cast<Json::UInt64>(project.generation);
    root["canvases"] = enc_array(project.canvases);
    root["scene_links"] = enc_array(project.scene_links);
    root["buses"] = enc_array(project.buses);
    root["decks"] = enc_array(project.decks);
    root["sources"] = enc_array(project.sources);
    root["encodes"] = enc_array(project.encodes);
    root["audioEncodes"] = enc_array(project.audio_encodes);
    root["outputs"] = enc_array(project.outputs);
    root["settings"] = enc(project.settings);

    // The scene manifest. Each entry carries the generation that scene file was last written in,
    // which is how a torn save is detected on open: a scene whose file disagrees with this list
    // was written by a different save than project.json was.
    Jv scenes{Json::arrayValue};
    for (const Scene& s : project.scenes) {
        Jv e{Json::objectValue};
        e["id"] = enc(s.id);
        e["name"] = s.name;
        e["generation"] = static_cast<Json::UInt64>(project.generation);
        scenes.append(e);
    }
    root["scenes"] = scenes;

    // The sub-document manifests. The documents themselves live in timelines/<ulid>.mtime and
    // graphics/<ulid>.manim; these entries say which files to look for and what generation each
    // was last written in, exactly as the scene manifest does.
    auto manifest = [](const std::vector<SubdocRef>& refs) {
        Jv a{Json::arrayValue};
        for (const SubdocRef& r : refs) {
            Jv e{Json::objectValue};
            e["id"] = enc(r.id);
            e["name"] = r.name;
            e["generation"] = static_cast<Json::UInt64>(r.generation);
            a.append(e);
        }
        return a;
    };
    root["timelines"] = manifest(project.timelines);
    root["graphics"] = manifest(project.graphics);
    return write(root);
}


// ---- reading --------------------------------------------------------------------------------

namespace detail {

void Rd::fail(std::string_view path, std::string_view msg) {
    if (err_.empty())
        err_ = std::format("{}: {}", path, msg);
}

/// Present but the wrong type is an error; absent takes the default. Lenient on read, strict on
/// write: a project from an older build must still open, but a corrupted or hand-broken field
/// must not be silently reinterpreted.
bool Rd::boolean(const Jv& o, const char* key, std::string_view path, bool def) {
    const Jv& v = o[key];
    if (v.isNull())
        return def;
    if (!v.isBool()) {
        fail(path, std::format("'{}' is not a boolean", key));
        return def;
    }
    return v.asBool();
}

double Rd::number(const Jv& o, const char* key, std::string_view path, double def) {
    const Jv& v = o[key];
    if (v.isNull())
        return def;
    if (!v.isNumeric()) {
        fail(path, std::format("'{}' is not a number", key));
        return def;
    }
    return v.asDouble();
}

std::int64_t Rd::integer(const Jv& o, const char* key, std::string_view path, std::int64_t def) {
    const Jv& v = o[key];
    if (v.isNull())
        return def;
    if (!v.isIntegral()) {
        fail(path, std::format("'{}' is not a whole number", key));
        return def;
    }
    return v.asInt64();
}

std::int32_t Rd::integer32(const Jv& o, const char* key, std::string_view path,
                           std::int32_t def) {
    const std::int64_t v = integer(o, key, path, def);
    if (v < std::numeric_limits<std::int32_t>::min() ||
        v > std::numeric_limits<std::int32_t>::max()) {
        fail(path, std::format("'{}' is out of range", key));
        return def;
    }
    return static_cast<std::int32_t>(v);
}

std::string Rd::text(const Jv& o, const char* key, std::string_view path, std::string def) {
    const Jv& v = o[key];
    if (v.isNull())
        return def;
    if (!v.isString()) {
        fail(path, std::format("'{}' is not a string", key));
        return def;
    }
    return v.asString();
}

std::optional<Id> Rd::parse_id(std::string_view value, std::string_view path, const char* key) {
    const auto parsed = Id::parse(value);
    if (!parsed)
        fail(path, std::format("'{}' is not an id", key));
    return parsed;
}

/// A required id. A missing or malformed one is an error: nothing in this format is addressable
/// without it.
Id Rd::id(const Jv& o, const char* key, std::string_view path) {
    const Jv& v = o[key];
    if (!v.isString()) {
        fail(path, std::format("'{}' is missing or is not an id", key));
        return Id::nil();
    }
    return parse_id(v.asString(), path, key).value_or(Id::nil());
}

std::optional<Id> Rd::id_opt(const Jv& o, const char* key, std::string_view path) {
    const Jv& v = o[key];
    if (v.isNull())
        return std::nullopt;
    if (!v.isString()) {
        fail(path, std::format("'{}' is not an id", key));
        return std::nullopt;
    }
    return parse_id(v.asString(), path, key);
}

const Jv* Rd::object(const Jv& o, const char* key, std::string_view path) {
    const Jv& v = o[key];
    if (v.isNull())
        return nullptr;
    if (!v.isObject()) {
        fail(path, std::format("'{}' is not an object", key));
        return nullptr;
    }
    return &v;
}

const Jv* Rd::array(const Jv& o, const char* key, std::string_view path) {
    const Jv& v = o[key];
    if (v.isNull())
        return nullptr;
    if (!v.isArray()) {
        fail(path, std::format("'{}' is not an array", key));
        return nullptr;
    }
    return &v;
}

Vec2 dec_vec2(Rd& rd, const Jv& o, std::string_view path) {
    return Vec2{rd.number(o, "x", path, 0.0), rd.number(o, "y", path, 0.0)};
}

Vec2 dec_vec2_at(Rd& rd, const Jv& parent, const char* key, std::string_view path, Vec2 def) {
    const Jv* o = rd.object(parent, key, path);
    return o ? dec_vec2(rd, *o, path) : def;
}

Rgba dec_rgba(Rd& rd, const Jv& o, std::string_view path) {
    return Rgba{rd.number(o, "r", path, 0.0), rd.number(o, "g", path, 0.0),
                rd.number(o, "b", path, 0.0), rd.number(o, "a", path, 1.0)};
}

ParamValue dec_param(Rd& rd, const Jv& v, std::string_view path) {
    if (v.isNull())
        return std::monostate{};
    if (v.isBool())
        return v.asBool();
    // A bare number is always a double; see enc_param_int.
    if (v.isNumeric())
        return v.asDouble();
    if (v.isString())
        return v.asString();
    if (v.isObject()) {
        if (v.isMember("int")) {
            const Jv& n = v["int"];
            if (!n.isIntegral()) {
                rd.fail(path, "an integer parameter is not a whole number");
                return std::monostate{};
            }
            return static_cast<std::int64_t>(n.asInt64());
        }
        if (v.isMember("id")) {
            const Jv& idv = v["id"];
            if (!idv.isString()) {
                rd.fail(path, "an id parameter is not a string");
                return std::monostate{};
            }
            const auto id = Id::parse(idv.asString());
            if (!id) {
                rd.fail(path, "an id parameter is not an id");
                return std::monostate{};
            }
            return *id;
        }
        if (v.isMember("r"))
            return dec_rgba(rd, v, path);
        if (v.isMember("x"))
            return dec_vec2(rd, v, path);
    }
    rd.fail(path, "a parameter has a type this format does not define");
    return std::monostate{};
}

ParamMap dec_params(Rd& rd, const Jv& parent, const char* key, std::string_view path) {
    ParamMap out;
    const Jv* o = rd.object(parent, key, path);
    if (!o)
        return out;
    for (const std::string& name : o->getMemberNames())
        out.emplace(name, dec_param(rd, (*o)[name], path));
    return out;
}

Transform dec_transform(Rd& rd, const Jv& parent, const char* key, std::string_view path) {
    Transform t;
    const Jv* o = rd.object(parent, key, path);
    if (!o)
        return t;
    t.position = dec_vec2_at(rd, *o, "position", path, t.position);
    t.rotation_deg = rd.number(*o, "rotation_deg", path, t.rotation_deg);
    t.scale = dec_vec2_at(rd, *o, "scale", path, t.scale);
    t.pivot = dec_vec2_at(rd, *o, "pivot", path, t.pivot);
    t.skew_deg = dec_vec2_at(rd, *o, "skew_deg", path, t.skew_deg);
    return t;
}

Layout dec_layout(Rd& rd, const Jv& parent, const char* key, std::string_view path) {
    Layout l;
    const Jv* o = rd.object(parent, key, path);
    if (!o)
        return l;
    l.fit = rd.enumerated(*o, "fit", path, fit_mode_from_string, l.fit);
    if (const Jv* c = rd.object(*o, "crop", path)) {
        l.crop.left = rd.number(*c, "left", path, 0.0);
        l.crop.top = rd.number(*c, "top", path, 0.0);
        l.crop.right = rd.number(*c, "right", path, 0.0);
        l.crop.bottom = rd.number(*c, "bottom", path, 0.0);
    }
    l.size = dec_vec2_at(rd, *o, "size", path, l.size);
    l.alignment = dec_vec2_at(rd, *o, "alignment", path, l.alignment);
    // Absent in a document written before the field existed, and its default is what those
    // documents meant, so no migration is needed: a top-left anchor is what every node had.
    l.anchor = dec_vec2_at(rd, *o, "anchor", path, l.anchor);
    return l;
}

Blend dec_blend_obj(Rd& rd, const Jv& o, std::string_view path) {
    Blend b;
    b.mode = rd.enumerated(o, "mode", path, blend_mode_from_string, b.mode);
    b.opacity = rd.number(o, "opacity", path, b.opacity);
    b.clip_to_below = rd.boolean(o, "clip_to_below", path, b.clip_to_below);
    b.pass_through_group = rd.boolean(o, "pass_through_group", path, b.pass_through_group);
    return b;
}

Blend dec_blend(Rd& rd, const Jv& parent, const char* key, std::string_view path) {
    const Jv* o = rd.object(parent, key, path);
    return o ? dec_blend_obj(rd, *o, path) : Blend{};
}

Effect dec_effect(Rd& rd, const Jv& o, std::string_view path) {
    Effect e;
    e.id = rd.id(o, "id", path);
    e.type = rd.text(o, "type", path);
    e.name = rd.text(o, "name", path);
    e.enabled = rd.boolean(o, "enabled", path, true);
    e.params = dec_params(rd, o, "params", path);
    e.mask = rd.id_opt(o, "mask", path);
    if (const Jv* b = rd.object(o, "blend", path))
        e.blend = dec_blend_obj(rd, *b, path);
    return e;
}

std::vector<Effect> dec_effects(Rd& rd, const Jv& parent, const char* key,
                                std::string_view path) {
    std::vector<Effect> out;
    const Jv* a = rd.array(parent, key, path);
    if (!a)
        return out;
    for (const Jv& v : *a) {
        if (!v.isObject()) {
            rd.fail(path, "an effect is not an object");
            return out;
        }
        out.push_back(dec_effect(rd, v, path));
    }
    return out;
}

Send dec_send(Rd& rd, const Jv& o, std::string_view path) {
    Send s;
    s.to = rd.id(o, "to", path);
    s.gain_db = rd.number(o, "gain_db", path, 0.0);
    s.pre_fader = rd.boolean(o, "pre_fader", path, false);
    return s;
}

std::vector<Send> dec_sends(Rd& rd, const Jv& parent, const char* key, std::string_view path) {
    std::vector<Send> out;
    const Jv* a = rd.array(parent, key, path);
    if (!a)
        return out;
    for (const Jv& v : *a) {
        if (!v.isObject()) {
            rd.fail(path, "a send is not an object");
            return out;
        }
        out.push_back(dec_send(rd, v, path));
    }
    return out;
}

AudioRouting dec_audio_routing(Rd& rd, const Jv& o, std::string_view path) {
    AudioRouting a;
    a.bus = rd.id_opt(o, "bus", path);
    a.sends = dec_sends(rd, o, "sends", path);
    a.gain_db = rd.number(o, "gain_db", path, 0.0);
    a.mute = rd.boolean(o, "mute", path, false);
    a.monitor = rd.boolean(o, "monitor", path, false);
    a.hidden = rd.boolean(o, "hidden", path, false);
    a.level_locked = rd.boolean(o, "level_locked", path, false);
    return a;
}

Node dec_node(Rd& rd, const Jv& o, std::string_view path);


NodeData dec_node_data(Rd& rd, NodeKind kind, const Jv& parent, std::string_view path) {
    const Jv* o = rd.object(parent, "data", path);
    const Jv empty{Json::objectValue};
    const Jv& d = o ? *o : empty;

    switch (kind) {
    case NodeKind::Group: {
        GroupData g;
        g.isolate = rd.boolean(d, "isolate", path, false);
        if (d.isMember("size"))
            g.size = dec_vec2_at(rd, d, "size", path, {});
        if (const Jv* kids = rd.array(d, "children", path)) {
            for (const Jv& c : *kids) {
                if (!c.isObject()) {
                    rd.fail(path, "a child is not an object");
                    break;
                }
                g.children.push_back(dec_node(rd, c, path));
            }
        }
        return g;
    }
    case NodeKind::Source: {
        SourceData s;
        s.source = rd.id_opt(d, "source", path);
        if (const Jv* a = rd.object(d, "audio", path))
            s.audio = dec_audio_routing(rd, *a, path);
        return s;
    }
    case NodeKind::Adjustment:
        return AdjustmentData{};
    case NodeKind::Mask: {
        MaskData m;
        m.kind = rd.enumerated(d, "mask_kind", path, mask_kind_from_string, m.kind);
        m.invert = rd.boolean(d, "invert", path, false);
        m.shape = dec_params(rd, d, "shape", path);
        return m;
    }
    case NodeKind::Reference: {
        ReferenceData r;
        r.target = rd.id(d, "target", path);
        r.mode = rd.enumerated(d, "mode", path, reference_mode_from_string, r.mode);
        return r;
    }
    case NodeKind::Precomp: {
        PrecompData p;
        p.scene = rd.id(d, "scene", path);
        p.size = dec_vec2_at(rd, d, "size", path, p.size);
        p.color_space = rd.enumerated(d, "color_space", path, color_space_from_string,
                                      p.color_space);
        return p;
    }
    }
    return GroupData{};
}

Node dec_node(Rd& rd, const Jv& o, std::string_view path) {
    Node n;
    n.id = rd.id(o, "id", path);
    const NodeKind kind =
        rd.enumerated(o, "kind", path, node_kind_from_string, NodeKind::Group);
    n.name = rd.text(o, "name", path);
    n.visible = rd.boolean(o, "visible", path, true);
    n.locked = rd.boolean(o, "locked", path, false);
    n.transform = dec_transform(rd, o, "transform", path);
    n.layout = dec_layout(rd, o, "layout", path);
    n.blend = dec_blend(rd, o, "blend", path);
    n.effects = dec_effects(rd, o, "effects", path);

    // Version 1 kept per-canvas deltas on each node. Version 2 deleted them along with the
    // shared scenes they existed for (ADR-0027); they are counted rather than read, so the
    // operator is told how much was dropped and where.
    if (o.isMember("canvas_overrides") && o["canvas_overrides"].isObject()
        && !o["canvas_overrides"].empty())
        ++rd.dropped_canvas_overrides;

    n.data = dec_node_data(rd, kind, o, path);
    return n;
}

Canvas dec_canvas(Rd& rd, const Jv& v, std::string_view path) {
    Canvas c;
    c.id = rd.id(v, "id", path);
    c.name = rd.text(v, "name", path);
    c.width = rd.integer32(v, "width", path, c.width);
    c.height = rd.integer32(v, "height", path, c.height);
    if (const Jv* f = rd.object(v, "fps", path)) {
        c.fps.num = rd.integer32(*f, "num", path, c.fps.num);
        c.fps.den = rd.integer32(*f, "den", path, c.fps.den);
    }
    c.color_space = rd.enumerated(v, "color_space", path, color_space_from_string,
                                  c.color_space);
    c.emergency_scene = rd.id_opt(v, "emergency_scene", path);
    return c;
}

Bus dec_bus(Rd& rd, const Jv& v, std::string_view path) {
    Bus b;
    b.id = rd.id(v, "id", path);
    b.name = rd.text(v, "name", path);
    b.kind = rd.enumerated(v, "kind", path, bus_kind_from_string, b.kind);
    b.channels = rd.integer32(v, "channels", path, b.channels);
    b.inserts = dec_effects(rd, v, "inserts", path);
    b.sends = dec_sends(rd, v, "sends", path);
    b.gain_db = rd.number(v, "gain_db", path, 0.0);
    b.pan = rd.number(v, "pan", path, 0.0);
    b.mute = rd.boolean(v, "mute", path, false);
    // A project written before ADR-0031 carries "solo" here. Unknown keys are ignored, so it
    // simply drops: nothing ever acted on it.
    b.monitor = rd.boolean(v, "monitor", path, false);
    b.hidden = rd.boolean(v, "hidden", path, false);
    b.level_locked = rd.boolean(v, "level_locked", path, false);
    b.delay_ms = rd.number(v, "delay_ms", path, 0.0);
    return b;
}

Deck dec_deck(Rd& rd, const Jv& v, std::string_view path) {
    Deck d;
    d.id = rd.id(v, "id", path);
    d.name = rd.text(v, "name", path);
    d.canvas = rd.id(v, "canvas", path);
    d.program_scene = rd.id_opt(v, "program_scene", path);
    d.preview_scene = rd.id_opt(v, "preview_scene", path);
    d.studio_mode = rd.boolean(v, "studio_mode", path, false);
    d.transition = rd.text(v, "transition", path, d.transition);
    d.transition_ms = rd.integer32(v, "transition_ms", path, d.transition_ms);
    return d;
}

EncoderConfig dec_encoder_config(Rd& rd, const Jv& parent, const char* key,
                                 std::string_view path) {
    EncoderConfig cfg;
    const Jv* e = rd.object(parent, key, path);
    if (!e)
        return cfg;
    cfg.codec = rd.text(*e, "codec", path, cfg.codec);
    cfg.implementation = rd.text(*e, "implementation", path, cfg.implementation);
    cfg.bitrate_kbps = rd.integer32(*e, "bitrate_kbps", path, cfg.bitrate_kbps);
    cfg.keyframe_interval_ms =
        rd.integer32(*e, "keyframe_interval_ms", path, cfg.keyframe_interval_ms);
    cfg.preset = rd.text(*e, "preset", path);
    cfg.rate_control = rd.text(*e, "rate_control", path, cfg.rate_control);
    cfg.extra = dec_params(rd, *e, "extra", path);
    return cfg;
}

Encode dec_encode(Rd& rd, const Jv& v, std::string_view path) {
    Encode e;
    if (!v.isObject()) {
        rd.fail(path, "an encode is not an object");
        return e;
    }
    e.id = rd.id(v, "id", path);
    e.name = rd.text(v, "name", path);
    e.canvas = rd.id(v, "canvas", path);
    e.encoder = dec_encoder_config(rd, v, "encoder", path);
    if (v.isMember("rescale") && !v["rescale"].isNull())
        e.rescale = dec_vec2(rd, v["rescale"], path);
    // Absent before version 4. Zero is a corner of the graph, which is where the migration
    // puts anything it has no better answer for.
    if (v.isMember("position"))
        e.position = dec_vec2(rd, v["position"], path);
    return e;
}

AudioEncode dec_audio_encode(Rd& rd, const Jv& v, std::string_view path) {
    AudioEncode e;
    if (!v.isObject()) {
        rd.fail(path, "an audio encode is not an object");
        return e;
    }
    e.id = rd.id(v, "id", path);
    e.name = rd.text(v, "name", path);
    e.bus = rd.id(v, "bus", path);
    e.codec = rd.text(v, "codec", path);
    e.bitrate_kbps = rd.integer32(v, "bitrate_kbps", path, e.bitrate_kbps);
    e.extra = dec_params(rd, v, "extra", path);
    if (v.isMember("position"))
        e.position = dec_vec2(rd, v["position"], path);
    return e;
}

Output dec_output(Rd& rd, const Jv& v, std::string_view path) {
    Output o;
    o.id = rd.id(v, "id", path);
    o.name = rd.text(v, "name", path);
    // Absent in version 1, where the output carried the canvas and the encoder settings
    // directly; the migration fills it in from `legacy_outputs` below.
    o.encode = v.isMember("encode") ? rd.id(v, "encode", path) : Id::nil();
    if (const Jv* d = rd.object(v, "destination", path)) {
        o.destination.kind = rd.enumerated(*d, "kind", path, destination_kind_from_string,
                                           o.destination.kind);
        o.destination.url = rd.text(*d, "url", path);
        o.destination.credential_ref = rd.text(*d, "credential_ref", path);
        if (d->isMember("service")) o.destination.service = rd.text(*d, "service", path);
        if (d->isMember("replay_seconds"))
            o.destination.replay_seconds = static_cast<std::uint32_t>(rd.integer32(*d, "replay_seconds", path, 20));
        if (d->isMember("replay_memory_mb"))
            o.destination.replay_memory_mb = static_cast<std::uint32_t>(rd.integer32(*d, "replay_memory_mb", path, 512));
        if (o.destination.replay_seconds < 1 || o.destination.replay_seconds > 86400 ||
            o.destination.replay_memory_mb < 1 || o.destination.replay_memory_mb > 1048576)
            rd.fail(path, "replay duration or memory limit is out of range");
    }
    // Absent before version 4, where audio was four string keys inside the video encode; the
    // migration fills it in.
    if (v.isMember("audio_encode") && !v["audio_encode"].isNull())
        o.audio_encode = rd.id(v, "audio_encode", path);
    o.enabled = rd.boolean(v, "enabled", path, false);
    if (v.isMember("position"))
        o.position = dec_vec2(rd, v["position"], path);
    return o;
}

Settings dec_settings(Rd& rd, const Jv& v, std::string_view path) {
    Settings s;
    s.sample_rate = rd.integer32(v, "sample_rate", path, s.sample_rate);
    s.render_queue_frames = rd.integer32(v, "render_queue_frames", path,
                                         s.render_queue_frames);
    s.extra = dec_params(rd, v, "extra", path);
    return s;
}

Source dec_source(Rd& rd, const Jv& v, std::string_view path) {
    Source s;
    s.id = rd.id(v, "id", path);
    s.name = rd.text(v, "name", path);
    s.type = rd.text(v, "type", path);
    s.settings = dec_params(rd, v, "settings", path);
    if (s.type == "source.media" || s.type == "source.playlist") {
        const auto original = s.settings.find("obs.original");
        const auto* text = original == s.settings.end() ? nullptr
                                                       : std::get_if<std::string>(&original->second);
        if (text) {
            Jv metadata;
            std::string error;
            const auto parser = std::unique_ptr<Json::CharReader>(Json::CharReaderBuilder{}.newCharReader());
            if (parser->parse(text->data(), text->data() + text->size(), &metadata, &error) &&
                metadata.isObject()) {
                for (const auto& [native, obs] : {std::pair{"restartOnActivate", "restart_on_activate"},
                                                 std::pair{"closeWhenInactive", "close_when_inactive"}}) {
                    const auto& settings = metadata["settings"];
                    if (!s.settings.contains(native) && settings.isObject() && settings[obs].isBool())
                        s.settings[native] = settings[obs].asBool();
                }
            }
        }
    }
    s.asset = rd.id_opt(v, "asset", path);
    s.effects = dec_effects(rd, v, "effects", path);
    return s;
}

SceneLink dec_scene_link(Rd& rd, const Jv& v, std::string_view path) {
    SceneLink l;
    if (!v.isObject()) {
        rd.fail(path, "a scene link is not an object");
        return l;
    }
    l.id = rd.id(v, "id", path);
    l.from = rd.id(v, "from", path);
    l.to = rd.id(v, "to", path);
    return l;
}

Scene dec_scene(Rd& rd, const Jv& root, std::string_view path) {
    Scene s;
    s.id = rd.id(root, "id", path);
    s.name = rd.text(root, "name", path);
    // Absent in version 1, where every scene implicitly belonged to the one canvas the shell
    // worked against. Left nil here and filled in by the migration, which is the only place that
    // knows what the canvas list looks like.
    s.canvas = root.isMember("canvas") ? rd.id(root, "canvas", path) : Id::nil();
    s.favourite = rd.boolean(root, "favourite", path, false);
    s.effects = dec_effects(rd, root, "effects", path);
    if (const Jv* roots = rd.array(root, "roots", path)) {
        for (const Jv& n : *roots) {
            if (!n.isObject()) {
                rd.fail(path, "a root is not an object");
                break;
            }
            s.roots.push_back(dec_node(rd, n, path));
        }
    }
    if (const Jv* ov = rd.object(root, "audio_overrides", path)) {
        for (const std::string& key : ov->getMemberNames()) {
            const auto node_id = Id::parse(key);
            if (!node_id) {
                rd.fail(path, "an audio override is keyed by something that is not an id");
                break;
            }
            const Jv& e = (*ov)[key];
            if (!e.isObject()) {
                rd.fail(path, "an audio override is not an object");
                break;
            }
            AudioOverride a;
            a.bus = rd.id_opt(e, "bus", path);
            if (!e["gain_db"].isNull())
                a.gain_db = rd.number(e, "gain_db", path, 0.0);
            if (!e["mute"].isNull())
                a.mute = rd.boolean(e, "mute", path, false);
            if (!e["sends"].isNull())
                a.sends = dec_sends(rd, e, "sends", path);
            s.audio_overrides.emplace(*node_id, a);
        }
    }
    return s;
}

/// Deeper than any real scene, shallow enough that the parser's recursion cannot exhaust the
/// stack. A group nested two hundred deep is not a document anyone made on purpose.
constexpr int kMaxNesting = 200;

std::optional<Jv> parse_text(std::string_view text, std::string& error) {
    Json::CharReaderBuilder b;
    b.settings_["stackLimit"] = kMaxNesting;
    const std::unique_ptr<Json::CharReader> reader{b.newCharReader()};
    Jv root;
    std::string errs;
    const char* begin = text.data();
    const char* end = begin + text.size();

    // jsoncpp reports most failures by returning false, but **throws** on a few -- exceeding the
    // nesting limit among them. Letting that escape would turn a corrupt or hostile project file
    // into a crash instead of a refusal, which is the opposite of this format's contract: errors
    // are values, and nothing here throws. Found by the mutation tests, which is what they are
    // for.
    try {
        if (!reader->parse(begin, end, &root, &errs)) {
            error = errs;
            return std::nullopt;
        }
    } catch (const std::exception& e) {
        error = e.what();
        return std::nullopt;
    } catch (...) {
        error = "the file could not be parsed";
        return std::nullopt;
    }
    return root;
}

/// A schema version newer than this build is refused outright rather than partly read. Dropping
/// the fields we do not understand and writing the file back is how a project silently loses
/// work on a downgrade.
bool check_version(Rd& rd, const Jv& root, std::string_view path) {
    const std::int64_t v = rd.integer(root, "schema_version", path, 0);
    if (v <= 0) {
        rd.fail(path, "no schema_version");
        return false;
    }
    if (v > kSchemaVersion) {
        rd.fail(path, std::format("schema_version {} is newer than this build understands ({})",
                                  v, kSchemaVersion));
        return false;
    }
    return true;
}

} // namespace detail

std::expected<SceneFile, std::string> scene_from_json(std::string_view text) {
    std::string parse_error;
    const auto root = parse_text(text, parse_error);
    if (!root)
        return std::unexpected(parse_error);
    if (!root->isObject())
        return std::unexpected("the scene file is not a JSON object");

    Rd rd;
    if (!check_version(rd, *root, "scene"))
        return std::unexpected(rd.error());

    SceneFile out;
    out.schema_version = static_cast<int>(rd.integer(*root, "schema_version", "scene",
                                                     kSchemaVersion));
    const std::int64_t gen = rd.integer(*root, "generation", "scene", 0);
    out.generation = gen < 0 ? 0 : static_cast<std::uint64_t>(gen);
    out.scene = dec_scene(rd, *root, "scene");
    out.dropped_canvas_overrides = rd.dropped_canvas_overrides;
    if (!rd.ok())
        return std::unexpected(rd.error());
    return out;
}

// ---- sub-documents ---------------------------------------------------------------------------

namespace {

Jv enc_channel(const Channel& c) {
    Jv o{Json::objectValue};
    o["constant"] = c.constant;
    // An unanimated channel writes no key array at all, which keeps a static layer's entry in
    // the file down to the handful of numbers it actually is.
    if (!c.keys.empty()) {
        Jv keys{Json::arrayValue};
        for (const Keyframe& k : c.keys) {
            Jv key{Json::objectValue};
            key["at"] = static_cast<Json::Int64>(k.at);
            key["value"] = k.value;
            // The two that were a flag stay one, so files that use only them read in any build.
            if (k.ease == Ease::Smooth || k.ease == Ease::Linear)
                key["ease"] = k.ease == Ease::Smooth;
            else
                key["ease"] = std::string{to_string(k.ease)};
            keys.append(key);
        }
        o["keys"] = keys;
    }
    return o;
}

Channel dec_channel(Rd& rd, const Jv& parent, const char* key, std::string_view path) {
    Channel c;
    const Jv* o = rd.object(parent, key, path);
    if (!o)
        return c;
    c.constant = rd.number(*o, "constant", path, 0.0);
    if (const Jv* keys = rd.array(*o, "keys", path)) {
        for (const Jv& k : *keys) {
            Keyframe f;
            f.at = rd.integer(k, "at", path, 0);
            f.value = rd.number(k, "value", path, 0.0);
            if (k.isObject() && k["ease"].isString())
                f.ease = rd.enumerated(k, "ease", path, ease_from_string, Ease{});
            else
                f.ease = rd.boolean(k, "ease", path, true);
            c.keys.push_back(f);
        }
    }
    return c;
}

Jv enc_markers(const std::vector<Marker>& markers) {
    Jv out{Json::arrayValue};
    for (const Marker& m : markers) {
        Jv o{Json::objectValue};
        o["id"] = enc(m.id);
        o["at"] = static_cast<Json::Int64>(m.at);
        o["name"] = m.name;
        o["color"] = static_cast<Json::UInt>(m.color);
        if (!m.note.empty())
            o["note"] = m.note;
        if (m.duration != 0)
            o["duration"] = static_cast<Json::Int64>(m.duration);
        out.append(o);
    }
    return out;
}

std::vector<Marker> dec_markers(Rd& rd, const Jv& parent, std::string_view path) {
    std::vector<Marker> out;
    if (const Jv* markers = rd.array(parent, "markers", path)) {
        for (const Jv& mv : *markers) {
            Marker m;
            m.id = rd.id(mv, "id", "marker");
            m.at = rd.integer(mv, "at", "marker", 0);
            m.name = rd.text(mv, "name", "marker");
            m.color = static_cast<std::uint32_t>(rd.integer(mv, "color", "marker", 0xFFCC00));
            if (mv.isObject() && mv.isMember("note"))
                m.note = rd.text(mv, "note", "marker");
            m.duration = rd.integer(mv, "duration", "marker", 0);
            out.push_back(std::move(m));
        }
    }
    return out;
}

Jv enc_clip(const Clip& c) {
    Jv o{Json::objectValue};
    o["id"] = enc(c.id);
    o["source"] = c.source;
    o["name"] = c.name;
    o["start"] = static_cast<Json::Int64>(c.start);
    o["duration"] = static_cast<Json::Int64>(c.duration);
    o["source_in"] = static_cast<Json::Int64>(c.source_in);
    o["gain_db"] = c.gain_db;
    // Only when there is one: a hard cut is the overwhelming majority of edit points, and
    // writing `"transition": {"kind": "cut"}` on every clip is noise in a file meant to diff.
    if (c.transition.real()) {
        Jv t{Json::objectValue};
        t["kind"] = std::string{to_string(c.transition.kind)};
        t["duration"] = static_cast<Json::Int64>(c.transition.duration);
        // Written only when it is not the default, for the same reason the whole object is
        // written only when the transition is real: a file meant to diff should not carry a
        // line saying the usual thing.
        if (c.transition.align != TransitionAlign::Centre)
            t["align"] = std::string{to_string(c.transition.align)};
        o["transition"] = t;
    }
    if (!c.effects.empty())
        o["effects"] = enc_array(c.effects);
    // Everything below is written only when it has been set. Most clips are a plain cut, and a
    // plain cut should read as one.
    if (!c.link.is_nil())
        o["link"] = enc(c.link);
    if (!c.enabled)
        o["enabled"] = false;
    if (c.color != 0)
        o["color"] = static_cast<Json::UInt>(c.color);
    for (const std::uint32_t flag : c.flags)
        o["flags"].append(static_cast<Json::UInt>(flag));
    if (!c.markers.empty())
        o["markers"] = enc_markers(c.markers);
    if (!c.generator.empty())
        o["generator"] = c.generator;
    if (!c.settings.empty())
        o["settings"] = enc(c.settings);
    for (const auto& [key, channel] : c.params)
        o["params"][key] = enc_channel(channel);
    if (c.blend != BlendMode::Normal)
        o["blend"] = std::string{to_string(c.blend)};
    if (c.flip_x)
        o["flip_x"] = true;
    if (c.flip_y)
        o["flip_y"] = true;
    if (c.fade_in != 0)
        o["fade_in"] = static_cast<Json::Int64>(c.fade_in);
    if (c.fade_out != 0)
        o["fade_out"] = static_cast<Json::Int64>(c.fade_out);
    if (c.speed != 1.0)
        o["speed"] = c.speed;
    if (c.source_sub != 0.0)
        o["source_sub"] = c.source_sub;
    for (const SpeedPoint& p : c.ramp) {
        Jv point{Json::objectValue};
        point["at"] = static_cast<Json::Int64>(p.at);
        point["speed"] = p.speed;
        o["ramp"].append(point);
    }
    return o;
}

/// The settings a clip gained after the first timelines were written. Absent means the default.
void dec_clip_look(Rd& rd, const Jv& cv, Clip& clip) {
    if (!cv.isObject())
        return;
    if (cv.isMember("link"))
        clip.link = rd.id(cv, "link", "clip");
    clip.enabled = rd.boolean(cv, "enabled", "clip", true);
    clip.color = static_cast<std::uint32_t>(rd.integer(cv, "color", "clip", 0)) & 0xFFFFFFU;
    if (const Jv* flags = cv.isMember("flags") ? rd.array(cv, "flags", "clip") : nullptr)
        for (const Jv& f : *flags)
            if (f.isUInt())
                clip.flags.push_back(f.asUInt() & 0xFFFFFFU);
    if (cv.isMember("markers"))
        clip.markers = dec_markers(rd, cv, "clip");
    if (cv.isMember("generator"))
        clip.generator = rd.text(cv, "generator", "clip");
    if (cv.isMember("settings"))
        clip.settings = dec_params(rd, cv, "settings", "clip");
    if (const Jv* params = cv.isMember("params") ? rd.object(cv, "params", "clip") : nullptr)
        for (const std::string& key : params->getMemberNames())
            if (clip_param(key)) // a setting only a newer build knows is left behind, not fatal
                clip.params.emplace(key, dec_channel(rd, *params, key.c_str(), "clip"));
    if (cv.isMember("blend"))
        clip.blend = rd.enumerated(cv, "blend", "clip", blend_mode_from_string, BlendMode::Normal);
    clip.flip_x = rd.boolean(cv, "flip_x", "clip", false);
    clip.flip_y = rd.boolean(cv, "flip_y", "clip", false);
    clip.fade_in = rd.integer(cv, "fade_in", "clip", 0);
    clip.fade_out = rd.integer(cv, "fade_out", "clip", 0);
    clip.speed = rd.number(cv, "speed", "clip", 1.0);
    clip.source_sub = rd.number(cv, "source_sub", "clip", 0.0);
    if (const Jv* ramp = cv.isMember("ramp") ? rd.array(cv, "ramp", "clip") : nullptr)
        for (const Jv& p : *ramp)
            clip.ramp.push_back(
                SpeedPoint{rd.integer(p, "at", "clip", 0), rd.number(p, "speed", "clip", 1.0)});
}

Jv enc_track(const Track& t) {
    Jv o{Json::objectValue};
    o["id"] = enc(t.id);
    o["name"] = t.name;
    o["kind"] = std::string{to_string(t.kind)};
    o["enabled"] = t.enabled;
    o["locked"] = t.locked;
    o["muted"] = t.muted;
    o["solo"] = t.solo;
    o["gain_db"] = t.gain_db;
    o["pan"] = t.pan;
    o["automation"] = std::string{to_string(t.automation)};
    o["patched"] = t.patched;
    o["armed"] = t.armed;
    if (!t.auto_select)
        o["auto_select"] = false;
    if (t.color != 0)
        o["color"] = static_cast<Json::UInt>(t.color);
    if (t.height != 0)
        o["height"] = t.height;
    Jv clips{Json::arrayValue};
    for (const Clip& c : t.clips)
        clips.append(enc_clip(c));
    o["clips"] = clips;
    return o;
}

Jv enc_look(const Look& k) {
    Jv o{Json::objectValue};
    o["gradient"] = k.gradient;
    o["color2"] = static_cast<Json::UInt>(k.color2);
    o["gradient_angle"] = k.gradient_angle;
    o["radius"] = k.radius;
    o["border"] = k.border;
    o["border_color"] = static_cast<Json::UInt>(k.border_color);
    o["shadow_opacity"] = k.shadow_opacity;
    o["shadow_color"] = static_cast<Json::UInt>(k.shadow_color);
    o["shadow_x"] = k.shadow_x;
    o["shadow_y"] = k.shadow_y;
    o["shadow_blur"] = k.shadow_blur;
    o["blur"] = k.blur;
    o["font"] = k.font;
    o["weight"] = k.weight;
    o["italic"] = k.italic;
    o["align"] = k.align;
    o["letter_spacing"] = k.letter_spacing;
    o["line_height"] = k.line_height;
    o["wrap"] = k.wrap;
    o["fit"] = k.fit;
    o["image_fit"] = k.image_fit;
    return o;
}

Look dec_look(Rd& rd, const Jv& parent) {
    Look k;
    // Absent on every layer that has nothing special about it, and in files from before looks.
    if (!parent.isObject() || !parent.isMember("look"))
        return k;
    const Jv* o = rd.object(parent, "look", "layer");
    if (!o)
        return k;
    const auto number = [&](const char* key, double& into) {
        into = rd.number(*o, key, "look", into);
    };
    const auto colour = [&](const char* key, std::uint32_t& into) {
        into = static_cast<std::uint32_t>(rd.integer(*o, key, "look", into)) & 0xFFFFFFU;
    };
    const auto flag = [&](const char* key, bool& into) {
        into = rd.boolean(*o, key, "look", into);
    };
    const auto text = [&](const char* key, std::string& into) {
        if (o->isMember(key))
            into = rd.text(*o, key, "look");
    };
    flag("gradient", k.gradient);
    colour("color2", k.color2);
    number("gradient_angle", k.gradient_angle);
    number("radius", k.radius);
    number("border", k.border);
    colour("border_color", k.border_color);
    number("shadow_opacity", k.shadow_opacity);
    colour("shadow_color", k.shadow_color);
    number("shadow_x", k.shadow_x);
    number("shadow_y", k.shadow_y);
    number("shadow_blur", k.shadow_blur);
    number("blur", k.blur);
    text("font", k.font);
    k.weight = rd.integer32(*o, "weight", "look", k.weight);
    flag("italic", k.italic);
    text("align", k.align);
    number("letter_spacing", k.letter_spacing);
    number("line_height", k.line_height);
    flag("wrap", k.wrap);
    flag("fit", k.fit);
    text("image_fit", k.image_fit);
    return k;
}

Jv enc_layer(const Layer& l) {
    Jv o{Json::objectValue};
    o["id"] = enc(l.id);
    o["name"] = l.name;
    o["kind"] = std::string{to_string(l.kind)};
    o["visible"] = l.visible;
    o["locked"] = l.locked;
    o["x"] = enc_channel(l.x);
    o["y"] = enc_channel(l.y);
    o["width"] = enc_channel(l.width);
    o["height"] = enc_channel(l.height);
    o["rotation"] = enc_channel(l.rotation);
    o["opacity"] = enc_channel(l.opacity);
    o["color"] = static_cast<Json::UInt>(l.color);
    o["text"] = l.text;
    o["data_field"] = l.data_field;
    o["font_size"] = l.font_size;
    o["source"] = l.source;
    if (l.in != 0)
        o["in"] = static_cast<Json::Int64>(l.in);
    if (l.out)
        o["out"] = static_cast<Json::Int64>(*l.out);
    if (l.look != Look{})
        o["look"] = enc_look(l.look);
    if (!l.mask.is_nil())
        o["mask"] = enc(l.mask);
    return o;
}

} // namespace

std::string timeline_to_json(const Timeline& timeline, std::uint64_t generation) {
    Jv root{Json::objectValue};
    root["format"] = "munkicast.timeline";
    root["schema_version"] = kSchemaVersion;
    root["generation"] = static_cast<Json::UInt64>(generation);
    root["id"] = enc(timeline.id);
    root["name"] = timeline.name;
    root["fps"] = enc(timeline.fps);
    root["width"] = timeline.width;
    root["height"] = timeline.height;
    root["playhead"] = static_cast<Json::Int64>(timeline.playhead);
    root["master_gain_db"] = timeline.master_gain_db;
    if (timeline.first_timecode != 0)
        root["first_timecode"] = static_cast<Json::Int64>(timeline.first_timecode);
    if (timeline.in_point)
        root["in_point"] = static_cast<Json::Int64>(*timeline.in_point);
    if (timeline.out_point)
        root["out_point"] = static_cast<Json::Int64>(*timeline.out_point);

    Jv tracks{Json::arrayValue};
    for (const Track& t : timeline.tracks)
        tracks.append(enc_track(t));
    root["tracks"] = tracks;

    root["markers"] = enc_markers(timeline.markers);
    return write(root);
}

std::string graphic_to_json(const Graphic& graphic, std::uint64_t generation) {
    Jv root{Json::objectValue};
    root["format"] = "munkicast.graphic";
    root["schema_version"] = kSchemaVersion;
    root["generation"] = static_cast<Json::UInt64>(generation);
    root["id"] = enc(graphic.id);
    root["name"] = graphic.name;
    root["fps"] = enc(graphic.fps);
    root["width"] = graphic.width;
    root["height"] = graphic.height;
    root["duration"] = static_cast<Json::Int64>(graphic.duration);
    root["playhead"] = static_cast<Json::Int64>(graphic.playhead);
    if (graphic.stop)
        root["stop"] = static_cast<Json::Int64>(*graphic.stop);
    if (graphic.loop)
        root["loop"] = static_cast<Json::Int64>(*graphic.loop);
    for (const GraphicField& f : graphic.fields) {
        Jv o{Json::objectValue};
        o["key"] = f.key;
        o["label"] = f.label;
        o["type"] = f.type;
        o["value"] = f.value;
        for (const std::string& option : f.options)
            o["options"].append(option);
        root["fields"].append(o);
    }
    if (!graphic.script.empty())
        root["script"] = graphic.script;
    for (const GraphicFont& f : graphic.fonts) {
        Jv o{Json::objectValue};
        o["family"] = f.family;
        o["file"] = f.file;
        root["fonts"].append(o);
    }

    Jv layers{Json::arrayValue};
    for (const Layer& l : graphic.layers)
        layers.append(enc_layer(l));
    root["layers"] = layers;
    return write(root);
}

std::expected<SubdocFile<Timeline>, std::string> timeline_from_json(std::string_view text) {
    std::string parse_error;
    const auto root = parse_text(text, parse_error);
    if (!root)
        return std::unexpected(parse_error);
    if (!root->isObject())
        return std::unexpected("the timeline file is not a JSON object");

    Rd rd;
    if (!detail::check_version(rd, *root, "timeline"))
        return std::unexpected(rd.error());

    SubdocFile<Timeline> out;
    out.schema_version =
        static_cast<int>(rd.integer(*root, "schema_version", "timeline", kSchemaVersion));
    const std::int64_t gen = rd.integer(*root, "generation", "timeline", 0);
    out.generation = gen < 0 ? 0 : static_cast<std::uint64_t>(gen);

    Timeline& t = out.document;
    t.id = rd.id(*root, "id", "timeline");
    t.name = rd.text(*root, "name", "timeline");
    if (const Jv* f = rd.object(*root, "fps", "timeline")) {
        t.fps.num = rd.integer32(*f, "num", "timeline", t.fps.num);
        t.fps.den = rd.integer32(*f, "den", "timeline", t.fps.den);
    }
    t.width = rd.integer32(*root, "width", "timeline", t.width);
    t.height = rd.integer32(*root, "height", "timeline", t.height);
    t.playhead = rd.integer(*root, "playhead", "timeline", 0);
    t.master_gain_db = rd.number(*root, "master_gain_db", "timeline", 0.0);
    t.first_timecode = rd.integer(*root, "first_timecode", "timeline", 0);
    if (root->isMember("in_point"))
        t.in_point = rd.integer(*root, "in_point", "timeline", 0);
    if (root->isMember("out_point"))
        t.out_point = rd.integer(*root, "out_point", "timeline", 0);

    if (const Jv* tracks = rd.array(*root, "tracks", "timeline")) {
        for (const Jv& tv : *tracks) {
            Track track;
            track.id = rd.id(tv, "id", "track");
            track.name = rd.text(tv, "name", "track");
            track.kind = rd.enumerated(tv, "kind", "track", track_kind_from_string,
                                       TrackKind::Video);
            track.enabled = rd.boolean(tv, "enabled", "track", true);
            track.locked = rd.boolean(tv, "locked", "track", false);
            track.muted = rd.boolean(tv, "muted", "track", false);
            track.solo = rd.boolean(tv, "solo", "track", false);
            track.gain_db = rd.number(tv, "gain_db", "track", 0.0);
            track.pan = rd.number(tv, "pan", "track", 0.0);
            track.patched = rd.boolean(tv, "patched", "track", true);
            track.armed = rd.boolean(tv, "armed", "track", false);
            track.automation = rd.enumerated(tv, "automation", "track",
                                             automation_mode_from_string, AutomationMode::Read);
            track.auto_select = rd.boolean(tv, "auto_select", "track", true);
            track.color =
                static_cast<std::uint32_t>(rd.integer(tv, "color", "track", 0)) & 0xFFFFFFU;
            track.height = rd.integer32(tv, "height", "track", 0);
            if (const Jv* clips = rd.array(tv, "clips", "track")) {
                for (const Jv& cv : *clips) {
                    Clip clip;
                    clip.id = rd.id(cv, "id", "clip");
                    clip.source = rd.text(cv, "source", "clip");
                    clip.name = rd.text(cv, "name", "clip");
                    clip.start = rd.integer(cv, "start", "clip", 0);
                    clip.duration = rd.integer(cv, "duration", "clip", 0);
                    clip.source_in = rd.integer(cv, "source_in", "clip", 0);
                    clip.gain_db = rd.number(cv, "gain_db", "clip", 0.0);
                    clip.effects = dec_effects(rd, cv, "effects", "clip");
                    // A timeline written before clips carried real effects says only that
                    // the clip had some. Keeping the flag's meaning costs one placeholder
                    // and keeps the fx badge truthful on a file an older build wrote.
                    if (clip.effects.empty() && rd.boolean(cv, "has_effects", "clip", false)) {
                        Effect carried;
                        carried.id = Id::generate();
                        carried.type = "filter.unknown";
                        carried.name = "Effect";
                        clip.effects.push_back(std::move(carried));
                    }
                    if (const Jv* tr = rd.object(cv, "transition", "clip")) {
                        clip.transition.kind =
                            rd.enumerated(*tr, "kind", "clip", transition_kind_from_string,
                                          TransitionKind::Cut);
                        clip.transition.duration = rd.integer(*tr, "duration", "clip", 0);
                        clip.transition.align =
                            rd.enumerated(*tr, "align", "clip", transition_align_from_string,
                                          TransitionAlign::Centre);
                    }
                    dec_clip_look(rd, cv, clip);
                    track.clips.push_back(std::move(clip));
                }
            }
            t.tracks.push_back(std::move(track));
        }
    }

    t.markers = dec_markers(rd, *root, "timeline");

    if (!rd.ok())
        return std::unexpected(rd.error());
    // A file that parses but does not describe a timeline is corruption, and it must not reach
    // the editor: every edit operation assumes clips are sorted and do not overlap.
    if (const auto bad = t.validate())
        return std::unexpected(*bad);
    return out;
}

std::expected<SubdocFile<Graphic>, std::string> graphic_from_json(std::string_view text) {
    std::string parse_error;
    const auto root = parse_text(text, parse_error);
    if (!root)
        return std::unexpected(parse_error);
    if (!root->isObject())
        return std::unexpected("the graphic file is not a JSON object");

    Rd rd;
    if (!detail::check_version(rd, *root, "graphic"))
        return std::unexpected(rd.error());

    SubdocFile<Graphic> out;
    out.schema_version =
        static_cast<int>(rd.integer(*root, "schema_version", "graphic", kSchemaVersion));
    const std::int64_t gen = rd.integer(*root, "generation", "graphic", 0);
    out.generation = gen < 0 ? 0 : static_cast<std::uint64_t>(gen);

    Graphic& g = out.document;
    g.id = rd.id(*root, "id", "graphic");
    g.name = rd.text(*root, "name", "graphic");
    if (const Jv* f = rd.object(*root, "fps", "graphic")) {
        g.fps.num = rd.integer32(*f, "num", "graphic", g.fps.num);
        g.fps.den = rd.integer32(*f, "den", "graphic", g.fps.den);
    }
    g.width = rd.integer32(*root, "width", "graphic", g.width);
    g.height = rd.integer32(*root, "height", "graphic", g.height);
    g.duration = rd.integer(*root, "duration", "graphic", g.duration);
    g.playhead = rd.integer(*root, "playhead", "graphic", 0);
    // Asked for only when there: each is new since the format's first files, and `Rd` answers a
    // missing array as a fault in the file.
    if (root->isMember("stop"))
        g.stop = rd.integer(*root, "stop", "graphic", 0);
    if (root->isMember("loop"))
        g.loop = rd.integer(*root, "loop", "graphic", 0);
    if (root->isMember("script"))
        g.script = rd.text(*root, "script", "graphic");
    if (const Jv* fields = root->isMember("fields") ? rd.array(*root, "fields", "graphic") : nullptr) {
        for (const Jv& fv : *fields) {
            GraphicField f;
            f.key = rd.text(fv, "key", "field");
            f.label = rd.text(fv, "label", "field");
            f.type = rd.text(fv, "type", "field");
            f.value = rd.text(fv, "value", "field");
            if (fv.isObject() && fv.isMember("options") && fv["options"].isArray())
                for (const Jv& option : fv["options"])
                    if (option.isString())
                        f.options.push_back(option.asString());
            g.fields.push_back(std::move(f));
        }
    }
    if (const Jv* fonts = root->isMember("fonts") ? rd.array(*root, "fonts", "graphic") : nullptr)
        for (const Jv& fv : *fonts)
            g.fonts.push_back({rd.text(fv, "family", "font"), rd.text(fv, "file", "font")});

    if (const Jv* layers = rd.array(*root, "layers", "graphic")) {
        for (const Jv& lv : *layers) {
            Layer l;
            l.id = rd.id(lv, "id", "layer");
            l.name = rd.text(lv, "name", "layer");
            l.kind = rd.enumerated(lv, "kind", "layer", layer_kind_from_string, LayerKind::Rect);
            l.visible = rd.boolean(lv, "visible", "layer", true);
            l.locked = rd.boolean(lv, "locked", "layer", false);
            l.x = dec_channel(rd, lv, "x", "layer");
            l.y = dec_channel(rd, lv, "y", "layer");
            l.width = dec_channel(rd, lv, "width", "layer");
            l.height = dec_channel(rd, lv, "height", "layer");
            l.rotation = dec_channel(rd, lv, "rotation", "layer");
            l.opacity = dec_channel(rd, lv, "opacity", "layer");
            l.color = static_cast<std::uint32_t>(rd.integer(lv, "color", "layer", 0xFFFFFF));
            l.text = rd.text(lv, "text", "layer");
            l.data_field = rd.text(lv, "data_field", "layer");
            l.font_size = rd.number(lv, "font_size", "layer", 48.0);
            l.source = rd.text(lv, "source", "layer");
            l.in = rd.integer(lv, "in", "layer", 0);
            if (lv.isObject() && lv.isMember("out"))
                l.out = rd.integer(lv, "out", "layer", 0);
            l.look = dec_look(rd, lv);
            if (lv.isObject() && lv.isMember("mask"))
                l.mask = rd.id(lv, "mask", "layer");
            g.layers.push_back(std::move(l));
        }
    }

    if (!rd.ok())
        return std::unexpected(rd.error());
    if (const auto bad = g.validate())
        return std::unexpected(*bad);
    return out;
}

std::expected<std::vector<Asset>, std::string> assets_from_json(std::string_view text) {
    std::string parse_error;
    const auto root = parse_text(text, parse_error);
    if (!root)
        return std::unexpected(parse_error);
    if (!root->isObject())
        return std::unexpected("the asset manifest is not a JSON object");

    Rd rd;
    if (!check_version(rd, *root, "assets"))
        return std::unexpected(rd.error());

    std::vector<Asset> out;
    if (const Jv* a = rd.array(*root, "assets", "assets")) {
        for (const Jv& v : *a) {
            if (!v.isObject()) {
                rd.fail("assets", "an asset is not an object");
                break;
            }
            Asset asset;
            asset.id = rd.id(v, "id", "assets");
            asset.path = rd.text(v, "path", "assets");
            asset.sha256 = rd.text(v, "sha256", "assets");
            const std::int64_t bytes = rd.integer(v, "bytes", "assets", 0);
            asset.bytes = bytes < 0 ? 0 : static_cast<std::uint64_t>(bytes);
            if (const Jv* hints = rd.array(v, "relocation_hints", "assets"))
                for (const Jv& h : *hints)
                    if (h.isString())
                        asset.relocation_hints.push_back(h.asString());
            out.push_back(std::move(asset));
        }
    }
    if (!rd.ok())
        return std::unexpected(rd.error());
    return out;
}

std::expected<ProjectFile, std::string> project_from_json(std::string_view text) {
    std::string parse_error;
    const auto root = parse_text(text, parse_error);
    if (!root)
        return std::unexpected(parse_error);
    if (!root->isObject())
        return std::unexpected("the project file is not a JSON object");

    Rd rd;
    if (!check_version(rd, *root, "project"))
        return std::unexpected(rd.error());

    Project p;
    p.schema_version = static_cast<int>(rd.integer(*root, "schema_version", "project",
                                                   kSchemaVersion));
    p.id = rd.id(*root, "id", "project");
    p.name = rd.text(*root, "name", "project");
    const std::int64_t gen = rd.integer(*root, "generation", "project", 0);
    p.generation = gen < 0 ? 0 : static_cast<std::uint64_t>(gen);

    if (const Jv* a = rd.array(*root, "canvases", "project")) {
        for (const Jv& v : *a)
            p.canvases.push_back(dec_canvas(rd, v, "project.canvases"));
    }

    if (const Jv* a = rd.array(*root, "scene_links", "project")) {
        for (const Jv& v : *a)
            p.scene_links.push_back(dec_scene_link(rd, v, "project.scene_links"));
    }

    if (const Jv* a = rd.array(*root, "buses", "project")) {
        for (const Jv& v : *a)
            p.buses.push_back(dec_bus(rd, v, "project.buses"));
    }

    if (const Jv* a = rd.array(*root, "decks", "project")) {
        for (const Jv& v : *a) {
            p.decks.push_back(dec_deck(rd, v, "project.decks"));
        }
    }

    if (const Jv* a = rd.array(*root, "sources", "project")) {
        for (const Jv& v : *a)
            p.sources.push_back(dec_source(rd, v, "project.sources"));
    }

    if (const Jv* a = rd.array(*root, "audioEncodes", "project")) {
        for (const Jv& v : *a)
            p.audio_encodes.push_back(dec_audio_encode(rd, v, "project.audioEncodes"));
    }
    if (const Jv* a = rd.array(*root, "encodes", "project")) {
        for (const Jv& v : *a)
            p.encodes.push_back(dec_encode(rd, v, "project.encodes"));
    }

    std::vector<LegacyOutputEncode> legacy;
    if (const Jv* a = rd.array(*root, "outputs", "project")) {
        for (const Jv& v : *a) {
            p.outputs.push_back(dec_output(rd, v, "project.outputs"));
            // A version 1 output held its own canvas and encoder settings. They are kept here
            // rather than thrown away, because the migration turns them into Encodes and an
            // output that lost its bitrate on the way in would be a silent downgrade.
            if (v.isObject() && v.isMember("canvas") && !v.isMember("encode")) {
                legacy.push_back(LegacyOutputEncode{p.outputs.back().id,
                                                    rd.id(v, "canvas", "project.outputs"),
                                                    dec_encoder_config(rd, v, "encoder",
                                                                       "project.outputs")});
            }
        }
    }

    if (const Jv* sv = rd.object(*root, "settings", "project"))
        p.settings = dec_settings(rd, *sv, "project.settings");

    std::vector<SceneRef> scene_refs;
    if (const Jv* a = rd.array(*root, "scenes", "project")) {
        for (const Jv& v : *a) {
            if (!v.isObject()) {
                rd.fail("project.scenes", "a scene entry is not an object");
                break;
            }
            SceneRef ref;
            ref.id = rd.id(v, "id", "project.scenes");
            ref.name = rd.text(v, "name", "project.scenes");
            const std::int64_t g = rd.integer(v, "generation", "project.scenes", 0);
            ref.generation = g < 0 ? 0 : static_cast<std::uint64_t>(g);
            scene_refs.push_back(std::move(ref));
        }
    }

    // The sub-document manifests. Absent in a file written before they existed, which reads as
    // a project with no timelines and no graphics -- exactly what it is.
    auto read_manifest = [&rd, &root](const char* key, const char* path) {
        std::vector<SubdocRef> refs;
        if (const Jv* a = rd.array(*root, key, path)) {
            for (const Jv& v : *a) {
                if (!v.isObject()) {
                    rd.fail(path, "an entry is not an object");
                    break;
                }
                SubdocRef ref;
                ref.id = rd.id(v, "id", path);
                ref.name = rd.text(v, "name", path);
                const std::int64_t g = rd.integer(v, "generation", path, 0);
                ref.generation = g < 0 ? 0 : static_cast<std::uint64_t>(g);
                refs.push_back(std::move(ref));
            }
        }
        return refs;
    };
    p.timelines = read_manifest("timelines", "project.timelines");
    p.graphics = read_manifest("graphics", "project.graphics");

    if (!rd.ok())
        return std::unexpected(rd.error());
    return ProjectFile{std::move(p), std::move(scene_refs), std::move(legacy)};
}

} // namespace ldoc
