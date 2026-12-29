// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The inspector's half of the Edit controller: what a clip is set to, keyframes, titles and
// generators, and the effects library they come out of.

#include "edit.hpp"
#include "preferences.hpp"

#include "assetcache.hpp"
#include "editconvert.hpp"

#include <QColor>
#include <QDir>
#include <QFileInfo>

#include <lcomp/filters.hpp>
#include <lcore/atomic_file.hpp>
#include <ldoc/json.hpp>

#include <algorithm>
#include <set>
#include <cmath>
#include <format>

namespace munkicast::ui {
namespace {

using ldoc::Frame;
using ldoc::Id;
using ldoc::TrackKind;

bool is_audio_param(std::string_view name) { return name == "volume" || name == "pan"; }

QVariant setting_variant(const ldoc::ParamValue& v) {
    if (const auto* s = std::get_if<std::string>(&v))
        return QString::fromStdString(*s);
    if (const auto* i = std::get_if<std::int64_t>(&v))
        return QVariant::fromValue(static_cast<qlonglong>(*i));
    if (const auto* d = std::get_if<double>(&v))
        return *d;
    if (const auto* b = std::get_if<bool>(&v))
        return *b;
    return {};
}

ldoc::ParamValue setting_value(const QVariant& value) {
    switch (value.typeId()) {
    case QMetaType::Bool:
        return value.toBool();
    case QMetaType::Int:
    case QMetaType::UInt:
    case QMetaType::LongLong:
    case QMetaType::ULongLong:
        return static_cast<std::int64_t>(value.toLongLong());
    case QMetaType::Double:
    case QMetaType::Float:
        return value.toDouble();
    default:
        return value.toString().toStdString();
    }
}

QVariantList effects_map(const ldoc::Clip* clip) {
    QVariantList out;
    if (!clip)
        return out;
    for (const ldoc::Effect& e : clip->effects) {
        QVariantMap params;
        for (const auto& [key, value] : e.params)
            params.insert(QString::fromStdString(key), setting_variant(value));
        out.append(QVariantMap{{QStringLiteral("id"), to_qt(e.id)},
                               {QStringLiteral("type"), QString::fromStdString(e.type)},
                               {QStringLiteral("name"), QString::fromStdString(e.name)},
                               {QStringLiteral("enabled"), e.enabled},
                               {QStringLiteral("params"), params}});
    }
    return out;
}

struct Preset {
    const char* type;
    const char* title;
    const char* generator;
    ldoc::ParamMap settings;
};

/// Titles: one generator, several starting points. Positions are fractions of the frame, so a
/// title made at 1080 lines sits in the same place at 2160.
const std::vector<Preset>& titles() {
    static const std::vector<Preset> all{
        {"text", "Text", "text", {{"text", std::string{"Basic Title"}}}},
        {"text-plus-box",
         "Text With Background",
         "text",
         {{"text", std::string{"Basic Title"}}, {"background", 0.6}}},
        {"lower-left",
         "Left Lower Third",
         "text",
         {{"text", std::string{"Name\nTitle"}},
          {"x", 0.08},
          {"y", 0.82},
          {"align", std::string{"left"}},
          {"size", 54.0}}},
        {"lower-middle",
         "Middle Lower Third",
         "text",
         {{"text", std::string{"Name\nTitle"}}, {"y", 0.82}, {"size", 54.0}}},
        {"lower-right",
         "Right Lower Third",
         "text",
         {{"text", std::string{"Name\nTitle"}},
          {"x", 0.92},
          {"y", 0.82},
          {"align", std::string{"right"}},
          {"size", 54.0}}},
        {"scroll",
         "Scroll",
         "text",
         {{"text", std::string{"Directed by\nA Name\n\nEdited by\nAnother Name"}},
          {"size", 60.0},
          {"scroll", true}}},
    };
    return all;
}

const std::vector<Preset>& generators() {
    static const std::vector<Preset> all{
        {"solid", "Solid Color", "solid", {{"color", std::string{"#1f4e79"}}}},
        {"gradient",
         "Four Color Gradient",
         "gradient",
         {{"color", std::string{"#0b2447"}},
          {"color2", std::string{"#19376d"}},
          {"color3", std::string{"#576cbc"}},
          {"color4", std::string{"#a5d7e8"}}}},
        {"grey-scale",
         "Grey Scale",
         "gradient",
         {{"color", std::string{"#000000"}},
          {"color2", std::string{"#ffffff"}},
          {"color3", std::string{"#000000"}},
          {"color4", std::string{"#ffffff"}}}},
        {"bars", "SMPTE Color Bars", "bars", {}},
        {"adjustment", "Adjustment Clip", "adjustment", {}},
    };
    return all;
}

const Preset* preset(const std::vector<Preset>& in, const QString& type) {
    const auto it = std::ranges::find_if(
        in, [&](const Preset& p) { return type == QLatin1String(p.type); });
    return it == in.end() ? nullptr : &*it;
}

QString transition_title(ldoc::TransitionKind kind) {
    using K = ldoc::TransitionKind;
    switch (kind) {
    case K::Cut:           return Edit::tr("Cut");
    case K::CrossDissolve: return Edit::tr("Cross Dissolve");
    case K::DipToBlack:    return Edit::tr("Dip To Black");
    case K::DipToWhite:    return Edit::tr("Dip To White");
    case K::Push:          return Edit::tr("Push");
    case K::Slide:         return Edit::tr("Slide");
    case K::WipeRight:     return Edit::tr("Edge Wipe Right");
    case K::WipeLeft:      return Edit::tr("Edge Wipe Left");
    case K::WipeDown:      return Edit::tr("Edge Wipe Down");
    case K::WipeUp:        return Edit::tr("Edge Wipe Up");
    case K::Iris:          return Edit::tr("Oval Iris");
    case K::ClockWipe:     return Edit::tr("Clock Wipe");
    case K::Zoom:          return Edit::tr("Zoom");
    }
    return {};
}

} // namespace

std::shared_ptr<const ldoc::Timeline> Edit::readTimeline(const std::string& path) const {
    const auto text = lc::read_file(path);
    if (!text)
        return nullptr;
    auto loaded = ldoc::timeline_from_json(*text);
    if (loaded)
        bringHome(loaded->document);
    return loaded ? std::make_shared<const ldoc::Timeline>(std::move(loaded->document)) : nullptr;
}

const ldoc::Clip* Edit::inspectedClip(TrackKind kind) const {
    const ldoc::Timeline* t = shown();
    if (!t)
        return nullptr;
    for (const Id& id : selection_)
        if (const ldoc::Track* track = ldoc::track_of(*t, id); track && track->kind == kind)
            return track->clip(id);
    if (!selection_.empty()) {
        // The other half of what is picked, so choosing the picture still shows its sound.
        for (const Id& id : ldoc::with_links(*t, selection_))
            if (const ldoc::Track* track = ldoc::track_of(*t, id); track && track->kind == kind)
                return track->clip(id);
        return nullptr;
    }
    // Nothing picked: what is on screen. The top picture, or the first sound.
    const ldoc::Clip* found = nullptr;
    for (const ldoc::Track& track : t->tracks) {
        if (track.kind != kind || !track.auto_select)
            continue;
        const ldoc::Clip* c = track.clip_at(playing() ? inspecting_at_ : t->playhead);
        if (c && (kind == TrackKind::Video || !found))
            found = c;
    }
    return found;
}

std::vector<Id> Edit::inspectedClips(const QString& param) const {
    const TrackKind kind =
        is_audio_param(param.toStdString()) ? TrackKind::Audio : TrackKind::Video;
    std::vector<Id> out;
    for (const Id& id : selection_)
        if (isAudioClip(id) == (kind == TrackKind::Audio))
            out.push_back(id);
    if (out.empty())
        if (const ldoc::Clip* clip = inspectedClip(kind))
            out.push_back(clip->id);
    return out;
}

QVariantMap Edit::inspected() const {
    if (!inspected_stale_)
        return inspected_cache_;
    const ldoc::Timeline* t = shown();
    const ldoc::Clip* video = inspectedClip(TrackKind::Video);
    const ldoc::Clip* audio = inspectedClip(TrackKind::Audio);
    const ldoc::Clip* clip = video ? video : audio;
    const_cast<Edit*>(this)->last_inspected_video_ = video ? video->id : ldoc::Id{};
    const_cast<Edit*>(this)->last_inspected_audio_ = audio ? audio->id : ldoc::Id{};
    const_cast<Edit*>(this)->last_inspected_under_ = t && clip && clip->covers(t->playhead);
    if (!t || (!clip && transition_.is_nil())) {
        inspected_cache_.clear();
        inspected_stale_ = false;
        return inspected_cache_;
    }

    const auto params = [&](const ldoc::Clip* c, bool sound) {
        QVariantMap out;
        if (!c)
            return out;
        const Frame at = std::clamp<Frame>(t->playhead, c->start, c->end() - 1);
        for (const ldoc::ClipParam& p : ldoc::clip_params()) {
            if (is_audio_param(p.name) != sound)
                continue;
            const auto held = c->params.find(p.name);
            const bool animated = held != c->params.end() && held->second.animated();
            QString ease;
            bool keyed = false;
            if (animated)
                for (const ldoc::Keyframe& k : held->second.keys)
                    if (k.at == at - c->start) {
                        keyed = true;
                        ease = QString::fromUtf8(to_string(k.ease).data(),
                                                 qsizetype(to_string(k.ease).size()));
                    }
            out.insert(QString::fromUtf8(p.name.data(), qsizetype(p.name.size())),
                       QVariantMap{{QStringLiteral("value"), c->param_set(p.name, at)},
                                   {QStringLiteral("standard"), p.standard},
                                   {QStringLiteral("min"), p.minimum},
                                   {QStringLiteral("max"), p.maximum},
                                   {QStringLiteral("animated"), animated},
                                   {QStringLiteral("keyed"), keyed},
                                   {QStringLiteral("ease"), ease},
                                   {QStringLiteral("changed"), held != c->params.end()}});
        }
        return out;
    };

    // A picture and the sound that came with it are one clip to look at.
    std::set<Id> linked;
    int shots = 0;
    for (const Id& id : selection_) {
        const ldoc::Track* on = ldoc::track_of(*t, id);
        const ldoc::Clip* c = on ? on->clip(id) : nullptr;
        if (c && (c->link.is_nil() || linked.insert(c->link).second))
            ++shots;
    }

    // Every stretch of the clip that has a speed, the first from its start.
    QVariantList points;
    if (clip && !clip->ramp.empty()) {
        const auto add = [&](Frame at, double speed) {
            points.append(QVariantMap{{QStringLiteral("frame"), int(clip->start + at)},
                                      {QStringLiteral("code"), timecode(int(clip->start + at))},
                                      {QStringLiteral("speed"), speed * 100.0}});
        };
        add(0, clip->speed);
        for (const ldoc::SpeedPoint& p : clip->ramp)
            add(p.at, p.speed);
    }

    QVariantMap out;
    if (clip) {
        QVariantMap settings;
        for (const auto& [key, value] : clip->settings)
            settings.insert(QString::fromStdString(key), setting_variant(value));
        const auto blend = to_string(clip->blend);
        out = {{QStringLiteral("id"), to_qt(clip->id)},
               {QStringLiteral("name"), QString::fromStdString(clip->name)},
               {QStringLiteral("source"), QString::fromStdString(clip->source)},
               {QStringLiteral("generator"), QString::fromStdString(clip->generator)},
               {QStringLiteral("settings"), settings},
               {QStringLiteral("hasVideo"), video != nullptr},
               {QStringLiteral("hasAudio"), audio != nullptr},
               {QStringLiteral("video"), params(video, false)},
               {QStringLiteral("audio"), params(audio, true)},
               {QStringLiteral("blend"),
                QString::fromUtf8(blend.data(), qsizetype(blend.size()))},
               {QStringLiteral("flipX"), clip->flip_x},
               {QStringLiteral("flipY"), clip->flip_y},
               {QStringLiteral("enabled"), clip->enabled},
               {QStringLiteral("speed"), clip->speed * 100.0},
               {QStringLiteral("speedPoints"), points},
               {QStringLiteral("start"), timecode(int(clip->start))},
               {QStringLiteral("end"), timecode(int(clip->end()))},
               {QStringLiteral("length"), durationCode(int(clip->duration))},
               {QStringLiteral("sourceIn"), durationCode(int(clip->source_in))},
               {QStringLiteral("fadeIn"), int(clip->fade_in)},
               {QStringLiteral("fadeOut"), int(clip->fade_out)},
               {QStringLiteral("count"), shots},
               {QStringLiteral("bypassComposite"), clip->bypassed("composite")},
               {QStringLiteral("bypassTransform"), clip->bypassed("transform")},
               {QStringLiteral("bypassCrop"), clip->bypassed("crop")},
               {QStringLiteral("bypassAudio"), audio && audio->bypassed("audio")},
               {QStringLiteral("underPlayhead"), clip->covers(t->playhead)},
               {QStringLiteral("videoId"), video ? to_qt(video->id) : QString{}},
               {QStringLiteral("audioId"), audio ? to_qt(audio->id) : QString{}},
               {QStringLiteral("videoEffects"), effects_map(video)},
               {QStringLiteral("audioEffects"), effects_map(audio)}};
        // How large the picture is in the timeline's frame before anything is done to it.
        double wide = t->width;
        double tall = t->height;
        if (video && video->is_media())
            if (const QSize size = probed(QString::fromStdString(video->source)).size;
                !size.isEmpty()) {
                const double k = std::min(wide / size.width(), tall / size.height());
                wide = size.width() * k;
                tall = size.height() * k;
            }
        out.insert(QStringLiteral("frameWidth"), wide);
        out.insert(QStringLiteral("frameHeight"), tall);
        if (!clip->source.empty() && clip->is_media()) {
            const Probe& probe = probed(QString::fromStdString(clip->source));
            out.insert(QStringLiteral("file"),
                       QVariantMap{{QStringLiteral("size"), probe.size},
                                   {QStringLiteral("codec"), probe.codec},
                                   {QStringLiteral("audioCodec"), probe.audio_codec},
                                   {QStringLiteral("seconds"), probe.duration}});
        }
    }

    // The transition picked, or the one into the clip shown.
    const ldoc::Clip* into = transition_.is_nil() ? clip : findClip(transition_);
    if (into && into->transition.real()) {
        const auto kind = to_string(into->transition.kind);
        const auto align = to_string(into->transition.align);
        out.insert(QStringLiteral("transition"),
                   QVariantMap{
                       {QStringLiteral("kind"), QString::fromUtf8(kind.data(), qsizetype(kind.size()))},
                       {QStringLiteral("title"), transition_title(into->transition.kind)},
                       {QStringLiteral("frames"), int(into->transition.duration)},
                       {QStringLiteral("seconds"), double(into->transition.duration) / fps()},
                       {QStringLiteral("align"),
                        QString::fromUtf8(align.data(), qsizetype(align.size()))}});
    }
    out.insert(QStringLiteral("transitionPicked"), !transition_.is_nil());
    inspected_cache_ = std::move(out);
    inspected_stale_ = false;
    return inspected_cache_;
}

// ---- values and keyframes --------------------------------------------------------------------

void Edit::setParam(const QString& name, double value) { setParams({{name, value}}); }

void Edit::setParams(const QVariantMap& values) {
    if (values.isEmpty())
        return;
    const auto clips = inspectedClips(values.firstKey());
    if (clips.empty())
        return;
    const Frame playhead_at = playhead();
    editClips("Set " + std::string{ldoc::param_title(values.firstKey().toStdString())}, clips,
              [&](ldoc::Clip& c) {
        for (const auto& [name, given] : values.asKeyValueRange()) {
            const std::string key = name.toStdString();
            const ldoc::ClipParam* info = ldoc::clip_param(key);
            if (!info)
                continue;
            const double value = std::clamp(given.toDouble(), info->minimum, info->maximum);
            ldoc::Channel& channel =
                c.params.try_emplace(key, ldoc::Channel{info->standard, {}}).first->second;
            if (channel.animated()) {
                // Once a value moves, setting it here means here: a key under the playhead.
                const Frame at = std::clamp<Frame>(playhead_at - c.start, 0, c.duration - 1);
                const auto it =
                    std::ranges::lower_bound(channel.keys, at, {}, &ldoc::Keyframe::at);
                if (it != channel.keys.end() && it->at == at)
                    it->value = value;
                else
                    channel.keys.insert(it, ldoc::Keyframe{at, value, true});
                continue;
            }
            channel.constant = value;
            if (value == info->standard)
                c.params.erase(key);
        }
    }, QStringLiteral("clip.param:%1:%2")
           .arg(QStringList(values.keys()).join(QLatin1Char(',')), to_qt(clips.front())));
}

void Edit::resetParams(const QStringList& names) {
    if (names.isEmpty())
        return;
    editClips("Reset " + std::string{ldoc::param_title(names.front().toStdString())},
              inspectedClips(names.front()), [&](ldoc::Clip& c) {
        for (const QString& name : names) {
            c.params.erase(name.toStdString());
            if (name == QLatin1String("volume"))
                c.gain_db = 0.0;
        }
    });
}

void Edit::toggleKeys(const QStringList& names) {
    if (names.isEmpty())
        return;
    const Frame now = playhead();
    editClips("Keyframe", inspectedClips(names.front()), [&](ldoc::Clip& c) {
        if (!c.covers(now))
            return;
        const Frame at = now - c.start;
        const auto keyed = [&](const QString& name) {
            const auto it = c.params.find(name.toStdString());
            return it != c.params.end() &&
                   std::ranges::contains(it->second.keys, at, &ldoc::Keyframe::at);
        };
        const bool off = std::ranges::all_of(names, keyed);
        for (const QString& name : names) {
            const std::string key = name.toStdString();
            const ldoc::ClipParam* info = ldoc::clip_param(key);
            if (!info || (!off && keyed(name)))
                continue;
            const double value = c.param_set(key, now);
            ldoc::Channel& channel =
                c.params.try_emplace(key, ldoc::Channel{info->standard, {}}).first->second;
            const auto it = std::ranges::lower_bound(channel.keys, at, {}, &ldoc::Keyframe::at);
            if (!off) {
                channel.keys.insert(it, ldoc::Keyframe{at, value, true});
                continue;
            }
            channel.keys.erase(it);
            // The last key taken away leaves the value it had, not the one from before any.
            if (channel.keys.empty())
                channel.constant = value;
            if (channel.keys.empty() && value == info->standard)
                c.params.erase(key);
        }
    });
}

void Edit::setBypass(const QString& group, bool on) {
    editClips(on ? "Bypass " + group.toStdString() : "Use " + group.toStdString(),
              inspectedClips(group == QLatin1String("audio") ? QStringLiteral("volume")
                                                             : QString{}),
              [&](ldoc::Clip& c) {
                  const std::string key = "bypass_" + group.toStdString();
                  if (on)
                      c.settings[key] = true;
                  else
                      c.settings.erase(key);
              });
}

void Edit::stepKey(const QString& name, bool forward) {
    const std::string key = name.toStdString();
    const ldoc::Clip* c =
        inspectedClip(is_audio_param(key) ? TrackKind::Audio : TrackKind::Video);
    if (!c)
        return;
    std::vector<Frame> stops;
    if (const auto it = c->params.find(key); it != c->params.end())
        for (const ldoc::Keyframe& k : it->second.keys)
            stops.push_back(c->start + k.at);
    jump(forward, stops);
}

void Edit::setKeyEase(const QString& name, const QString& ease) {
    const auto how = ldoc::ease_from_string(ease.toStdString());
    const std::string key = name.toStdString();
    const Frame now = playhead();
    if (!how)
        return;
    editClips("Keyframe curve", inspectedClips(name), [&](ldoc::Clip& c) {
        if (const auto it = c.params.find(key); it != c.params.end())
            for (ldoc::Keyframe& k : it->second.keys)
                if (k.at == now - c.start)
                    k.ease = *how;
    });
}

QStringList Edit::blendModes() const {
    QStringList out;
    for (int i = 0; i <= int(ldoc::BlendMode::Luminosity); ++i) {
        const auto name = to_string(ldoc::BlendMode(i));
        out << QString::fromUtf8(name.data(), qsizetype(name.size()));
    }
    return out;
}

void Edit::setBlend(const QString& mode) {
    if (const auto how = ldoc::blend_mode_from_string(mode.toStdString()))
        editClips("Composite mode", inspectedClips({}),
                  [&](ldoc::Clip& c) { c.blend = *how; });
}

void Edit::setFlip(bool x, bool y) {
    editClips("Flip", inspectedClips({}), [&](ldoc::Clip& c) {
        c.flip_x = x;
        c.flip_y = y;
    });
}

void Edit::setSetting(const QString& key, const QVariant& value) {
    const auto clips = inspectedClips({});
    const std::string name = key.toStdString();
    editClips("Set " + name, clips, [&](ldoc::Clip& c) {
        if (c.is_media())
            return;
        c.settings[name] = setting_value(value);
        // A title is called what it says, which is how one is found on a timeline.
        if (name == "text" && c.generator == "text") {
            const QString first = value.toString().section(QLatin1Char('\n'), 0, 0).trimmed();
            c.name = first.isEmpty() ? "Text" : "Text - " + first.toStdString();
        }
    }, QStringLiteral("clip.setting:%1:%2")
           .arg(key, clips.empty() ? QString{} : to_qt(clips.front())));
}

// ---- the library -----------------------------------------------------------------------------

QVariantList Edit::library() const {
    QVariantList out;
    const auto add = [&](const char* section, const char* group, const char* kind,
                         const QString& type, const QString& title) {
        out.append(QVariantMap{{QStringLiteral("section"), QLatin1String(section)},
                               {QStringLiteral("group"), tr(group)},
                               {QStringLiteral("kind"), QLatin1String(kind)},
                               {QStringLiteral("type"), type},
                               {QStringLiteral("title"), title}});
    };
    using K = ldoc::TransitionKind;
    for (const K kind : ldoc::transition_kinds()) {
        if (kind == K::Cut)
            continue;
        const bool wipe = kind == K::WipeRight || kind == K::WipeLeft || kind == K::WipeDown ||
                          kind == K::WipeUp || kind == K::ClockWipe;
        const bool motion = kind == K::Push || kind == K::Slide || kind == K::Zoom;
        const auto id = to_string(kind);
        add("video-transitions",
            kind == K::Iris ? QT_TR_NOOP("Iris")
            : wipe          ? QT_TR_NOOP("Wipe")
            : motion        ? QT_TR_NOOP("Motion")
                            : QT_TR_NOOP("Dissolve"),
            "transition", QString::fromUtf8(id.data(), qsizetype(id.size())),
            transition_title(kind));
    }
    std::ranges::stable_sort(out, {}, [](const QVariant& v) {
        const QString group = v.toMap().value(QStringLiteral("group")).toString();
        return group == tr("Dissolve") ? 0 : group == tr("Iris") ? 1 : group == tr("Motion") ? 2 : 3;
    });
    add("audio-transitions", QT_TR_NOOP("Cross Fade"), "audio-transition",
        QStringLiteral("cross-dissolve"), tr("Cross Fade 0 dB"));
    for (const Preset& p : titles())
        add("titles", QT_TR_NOOP("Titles"), "title", QLatin1String(p.type), tr(p.title));
    // The project's own graphics are titles too: made on the Graphics tab, cut in here.
    if (!dir_.empty())
        for (const QFileInfo& file :
             QDir(QString::fromStdString((dir_ / "Graphics").string()))
                 .entryInfoList({QStringLiteral("*.manim")}, QDir::Files, QDir::Name))
            add("titles", QT_TR_NOOP("Project Graphics"), "graphic", file.absoluteFilePath(),
                file.completeBaseName());
    for (const Preset& p : generators())
        add("generators", QT_TR_NOOP("Generators"), "generator", QLatin1String(p.type),
            tr(p.title));
    for (const bool sound : {false, true})
        for (const auto& info : lcomp::filter_catalog())
            if (info.audio == sound)
                add(sound ? "audio-effects" : "video-effects",
                    sound ? QT_TR_NOOP("Audio Effects") : QT_TR_NOOP("Video Effects"), "effect",
                    QString::fromStdString(info.type), QString::fromStdString(info.name));
    return out;
}

bool Edit::addFromLibrary(const QString& kind, const QString& type, const QString& trackId,
                          int frame) {
    const ldoc::Timeline* t = current();
    if (!t) {
        emit notice(tr("Open a timeline first."));
        return false;
    }
    const Id track_id = from_qt(trackId);
    const ldoc::Track* track = t->track(track_id);
    if (track && track->locked) {
        emit notice(tr("Track '%1' is locked.").arg(QString::fromStdString(track->name)));
        return false;
    }

    if (kind == QLatin1String("transition") || kind == QLatin1String("audio-transition")) {
        if (track && frame >= 0) {
            // The cut nearest where it was let go, within half a second of it.
            Frame best = -1;
            for (const ldoc::Clip& c : track->clips)
                for (const Frame at : {c.start, c.end()})
                    if (std::abs(at - frame) <= std::max<Frame>(Frame(fps()), 12) &&
                        (best < 0 || std::abs(at - frame) < std::abs(best - frame)))
                        best = at;
            if (best < 0) {
                emit notice(tr("Drop a transition on a cut."));
                return false;
            }
            setEdges(edgesAt(*track, best, true, true));
        }
        addTransition(type, kind == QLatin1String("audio-transition") ? QStringLiteral("audio")
                                                                      : QStringLiteral("video"));
        return true;
    }

    if (kind == QLatin1String("effect")) {
        if (track && frame >= 0) {
            const ldoc::Clip* under = track->clip_at(frame);
            if (!under) {
                emit notice(tr("Drop an effect on a clip."));
                return false;
            }
            setSelection({under->id});
        }
        if (selection_.empty())
            if (const ldoc::Clip* c = inspectedClip(TrackKind::Video))
                setSelection({c->id});
        const auto* info = lcomp::filter_info(type.toStdString());
        if (!info || selection_.empty()) {
            emit notice(tr("Select the clip to put that on."));
            return false;
        }
        std::vector<Id> clips;
        for (const Id& id : withLinked(selection_))
            if (isAudioClip(id) == info->audio)
                clips.push_back(id);
        if (clips.empty()) {
            emit notice(info->audio ? tr("That is for sound: drop it on an audio clip.")
                                    : tr("That is for pictures: drop it on a video clip."));
            return false;
        }
        editClips("Add " + info->name, clips, [&](ldoc::Clip& c) {
            ldoc::Effect added;
            added.id = Id::generate();
            added.type = info->type;
            added.name = info->name;
            c.effects.push_back(std::move(added));
        });
        return true;
    }

    // Something with a picture of its own.
    ldoc::Clip clip;
    if (kind == QLatin1String("graphic")) {
        clip = clipOf(type, 0, 0, 0);
        const auto text = lc::read_file(type.toStdString());
        const auto loaded = text ? ldoc::graphic_from_json(*text)
                                 : decltype(ldoc::graphic_from_json(*text)){
                                       std::unexpected(text.error())};
        if (!loaded) {
            emit notice(tr("That graphic could not be read."));
            return false;
        }
        clip.duration = std::max<Frame>(
            1, std::llround(double(loaded->document.duration) /
                            std::max(1.0, loaded->document.fps.hz()) * fps()));
    } else {
        const Preset* from =
            preset(kind == QLatin1String("title") ? titles() : generators(), type);
        if (!from)
            return false;
        clip.id = Id::generate();
        clip.generator = from->generator;
        clip.settings = from->settings;
        clip.name = from->title;
        clip.duration = std::max<Frame>(1, std::llround(preference("stillSeconds").toDouble() * fps()));
    }
    const Id id = clip.id;
    const bool made = apply("Add " + clip.name, [&](ldoc::Timeline& n) -> ldoc::Edited {
        if (track && track->kind == TrackKind::Audio)
            return std::unexpected("that has a picture and no sound: drop it on a video track");
        clip.start = frame >= 0 ? frame : n.playhead;
        const Id on = track ? track_id
                            : ldoc::track_on_top(n, clip.start, clip.start + clip.duration);
        return ldoc::overwrite(n, {{on, clip}});
    });
    if (made)
        setSelection({id});
    return made;
}

} // namespace munkicast::ui
