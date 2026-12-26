// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ldoc/subdocument.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <set>

namespace ldoc {

std::string_view to_string(TrackKind k) {
    switch (k) {
    case TrackKind::Video:
        return "video";
    case TrackKind::Audio:
        return "audio";
    }
    return "video";
}

std::optional<TrackKind> track_kind_from_string(std::string_view s) {
    if (s == "video")
        return TrackKind::Video;
    if (s == "audio")
        return TrackKind::Audio;
    return std::nullopt;
}

namespace {
constexpr std::pair<TransitionKind, std::string_view> kTransitions[] = {
    {TransitionKind::Cut, "cut"},
    {TransitionKind::CrossDissolve, "cross-dissolve"},
    {TransitionKind::DipToBlack, "dip-to-black"},
    {TransitionKind::DipToWhite, "dip-to-white"},
    {TransitionKind::Push, "push"},
    {TransitionKind::Slide, "slide"},
    {TransitionKind::Zoom, "zoom"},
    {TransitionKind::WipeRight, "wipe-right"},
    {TransitionKind::WipeLeft, "wipe-left"},
    {TransitionKind::WipeDown, "wipe-down"},
    {TransitionKind::WipeUp, "wipe-up"},
    {TransitionKind::Iris, "iris"},
    {TransitionKind::ClockWipe, "clock-wipe"},
};
} // namespace

std::string_view to_string(TransitionKind k) {
    const auto it = std::ranges::find(kTransitions, k, [](const auto& p) { return p.first; });
    return it == std::end(kTransitions) ? "cut" : it->second;
}

std::optional<TransitionKind> transition_kind_from_string(std::string_view s) {
    const auto it = std::ranges::find(kTransitions, s, [](const auto& p) { return p.second; });
    return it == std::end(kTransitions) ? std::nullopt : std::optional{it->first};
}

const std::vector<TransitionKind>& transition_kinds() {
    static const std::vector<TransitionKind> all = [] {
        std::vector<TransitionKind> out;
        for (const auto& [kind, name] : kTransitions)
            out.push_back(kind);
        return out;
    }();
    return all;
}

std::string_view to_string(AutomationMode m) {
    switch (m) {
    case AutomationMode::Off:
        return "off";
    case AutomationMode::Read:
        return "read";
    case AutomationMode::Touch:
        return "touch";
    case AutomationMode::Latch:
        return "latch";
    case AutomationMode::Write:
        return "write";
    }
    return "read";
}

std::optional<AutomationMode> automation_mode_from_string(std::string_view s) {
    if (s == "off")
        return AutomationMode::Off;
    if (s == "read")
        return AutomationMode::Read;
    if (s == "touch")
        return AutomationMode::Touch;
    if (s == "latch")
        return AutomationMode::Latch;
    if (s == "write")
        return AutomationMode::Write;
    return std::nullopt;
}

std::string_view to_string(TransitionAlign a) {
    switch (a) {
    case TransitionAlign::Centre:
        return "centre";
    case TransitionAlign::Start:
        return "start";
    case TransitionAlign::End:
        return "end";
    }
    return "centre";
}

std::optional<TransitionAlign> transition_align_from_string(std::string_view s) {
    if (s == "centre")
        return TransitionAlign::Centre;
    if (s == "start")
        return TransitionAlign::Start;
    if (s == "end")
        return TransitionAlign::End;
    return std::nullopt;
}

std::string_view to_string(LayerKind k) {
    switch (k) {
    case LayerKind::Rect:
        return "rect";
    case LayerKind::Text:
        return "text";
    case LayerKind::Image:
        return "image";
    case LayerKind::Ellipse:
        return "ellipse";
    case LayerKind::Composition:
        return "composition";
    }
    return "rect";
}

std::optional<LayerKind> layer_kind_from_string(std::string_view s) {
    if (s == "rect")
        return LayerKind::Rect;
    if (s == "text")
        return LayerKind::Text;
    if (s == "image")
        return LayerKind::Image;
    if (s == "ellipse")
        return LayerKind::Ellipse;
    if (s == "composition")
        return LayerKind::Composition;
    return std::nullopt;
}

namespace {
constexpr std::pair<Ease::Curve, std::string_view> kEases[] = {
    {Ease::Linear, "linear"}, {Ease::Smooth, "smooth"}, {Ease::In, "in"},
    {Ease::Out, "out"},       {Ease::Hold, "hold"},     {Ease::Back, "back"},
};
} // namespace

std::string_view to_string(Ease e) {
    const auto it = std::ranges::find(kEases, e.curve, [](const auto& p) { return p.first; });
    return it == std::end(kEases) ? "smooth" : it->second;
}

std::optional<Ease> ease_from_string(std::string_view s) {
    const auto it = std::ranges::find(kEases, s, [](const auto& p) { return p.second; });
    return it == std::end(kEases) ? std::nullopt : std::optional<Ease>{it->first};
}

// Must match `shape` in graphics-runtime.js, which draws what the handles are placed over.
double Ease::shape(double t) const {
    switch (curve) {
    case Linear:
        return t;
    case Smooth:
        return t * t * (3.0 - 2.0 * t);
    case In:
        return t * t * t;
    case Out:
        return 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
    case Hold:
        return 0.0;
    case Back: {
        const double u = t - 1.0;
        return 1.0 + 2.70158 * u * u * u + 1.70158 * u * u;
    }
    }
    return t;
}

// ---- Clip ------------------------------------------------------------------------------------

const std::vector<ClipParam>& clip_params() {
    // Positions are pixels of the timeline's own frame, from its middle; crops are pixels of it
    // too. Ratios are 1 for "as it is". The limits are what the inspector's sliders cover.
    static const std::vector<ClipParam> all = {
        {"zoom_x", 1.0, 0.0, 10.0},      {"zoom_y", 1.0, 0.0, 10.0},
        {"pos_x", 0.0, -8192.0, 8192.0}, {"pos_y", 0.0, -8192.0, 8192.0},
        {"rotation", 0.0, -3600.0, 3600.0},
        {"anchor_x", 0.0, -8192.0, 8192.0}, {"anchor_y", 0.0, -8192.0, 8192.0},
        {"opacity", 100.0, 0.0, 100.0},
        {"crop_left", 0.0, 0.0, 8192.0}, {"crop_right", 0.0, 0.0, 8192.0},
        {"crop_top", 0.0, 0.0, 8192.0},  {"crop_bottom", 0.0, 0.0, 8192.0},
        {"crop_soft", 0.0, 0.0, 500.0},
        {"volume", 0.0, -100.0, 30.0},   {"pan", 0.0, -100.0, 100.0},
    };
    return all;
}

const ClipParam* clip_param(std::string_view name) {
    const auto it = std::ranges::find(clip_params(), name, &ClipParam::name);
    return it == clip_params().end() ? nullptr : &*it;
}

std::string_view param_title(std::string_view name) {
    if (name.starts_with("zoom"))
        return "zoom";
    if (name.starts_with("pos"))
        return "position";
    if (name.starts_with("anchor"))
        return "anchor point";
    if (name.starts_with("crop"))
        return "cropping";
    return name;
}

bool Clip::bypassed(std::string_view group) const {
    const auto it = settings.find("bypass_" + std::string{group});
    const bool* on = it == settings.end() ? nullptr : std::get_if<bool>(&it->second);
    return on && *on;
}

double Clip::param(std::string_view which, Frame at) const {
    if (!settings.empty()) {
        const std::string_view group = which == "opacity"          ? "composite"
                                       : which.starts_with("crop") ? "crop"
                                       : which == "volume" || which == "pan" ? "audio"
                                                                             : "transform";
        if (bypassed(group)) {
            const ClipParam* info = clip_param(which);
            return info ? info->standard : 0.0;
        }
    }
    return param_set(which, at);
}

double Clip::param_set(std::string_view which, Frame at) const {
    if (const auto it = params.find(which); it != params.end())
        return it->second.value_at(at - start);
    const ClipParam* info = clip_param(which);
    return info ? info->standard : 0.0;
}

double Clip::media_at(Frame at) const {
    double position = static_cast<double>(source_in) + source_sub;
    const Frame into = at - start;
    // Each stretch of the clip runs at one speed; the position is the sum of what each covered.
    Frame from = 0;
    double pace = speed;
    for (const SpeedPoint& point : ramp) {
        if (point.at >= into)
            break;
        position += static_cast<double>(point.at - from) * pace;
        from = point.at;
        pace = point.speed;
    }
    return position + static_cast<double>(into - from) * pace;
}

Frame Clip::source_at(Frame at) const {
    // A hair is added before rounding down: 0.1 ten times over is a shade under 1.
    return static_cast<Frame>(std::floor(media_at(at) + 1e-6));
}

// ---- Track -----------------------------------------------------------------------------------

const Clip* Track::clip(const Id& wanted) const {
    const auto it = std::ranges::find(clips, wanted, &Clip::id);
    return it == clips.end() ? nullptr : &*it;
}

Clip* Track::clip(const Id& wanted) {
    const auto it = std::ranges::find(clips, wanted, &Clip::id);
    return it == clips.end() ? nullptr : &*it;
}

const Clip* Track::clip_at(Frame at) const {
    // Clips are sorted and do not overlap, so the first one starting after `at` bounds the
    // search: the only candidate is the one before it.
    const auto it = std::ranges::upper_bound(clips, at, {}, &Clip::start);
    if (it == clips.begin())
        return nullptr;
    const Clip& candidate = *std::prev(it);
    return candidate.covers(at) ? &candidate : nullptr;
}

// ---- Timeline --------------------------------------------------------------------------------

const Track* Timeline::track(const Id& wanted) const {
    const auto it = std::ranges::find(tracks, wanted, &Track::id);
    return it == tracks.end() ? nullptr : &*it;
}

Track* Timeline::track(const Id& wanted) {
    const auto it = std::ranges::find(tracks, wanted, &Track::id);
    return it == tracks.end() ? nullptr : &*it;
}

Frame Timeline::duration() const {
    Frame longest = 0;
    for (const Track& t : tracks) {
        // Clips are sorted by start and do not overlap, so the last one ends last.
        if (!t.clips.empty())
            longest = std::max(longest, t.clips.back().end());
    }
    return longest;
}

bool Timeline::any_solo() const {
    return std::ranges::any_of(tracks, [](const Track& t) {
        return t.kind == TrackKind::Audio && t.solo;
    });
}

bool Timeline::audible(const Track& track) const {
    if (track.muted)
        return false;
    // Solo is exclusive: while anything is soloed, everything else is silent. That is what
    // makes it useful for checking one element against the picture.
    return !any_solo() || track.solo;
}

std::optional<std::string> Timeline::validate() const {
    if (!fps.valid())
        return std::format("timeline '{}' has an invalid frame rate ({}/{})", name, fps.num,
                           fps.den);
    if (width <= 0 || height <= 0)
        return std::format("timeline '{}' has an invalid size ({}x{})", name, width, height);
    if (playhead < 0)
        return std::format("timeline '{}' has a negative playhead", name);
    if (in_point && out_point && *in_point >= *out_point)
        return std::format("timeline '{}' has an in point at or after its out point", name);

    std::set<Id> track_ids;
    std::set<Id> clip_ids;
    for (const Track& t : tracks) {
        if (!track_ids.insert(t.id).second)
            return std::format("timeline '{}' has two tracks with the same id", name);

        Frame previous_end = 0;
        bool first = true;
        for (const Clip& c : t.clips) {
            if (!clip_ids.insert(c.id).second)
                return std::format("timeline '{}' has two clips with the same id", name);
            if (c.duration <= 0)
                return std::format("clip '{}' on track '{}' has no length", c.name, t.name);
            if (c.start < 0)
                return std::format("clip '{}' on track '{}' starts before zero", c.name, t.name);
            if (c.source_in < 0)
                return std::format("clip '{}' on track '{}' starts before its media", c.name,
                                   t.name);
            if (c.transition.duration < 0)
                return std::format("clip '{}' has a transition of negative length", c.name);
            // A transition is centred on the cut, so it reaches half its length into the clip
            // on each side. One longer than the clip it opens has nothing to dissolve from.
            if (c.transition.real() && c.transition.duration > c.duration)
                return std::format("the transition into '{}' is longer than the clip", c.name);
            // Order and overlap in one test: a clip starting before the previous one ended is
            // either out of order or on top of it, and neither has a defined picture.
            if (!first && c.start < previous_end)
                return std::format("clips '{}' and later overlap or are out of order on track "
                                   "'{}'",
                                   c.name, t.name);
            if (c.fade_in < 0 || c.fade_out < 0)
                return std::format("clip '{}' has a fade of negative length", c.name);
            if (!std::isfinite(c.speed) || !std::isfinite(c.source_sub) || c.source_sub < 0.0 ||
                c.source_sub >= 1.0)
                return std::format("clip '{}' has a speed that is not a number", c.name);
            Frame last = 0;
            for (const SpeedPoint& p : c.ramp) {
                if (p.at <= last || !std::isfinite(p.speed))
                    return std::format("clip '{}' has speed changes out of order", c.name);
                last = p.at;
            }
            for (const auto& [key, channel] : c.params) {
                if (!clip_param(key))
                    return std::format("clip '{}' has an unknown setting '{}'", c.name, key);
                if (!std::isfinite(channel.constant) ||
                    std::ranges::any_of(channel.keys,
                                        [](const Keyframe& k) { return !std::isfinite(k.value); }) ||
                    std::ranges::adjacent_find(channel.keys, std::ranges::greater_equal{},
                                               &Keyframe::at) != channel.keys.end())
                    return std::format("clip '{}' has '{}' keyframes out of order", c.name, key);
            }
            previous_end = c.end();
            first = false;
        }
    }

    std::set<Id> marker_ids;
    for (const Marker& m : markers) {
        if (!marker_ids.insert(m.id).second)
            return std::format("timeline '{}' has two markers with the same id", name);
        if (m.at < 0)
            return std::format("marker '{}' is before zero", m.name);
    }
    return std::nullopt;
}

// ---- Channel ---------------------------------------------------------------------------------

double Channel::value_at(Frame at) const {
    if (keys.empty())
        return constant;
    if (at <= keys.front().at)
        return keys.front().value;
    if (at >= keys.back().at)
        return keys.back().value;

    const auto next = std::ranges::upper_bound(keys, at, {}, &Keyframe::at);
    const Keyframe& b = *next;
    const Keyframe& a = *std::prev(next);
    const Frame span = b.at - a.at;
    if (span <= 0)
        return b.value;

    // Ease belongs to the segment it opens, so a designer sets it on the key they are leaving.
    const double t = a.ease.shape(static_cast<double>(at - a.at) / static_cast<double>(span));
    return a.value + (b.value - a.value) * t;
}

// ---- Graphic ---------------------------------------------------------------------------------

const Layer* Graphic::layer(const Id& wanted) const {
    const auto it = std::ranges::find(layers, wanted, &Layer::id);
    return it == layers.end() ? nullptr : &*it;
}

Layer* Graphic::layer(const Id& wanted) {
    const auto it = std::ranges::find(layers, wanted, &Layer::id);
    return it == layers.end() ? nullptr : &*it;
}

std::vector<std::string> Graphic::data_fields() const {
    std::set<std::string> unique;
    for (const GraphicField& f : fields)
        unique.insert(f.key);
    for (const Layer& l : layers) {
        if (!l.data_field.empty())
            unique.insert(l.data_field);
    }
    return {unique.begin(), unique.end()};
}

std::optional<std::string> Graphic::validate() const {
    if (!fps.valid())
        return std::format("graphic '{}' has an invalid frame rate ({}/{})", name, fps.num,
                           fps.den);
    if (width <= 0 || height <= 0)
        return std::format("graphic '{}' has an invalid size ({}x{})", name, width, height);
    if (duration <= 0)
        return std::format("graphic '{}' has no duration", name);
    if (playhead < 0)
        return std::format("graphic '{}' has a negative playhead", name);
    if (stop && (*stop < 0 || *stop > duration))
        return std::format("graphic '{}' stops outside its own length", name);
    if (loop && (*loop < 0 || *loop >= stop.value_or(duration)))
        return std::format("graphic '{}' loops from after the frame it holds on", name);
    std::set<std::string> keys;
    for (const GraphicField& f : fields) {
        if (f.key.empty())
            return std::format("graphic '{}' has a field with no name", name);
        if (!keys.insert(f.key).second)
            return std::format("graphic '{}' has two fields called '{}'", name, f.key);
    }

    std::set<Id> ids;
    for (const Layer& l : layers) {
        if (!ids.insert(l.id).second)
            return std::format("graphic '{}' has two layers with the same id", name);
        if (l.kind == LayerKind::Image && l.source.empty())
            return std::format("image layer '{}' names no picture", l.name);
        if (l.kind == LayerKind::Composition && l.source.empty())
            return std::format("layer '{}' names no graphic to play", l.name);
        if (l.in < 0 || (l.out && *l.out <= l.in))
            return std::format("layer '{}' ends before it begins", l.name);
        if (l.mask == l.id && !l.mask.is_nil())
            return std::format("layer '{}' is masked by itself", l.name);

        const std::pair<const Channel*, const char*> channels[] = {
            {&l.x, "x"},   {&l.y, "y"},
            {&l.width, "width"}, {&l.height, "height"},
            {&l.rotation, "rotation"}, {&l.opacity, "opacity"},
        };
        for (const auto& [channel, what] : channels) {
            Frame previous = 0;
            bool first = true;
            for (const Keyframe& k : channel->keys) {
                if (k.at < 0)
                    return std::format("a {} keyframe on layer '{}' is before zero", what,
                                       l.name);
                if (!first && k.at <= previous)
                    return std::format("the {} keyframes on layer '{}' are out of order or "
                                       "doubled",
                                       what, l.name);
                if (!std::isfinite(k.value))
                    return std::format("a {} keyframe on layer '{}' is not a number", what,
                                       l.name);
                previous = k.at;
                first = false;
            }
            if (!std::isfinite(channel->constant))
                return std::format("the {} of layer '{}' is not a number", what, l.name);
        }
    }
    return std::nullopt;
}

} // namespace ldoc
