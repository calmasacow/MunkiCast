// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ldoc/node.hpp"
#include "ldoc/types.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

/// Timelines and graphics: the project's *sub-documents*.
///
/// A scene belongs to the show. A timeline and a graphic are things an operator opens, works in
/// for a while, and closes -- more like files than like parts of the live document. That
/// difference is why they are modelled apart from `Project` rather than as more vectors inside
/// it, and it is what makes their undo isolation (see `ldoc::Workbench`) truthful rather than a
/// filter over one shared stack.
///
/// Each lives in its own file so that it can be copied into another project: `.mtime` for a
/// timeline, `.manim` for a graphic. The project file carries only a manifest of which ones
/// exist, exactly as it does for scenes, so a sub-document that will not parse costs that one
/// document and nothing else.
namespace ldoc {

// ---- timelines -------------------------------------------------------------------------------

/// A position on a timeline, in frames at the timeline's own rate.
///
/// Frames rather than seconds, because every edit an operator makes is to a frame boundary and
/// a timeline stored in floating-point seconds accumulates error until a cut that was flush
/// shows one black frame. Converting to seconds is `frames / rate`, done at the edges.
using Frame = std::int64_t;

enum class TrackKind : std::uint8_t {
    Video,
    Audio,
};

[[nodiscard]] std::string_view to_string(TrackKind k);
[[nodiscard]] std::optional<TrackKind> track_kind_from_string(std::string_view s);

/// How one clip becomes the next at a cut.
///
/// Held on the clip whose *head* it is, rather than as an object between two clips. A
/// transition is a property of an edit point, and an edit point is where a clip begins; keeping
/// it here means trimming, moving or deleting a clip carries or discards its transition without
/// a second structure having to be kept in step.
enum class TransitionKind : std::uint8_t {
    /// A hard cut: the absence of a transition, stored so a clip can say so explicitly.
    Cut,
    CrossDissolve,
    DipToBlack,
    /// The incoming clip pushes the outgoing one off.
    Push,
    /// The incoming clip slides over the outgoing one, which stays where it is.
    Slide,
    DipToWhite,
    /// Straight edges travelling across, named for where they are heading.
    WipeRight,
    WipeLeft,
    WipeDown,
    WipeUp,
    /// A circle opening from the middle.
    Iris,
    /// Sweeps round like a clock's hand.
    ClockWipe,
    /// The outgoing clip grows and fades as the incoming one arrives.
    Zoom,
};
/// Every kind, in the order the library lists them.
[[nodiscard]] const std::vector<TransitionKind>& transition_kinds();

[[nodiscard]] std::string_view to_string(TransitionKind k);
[[nodiscard]] std::optional<TransitionKind> transition_kind_from_string(std::string_view s);

/// Where a transition sits relative to the cut it covers.
///
/// Every NLE offers these three, under these names, because they answer a real question: a
/// dissolve centred on a cut eats media from both clips, which is wrong when only one of them
/// has frames to spare beyond the edit.
enum class TransitionAlign : std::uint8_t {
    /// Half before the cut, half after. The default, and what "a dissolve" usually means.
    Centre,
    /// Begins at the cut and runs into the incoming clip.
    Start,
    /// Ends at the cut, running back through the outgoing clip.
    End,
};

[[nodiscard]] std::string_view to_string(TransitionAlign a);
[[nodiscard]] std::optional<TransitionAlign> transition_align_from_string(std::string_view s);

struct Transition {
    TransitionKind kind = TransitionKind::Cut;
    /// How long it runs, in timeline frames. Zero is a hard cut.
    Frame duration = 0;
    TransitionAlign align = TransitionAlign::Centre;

    [[nodiscard]] bool real() const { return kind != TransitionKind::Cut && duration > 0; }

    /// How far the transition reaches back before the cut, in frames.
    ///
    /// The drawing and any future render both need this, and deriving it in each place is how
    /// the two end up disagreeing about where a dissolve starts.
    [[nodiscard]] Frame lead() const {
        switch (align) {
        case TransitionAlign::Centre: return duration / 2;
        case TransitionAlign::Start:  return 0;
        case TransitionAlign::End:    return duration;
        }
        return duration / 2;
    }

    /// How far it reaches forward past the cut.
    [[nodiscard]] Frame trail() const { return duration - lead(); }

    friend bool operator==(const Transition&, const Transition&) = default;
};

/// How a value travels from one keyframe to the next. Named curves rather than Bézier handles:
/// they cover the overwhelming majority of broadcast motion and every renderer of a graphic can
/// implement them exactly.
///
/// A class around the enum only so that `true` and `false` still mean what they meant when this
/// was a flag -- in code, and in files already written.
struct Ease {
    enum Curve : std::uint8_t {
        Linear,
        /// Slow at both ends. What `true` has always meant.
        Smooth,
        In,
        Out,
        /// Stays, then jumps at the next key.
        Hold,
        /// Overshoots the next key and settles back.
        Back,
    };
    Curve curve = Smooth;

    constexpr Ease() = default;
    constexpr Ease(bool on) : curve(on ? Smooth : Linear) {}
    constexpr Ease(Curve c) : curve(c) {}

    /// Where 0..1 of the way through the segment is, on this curve.
    [[nodiscard]] double shape(double t) const;

    friend bool operator==(const Ease&, const Ease&) = default;
};

[[nodiscard]] std::string_view to_string(Ease e);
[[nodiscard]] std::optional<Ease> ease_from_string(std::string_view s);

/// A property value at a point in time, in the graphic's own frames.
struct Keyframe {
    Frame at = 0;
    double value = 0.0;
    /// Belongs to the segment this key opens.
    Ease ease = true;

    friend bool operator==(const Keyframe&, const Keyframe&) = default;
};

/// One animatable property: a constant, or a curve through keyframes.
struct Channel {
    /// Used when there are no keyframes, and as the value a new keyframe takes.
    double constant = 0.0;
    /// Sorted by `at`, never two at one frame.
    std::vector<Keyframe> keys;

    /// The value at `at`: the constant when there are no keys, the nearest end when outside
    /// the key range, and the interpolation between the surrounding pair otherwise.
    [[nodiscard]] double value_at(Frame at) const;
    [[nodiscard]] bool animated() const { return !keys.empty(); }

    friend bool operator==(const Channel&, const Channel&) = default;
};

/// A named point, for notes and for navigation: on the timeline, or on one clip.
struct Marker {
    Id id;
    /// On a timeline, a timeline frame. On a clip, frames from the clip's own start, so the
    /// marker stays on its picture when the clip is moved.
    Frame at = 0;
    std::string name;
    /// Packed 0xRRGGBB. Markers are scanned visually, so the colour is the index.
    std::uint32_t color = 0xFFCC00;
    std::string note{};
    /// A marker over a stretch rather than on a point. Zero is a point.
    Frame duration = 0;

    friend bool operator==(const Marker&, const Marker&) = default;
};

/// From `at` frames into a clip, it runs at `speed`. A clip with several is a speed ramp.
struct SpeedPoint {
    Frame at = 0;
    double speed = 1.0;

    friend bool operator==(const SpeedPoint&, const SpeedPoint&) = default;
};

/// The inspector's settings and what each is when nothing has been set.
struct ClipParam {
    std::string_view name;
    double standard = 0.0;
    double minimum = 0.0;
    double maximum = 0.0;
};
/// Every name `Clip::params` may hold.
[[nodiscard]] const std::vector<ClipParam>& clip_params();
[[nodiscard]] const ClipParam* clip_param(std::string_view name);
/// What it is called in the undo list: "Zoom" for "zoom_x".
[[nodiscard]] std::string_view param_title(std::string_view name);

/// One clip on a track: a window onto a media file, placed at a point in time.
///
/// `source_in` is where the window opens in the *media*, `start` where it lands on the
/// *timeline*, and `duration` is shared by both. Trimming changes `source_in` and `duration`
/// together; sliding a clip changes only `start`. Keeping the two spaces separate is what makes
/// a ripple trim expressible as arithmetic rather than as a special case.
struct Clip {
    Id id;
    /// The media this shows, as a path.
    ///
    /// By path rather than by asset id, which is what every editor's project file does: an edit
    /// outlives the project it was cut in, and a timeline copied to another machine has to name
    /// its media in terms that machine can resolve. A file that is not there leaves the clip in
    /// place and offline, rather than deleting the operator's work for them.
    std::string source;
    /// Where this clip starts on the timeline.
    Frame start = 0;
    /// How long it runs. Always > 0 for a clip that exists; a zero-length clip is a removal.
    Frame duration = 0;
    /// The first frame of the media that is shown.
    Frame source_in = 0;
    /// Gain in dB for an audio clip, linear 0 for video. Separate from any effect, because
    /// level is the one thing adjusted constantly and it should never cost an effect slot.
    double gain_db = 0.0;
    /// Shown on the clip rather than derived from the asset, so a renamed asset does not
    /// silently relabel an edit that has been reviewed.
    std::string name;
    /// How this clip arrives. See `Transition`: it belongs to the head of the clip.
    Transition transition;
    /// Whether this clip carries effects, for the badge the timeline draws.
    ///
    /// The same `Effect` a source carries on the show side, deliberately: an effect that works
    /// on a live source works on a clip, and two catalogues would drift into offering
    /// different pictures of what this build can do.
    std::vector<Effect> effects;

    /// Clips sharing a link are selected, moved and trimmed together: a recording's picture and
    /// its sound. Nil when it stands alone.
    Id link{};
    /// A disabled clip keeps its place and contributes nothing, which is how a shot is tried
    /// with and without.
    bool enabled = true;
    /// Packed 0xRRGGBB, or zero for the colour its kind has.
    std::uint32_t color = 0;
    /// Flag colours, in the order they were put on.
    std::vector<std::uint32_t> flags{};
    std::vector<Marker> markers{};

    /// What the clip shows when it is not a media file: "text", "solid", "gradient", "bars",
    /// "adjustment", "graphic" (`source` is a .manim) or "timeline" (`source` is a .mtime, which
    /// is what a compound clip is). Empty is a media file.
    std::string generator{};
    /// The generator's own settings: a title's words, a solid's colour.
    ParamMap settings{};

    /// The inspector's values, by name. Only what differs from the default is here, and each may
    /// be a constant or a curve. Keys are counted from the clip's start. See `clip_param`.
    std::map<std::string, Channel, std::less<>> params{};
    BlendMode blend = BlendMode::Normal;
    bool flip_x = false;
    bool flip_y = false;
    /// Fades from and to nothing at the clip's own ends, in timeline frames.
    Frame fade_in = 0;
    Frame fade_out = 0;

    /// Media frames per timeline frame. Negative runs backwards, zero holds one frame; either
    /// way `source_in` is what the clip's *first* frame shows.
    double speed = 1.0;
    /// Changes of speed after the start, in order. Empty for a clip at one speed.
    std::vector<SpeedPoint> ramp{};
    /// The part of a media frame past `source_in`, which a head trimmed at a slow speed needs:
    /// without it a slowed shot cut in two would not join up again.
    double source_sub = 0.0;

    /// What a value is at a frame, as it takes effect: the standard one when its group is
    /// bypassed.
    [[nodiscard]] double param(std::string_view name, Frame at) const;
    /// The same as it is set, bypassed or not, which is what an inspector shows.
    [[nodiscard]] double param_set(std::string_view name, Frame at) const;
    /// Whether "composite", "transform", "crop" or "audio" settings are being done without.
    [[nodiscard]] bool bypassed(std::string_view group) const;
    /// The media position shown at timeline frame `at`, speed and ramp included.
    [[nodiscard]] double media_at(Frame at) const;
    [[nodiscard]] bool retimed() const { return speed != 1.0 || !ramp.empty(); }
    [[nodiscard]] bool is_media() const { return generator.empty(); }

    /// Whether anything is on this clip. What an editor reads off a timeline at a glance --
    /// "this shot has been worked on" -- without the panel having to count.
    [[nodiscard]] bool has_effects() const { return !effects.empty(); }

    [[nodiscard]] Frame end() const { return start + duration; }
    /// The media frame shown at timeline frame `at`, which is only meaningful inside the clip.
    [[nodiscard]] Frame source_at(Frame at) const;
    [[nodiscard]] bool covers(Frame at) const { return at >= start && at < end(); }

    friend bool operator==(const Clip&, const Clip&) = default;
};

/// A lane of clips, in start order and never overlapping.
///
/// The non-overlap rule is the track's whole job: two clips on one track at one time have no
/// defined answer for what is on screen, so the edit operations maintain the invariant instead
/// of the renderer guessing. Layering is what more tracks are for.
/// How a track's fader behaves during playback, as every mixer's automation menu offers it.
enum class AutomationMode : std::uint8_t {
    /// Ignore the automation lanes; the static values are the mix.
    Off,
    /// Play the lanes back. The default, and the only one that changes anything today.
    Read,
    /// Write while a control is held, then fall back to reading.
    Touch,
    /// Write from the first move until playback stops.
    Latch,
    /// Write continuously.
    Write,
};

[[nodiscard]] std::string_view to_string(AutomationMode m);
[[nodiscard]] std::optional<AutomationMode> automation_mode_from_string(std::string_view s);

struct Track {
    Id id;
    std::string name;
    TrackKind kind = TrackKind::Video;
    /// Hidden tracks still exist and still edit; they contribute nothing to the picture.
    bool enabled = true;
    /// A locked track refuses every edit, which is what stops a finished layer being nudged.
    bool locked = false;
    /// Silenced. Separate from `enabled`, which is the picture: an audio track can be muted
    /// while still being edited, and a video track hidden while its audio plays.
    bool muted = false;
    /// Soloed. While any track is soloed, the tracks that are not are silent -- the state is
    /// per track so that several can be soloed together, which is how a mix is checked.
    bool solo = false;
    /// Track gain in dB, applied over each clip's own.
    double gain_db = 0.0;
    /// Where the track sits between the speakers: -1 hard left, 0 centre, +1 hard right.
    double pan = 0.0;
    /// Whether an insert from the Source viewer lands here.
    ///
    /// The source patch, as every NLE calls it. Several tracks of the same kind can be
    /// patched; the first patched one of each kind takes the clip.
    bool patched = true;
    /// Armed to record. Nothing records onto a timeline yet, but the state is the document's:
    /// which tracks were armed is part of how a session was set up.
    bool armed = false;
    /// Whether the track's armed to record automation, and how it reads it back.
    ///
    /// Only Off and Read mean anything while there is no audio engine to write with, but the
    /// field is the document's, not the engine's -- a mix opened on another machine has to
    /// carry which tracks were being automated.
    AutomationMode automation = AutomationMode::Read;
    /// Whether edits that reach across tracks -- a cut, a ripple, a paste -- include this one.
    bool auto_select = true;
    /// Packed 0xRRGGBB for the header and the clips on it, or zero for the kind's own.
    std::uint32_t color = 0;
    /// How tall the lane is drawn, in pixels. Zero is the standard height.
    std::int32_t height = 0;
    /// Clips, sorted by `start`. `Timeline::validate` enforces both the order and the gaps.
    std::vector<Clip> clips;

    [[nodiscard]] const Clip* clip(const Id& wanted) const;
    [[nodiscard]] Clip* clip(const Id& wanted);
    /// The clip covering `at`, or nothing when the track is empty there.
    [[nodiscard]] const Clip* clip_at(Frame at) const;

    friend bool operator==(const Track&, const Track&) = default;
};

/// An edit: tracks of clips over a shared time base.
struct Timeline {
    Id id;
    std::string name;
    /// The rate every `Frame` in this document is counted in. A timeline does not inherit the
    /// canvas rate: an edit of 24p footage keeps its own cadence whatever it is played out at.
    Fps fps{30, 1};
    std::int32_t width = 1920;
    std::int32_t height = 1080;
    /// Video tracks render bottom-first, so the last one in this vector is the topmost layer --
    /// the same order the timeline panel draws them in, read upwards.
    std::vector<Track> tracks;
    std::vector<Marker> markers;
    /// Where the playhead was left. Saved because reopening an edit where you left it is the
    /// difference between resuming work and finding your place again.
    Frame playhead = 0;
    /// The review range, when one is set. Both ends are in timeline frames, `in` inclusive and
    /// `out` exclusive, which is the convention every edit operation here uses.
    std::optional<Frame> in_point;
    std::optional<Frame> out_point;
    /// The mix's output level in dB, over every track's own gain.
    double master_gain_db = 0.0;
    /// What the first frame is called. Only a label: every `Frame` here still counts from zero.
    Frame first_timecode = 0;

    /// Whether any track is soloed, which is what makes the others silent.
    [[nodiscard]] bool any_solo() const;
    /// Whether this track is heard, accounting for mute and for anything soloed.
    [[nodiscard]] bool audible(const Track& track) const;

    [[nodiscard]] const Track* track(const Id& wanted) const;
    [[nodiscard]] Track* track(const Id& wanted);
    /// The last frame any clip reaches. Zero for an empty timeline.
    [[nodiscard]] Frame duration() const;

    /// Structurally wrong: a bad rate or size, clips out of order, clips that overlap on one
    /// track, a non-positive duration, a negative start, or duplicate ids.
    [[nodiscard]] std::optional<std::string> validate() const;

    friend bool operator==(const Timeline&, const Timeline&) = default;
};

// ---- graphics --------------------------------------------------------------------------------

/// What a graphic layer draws.
enum class LayerKind : std::uint8_t {
    /// A rectangle of colour.
    Rect,
    /// A line of text, which is what most broadcast templates are made of.
    Text,
    /// A still, by path.
    Image,
    /// An ellipse of colour, filling its box.
    Ellipse,
    /// Another graphic of the same project, playing inside this one. `source` is its id.
    Composition,
};

[[nodiscard]] std::string_view to_string(LayerKind k);
[[nodiscard]] std::optional<LayerKind> layer_kind_from_string(std::string_view s);

/// How a layer is dressed: everything about its appearance that does not move.
///
/// Apart from `Layer` so that a plain box or line of text -- most layers -- writes none of it.
struct Look {
    bool gradient = false;
    std::uint32_t color2 = 0x000000;
    /// Degrees, as CSS counts them: 0 is upwards, 90 to the right.
    double gradient_angle = 90.0;

    double radius = 0.0;
    double border = 0.0;
    std::uint32_t border_color = 0xFFFFFF;

    double shadow_opacity = 0.0;
    std::uint32_t shadow_color = 0x000000;
    double shadow_x = 0.0;
    double shadow_y = 6.0;
    double shadow_blur = 12.0;
    double blur = 0.0;

    /// Empty is the system's sans-serif.
    std::string font;
    std::int32_t weight = 400;
    bool italic = false;
    /// "left", "center" or "right".
    std::string align = "left";
    double letter_spacing = 0.0;
    double line_height = 1.0;
    bool wrap = false;
    /// Shrink a line too long for its box, which is what a long name in a lower third needs.
    bool fit = false;

    /// "contain", "cover" or "fill".
    std::string image_fit = "contain";

    friend bool operator==(const Look&, const Look&) = default;
};

/// An element of a graphic, animated over time.
struct Layer {
    Id id;
    std::string name;
    LayerKind kind = LayerKind::Rect;
    bool visible = true;
    bool locked = false;

    /// Geometry, each animatable. In graphic pixels, origin top-left.
    Channel x;
    Channel y;
    Channel width;
    Channel height;
    Channel rotation;
    /// 0..1. The channel every lower third animates.
    Channel opacity;

    /// Packed 0xRRGGBB fill, for Rect and Text.
    std::uint32_t color = 0xFFFFFF;
    /// Text content, and the field name that overrides it at play-out.
    std::string text;
    /// When set, the value is supplied at play-out from the show's data rather than from this
    /// file. The authored `text` is then the preview placeholder -- which is what makes a
    /// template a template rather than a one-off.
    std::string data_field;
    double font_size = 48.0;
    /// The still this layer draws, for `LayerKind::Image`. A path, for the same reason a
    /// clip's source is one: a graphic is copied between projects. For
    /// `LayerKind::Composition`, the id of the graphic it plays.
    std::string source;

    /// The frames it is on screen for: from `in` up to, not including, `out`. No `out` is the
    /// end of the graphic.
    Frame in = 0;
    std::optional<Frame> out;
    Look look;
    /// Shown only where this other layer's shape is. Nil for no mask.
    Id mask;

    friend bool operator==(const Layer&, const Layer&) = default;
};

/// A value the show fills in.
struct GraphicField {
    /// What scripts, layers and playout systems call it.
    std::string key;
    /// What the operator reads. Empty shows the key.
    std::string label;
    /// "text", "number", "color", "image", "bool" or "choice".
    std::string type = "text";
    /// Used until the show supplies one.
    std::string value;
    std::vector<std::string> options;

    friend bool operator==(const GraphicField&, const GraphicField&) = default;
};

/// A font file a graphic carries, so that it draws the same on a machine without it.
struct GraphicFont {
    std::string family;
    std::string file;

    friend bool operator==(const GraphicFont&, const GraphicFont&) = default;
};

/// A motion graphic: layers animated over a fixed duration, played out as an HTML5 overlay.
struct Graphic {
    Id id;
    std::string name;
    Fps fps{30, 1};
    std::int32_t width = 1920;
    std::int32_t height = 1080;
    /// How long the whole graphic runs. A template's in and out animations live inside this.
    Frame duration = 150;
    /// Where Play holds until Stop is pressed; what follows is the way out. Without one the
    /// graphic plays to its end and stays there.
    std::optional<Frame> stop;
    /// While holding, go round again from here instead of standing still.
    std::optional<Frame> loop;
    /// Drawn in order, so the last layer is on top.
    std::vector<Layer> layers;
    std::vector<GraphicField> fields;
    /// JavaScript run once when the graphic is loaded.
    std::string script;
    std::vector<GraphicFont> fonts;
    Frame playhead = 0;

    [[nodiscard]] const Layer* layer(const Id& wanted) const;
    [[nodiscard]] Layer* layer(const Id& wanted);
    /// Every declared field and every `data_field` set on a layer, deduplicated and sorted: what
    /// an operator fills in when they play this template.
    [[nodiscard]] std::vector<std::string> data_fields() const;

    [[nodiscard]] std::optional<std::string> validate() const;

    friend bool operator==(const Graphic&, const Graphic&) = default;
};

/// What the project file records about a sub-document it owns: enough to list it without
/// opening it, which is what the Media and Edit panels show.
struct SubdocRef {
    Id id;
    std::string name;
    /// The generation the project last saw it written at, used to notice a file that was
    /// changed behind this build's back, exactly as `SceneRef` does.
    std::uint64_t generation = 0;

    friend bool operator==(const SubdocRef&, const SubdocRef&) = default;
};

} // namespace ldoc
