// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lsession/actions.hpp"

#include <algorithm>
#include <format>

#include <toml++/toml.hpp>

namespace lsession {
namespace {

/// An action of the Edit page. The keys are the ones editors already have in their hands, and
/// they are live only there: A is a tool on that page and nothing anywhere else.
ActionDef edit_page(const char* verb, const char* title, const char* trigger) {
    return {std::string{"timeline."} + verb, title,           "Edit Page", Scope::EditPage,
            ArgumentKind::None,              trigger};
}

/// The catalogue.
///
/// Every Global action ships with no default trigger. A default for "start streaming" that
/// collides with something the operator already uses is a way to go live by accident, and asking
/// them to choose one costs a few seconds, once.
const std::vector<ActionDef>& catalogue() {
    static const std::vector<ActionDef> actions = {
        // --- editing, application scope ---------------------------------------------------
        {"edit.undo", "Undo", "Editing", Scope::Application, ArgumentKind::None, "Ctrl+Z"},
        {"edit.redo", "Redo", "Editing", Scope::Application, ArgumentKind::None, "Ctrl+Shift+Z"},
        {"file.save", "Save", "Editing", Scope::Application, ArgumentKind::None, "Ctrl+S"},
        //
        // These four act on the selected source node. Their ids keep the pre-ADR-0028 word
        // because an id is what the operator's bindings file stores: renaming one would quietly
        // unbind a key someone chose, with no migration to carry it over. Only the names, which
        // are what the screen shows, follow the ADR.
        {"layer.delete", "Remove From Scene", "Editing", Scope::Application, ArgumentKind::None,
         "Delete"},
        {"layer.move-forward", "Bring Source Forward", "Editing", Scope::Application,
         ArgumentKind::None, "Ctrl+Up"},
        {"layer.move-back", "Send Source Back", "Editing", Scope::Application, ArgumentKind::None,
         "Ctrl+Down"},
        {"layer.move-to-front", "Move to Top", "Editing", Scope::Application, ArgumentKind::None,
         "Ctrl+Home"},
        {"layer.move-to-back", "Move to Bottom", "Editing", Scope::Application, ArgumentKind::None,
         "Ctrl+End"},
        {"layer.toggle-visible", "Toggle Source Visibility", "Editing", Scope::Application,
         ArgumentKind::None, ""},
        //
        // Copy and paste hold a node or a scene out of *this* project, so they are shell state
        // rather than commands and are performed by the frontend (ADR-0036). They are in the
        // catalogue so they are rebindable like everything else.
        {"edit.copy", "Copy", "Editing", Scope::Application, ArgumentKind::None, "Ctrl+C"},
        {"edit.paste", "Paste", "Editing", Scope::Application, ArgumentKind::None, "Ctrl+V"},
        {"edit.group", "Group Selected Sources", "Editing", Scope::Application,
         ArgumentKind::None, "Ctrl+G"},
        {"edit.ungroup", "Ungroup", "Editing", Scope::Application, ArgumentKind::None,
         "Ctrl+Shift+G"},
        {"edit.select-all", "Select All Sources", "Editing", Scope::Application,
         ArgumentKind::None, "Ctrl+A"},
        // The canvas menu. Stretch is deliberately unbound: Ctrl+S is Save.
        {"transform.edit", "Edit Transform", "Editing", Scope::Application, ArgumentKind::None,
         "Ctrl+E"},
        {"transform.copy", "Copy Transform", "Editing", Scope::Application, ArgumentKind::None,
         "Ctrl+Shift+C"},
        {"transform.paste", "Paste Transform", "Editing", Scope::Application, ArgumentKind::None,
         "Ctrl+Shift+V"},
        {"transform.reset", "Reset Transform", "Editing", Scope::Application, ArgumentKind::None,
         "Ctrl+R"},
        {"transform.rotate-cw", "Rotate 90 Degrees CW", "Editing", Scope::Application,
         ArgumentKind::None, ""},
        {"transform.rotate-ccw", "Rotate 90 Degrees CCW", "Editing", Scope::Application,
         ArgumentKind::None, ""},
        {"transform.rotate-180", "Rotate 180 Degrees", "Editing", Scope::Application,
         ArgumentKind::None, ""},
        {"transform.flip-h", "Flip Horizontal", "Editing", Scope::Application, ArgumentKind::None,
         ""},
        {"transform.flip-v", "Flip Vertical", "Editing", Scope::Application, ArgumentKind::None, ""},
        {"transform.fit", "Fit to Screen", "Editing", Scope::Application, ArgumentKind::None,
         "Ctrl+F"},
        {"transform.stretch", "Stretch to Screen", "Editing", Scope::Application,
         ArgumentKind::None, ""},
        {"transform.center", "Center to Screen", "Editing", Scope::Application, ArgumentKind::None,
         "Ctrl+D"},
        {"transform.center-h", "Center Horizontally", "Editing", Scope::Application,
         ArgumentKind::None, ""},
        {"transform.center-v", "Center Vertically", "Editing", Scope::Application,
         ArgumentKind::None, ""},

        // --- the Media page, which also has the Edit page's keys for its Source viewer -----------
        {"media.rate-1", "Rate 1 Star", "Media Page", Scope::MediaPage, ArgumentKind::None, "1"},
        {"media.rate-2", "Rate 2 Stars", "Media Page", Scope::MediaPage, ArgumentKind::None, "2"},
        {"media.rate-3", "Rate 3 Stars", "Media Page", Scope::MediaPage, ArgumentKind::None, "3"},
        {"media.rate-4", "Rate 4 Stars", "Media Page", Scope::MediaPage, ArgumentKind::None, "4"},
        {"media.rate-5", "Rate 5 Stars", "Media Page", Scope::MediaPage, ArgumentKind::None, "5"},
        {"media.rate-0", "Clear Rating", "Media Page", Scope::MediaPage, ArgumentKind::None, "0"},
        {"media.good", "Good Take", "Media Page", Scope::MediaPage, ArgumentKind::None, "G"},
        {"media.reject", "Reject", "Media Page", Scope::MediaPage, ArgumentKind::None, "X"},
        {"media.keywords", "Add Keywords", "Media Page", Scope::MediaPage, ArgumentKind::None, "T"},
        {"media.previous-clip", "Previous Clip", "Media Page", Scope::MediaPage, ArgumentKind::None, "Up"},
        {"media.next-clip", "Next Clip", "Media Page", Scope::MediaPage, ArgumentKind::None, "Down"},
        {"media.marker", "Add Marker", "Media Page", Scope::MediaPage, ArgumentKind::None, "M"},
        {"media.subclip", "Make Subclip", "Media Page", Scope::MediaPage, ArgumentKind::None, "Alt+B"},
        {"media.rename", "Rename Clip", "Media Page", Scope::MediaPage, ArgumentKind::None, "F2"},
        {"media.remove", "Remove From Bin", "Media Page", Scope::MediaPage, ArgumentKind::None, "Delete"},
        {"media.select-all", "Select All Clips", "Media Page", Scope::MediaPage, ArgumentKind::None, "Ctrl+A"},
        {"media.deselect", "Deselect All Clips", "Media Page", Scope::MediaPage, ArgumentKind::None, "Ctrl+Shift+A"},
        {"media.find", "Find Media", "Media Page", Scope::MediaPage, ArgumentKind::None, "Ctrl+F"},
        {"media.new-bin", "New Bin", "Media Page", Scope::MediaPage, ArgumentKind::None, "Ctrl+Shift+N"},
        {"media.import", "Import Media", "Media Page", Scope::MediaPage, ArgumentKind::None, "Ctrl+I"},

        // --- the workspace, application scope ---------------------------------------------
        //
        // Ctrl+Z belongs to the document (ADR-0021). The layout stack keeps its own binding,
        // which is also how Premiere and After Effects treat a workspace change.
        {"workspace.undo", "Undo Panel Change", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Alt+Z"},
        {"workspace.redo", "Redo Panel Change", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Alt+Shift+Z"},
        {"workspace.reset", "Reset Workspace", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Shift+R"},

        // --- the workspace from the keyboard ----------------------------------------------
        //
        // ADR-0016's docking gesture is entirely pointer-driven. Without these an operator who
        // cannot aim a pointer precisely cannot rearrange the workspace at all, which makes
        // "the layout engine has to be good" (ADR-0015) untrue for them.
        //
        // Focusing and moving are bound by default because they are the navigation; grouping
        // and edge-docking are not, because they are rarer and the key space is not free.
        {"workspace.focus-next", "Focus Next Panel", "Workspace", Scope::Application,
         ArgumentKind::None, "F6"},
        {"workspace.focus-previous", "Focus Previous Panel", "Workspace", Scope::Application,
         ArgumentKind::None, "Shift+F6"},
        {"workspace.focus-left", "Focus Panel Left", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Alt+Left"},
        {"workspace.focus-right", "Focus Panel Right", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Alt+Right"},
        {"workspace.focus-up", "Focus Panel Up", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Alt+Up"},
        {"workspace.focus-down", "Focus Panel Down", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Alt+Down"},
        {"workspace.move-left", "Move Panel Left", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Alt+Shift+Left"},
        {"workspace.move-right", "Move Panel Right", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Alt+Shift+Right"},
        {"workspace.move-up", "Move Panel Up", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Alt+Shift+Up"},
        {"workspace.move-down", "Move Panel Down", "Workspace", Scope::Application,
         ArgumentKind::None, "Ctrl+Alt+Shift+Down"},
        {"workspace.tab-with-left", "Group With Panel Left", "Workspace", Scope::Application,
         ArgumentKind::None, ""},
        {"workspace.tab-with-right", "Group With Panel Right", "Workspace", Scope::Application,
         ArgumentKind::None, ""},
        {"workspace.tab-with-up", "Group With Panel Above", "Workspace", Scope::Application,
         ArgumentKind::None, ""},
        {"workspace.tab-with-down", "Group With Panel Below", "Workspace", Scope::Application,
         ArgumentKind::None, ""},
        {"workspace.edge-left", "Dock Panel to Left Edge", "Workspace", Scope::Application,
         ArgumentKind::None, ""},
        {"workspace.edge-right", "Dock Panel to Right Edge", "Workspace", Scope::Application,
         ArgumentKind::None, ""},
        {"workspace.edge-up", "Dock Panel to Top Edge", "Workspace", Scope::Application,
         ArgumentKind::None, ""},
        {"workspace.edge-down", "Dock Panel to Bottom Edge", "Workspace", Scope::Application,
         ArgumentKind::None, ""},

        // --- the Edit page ----------------------------------------------------------------
        edit_page("select-mode", "Selection Mode", "A"),
        edit_page("trim-mode", "Trim Edit Mode", "T"),
        edit_page("blade-mode", "Blade Edit Mode", "B"),
        edit_page("range-mode", "Range Selection Mode", "R"),
        edit_page("dynamic-trim", "Dynamic Trim Mode", "W"),
        edit_page("slip-slide", "Switch Slip or Slide", "S"),
        edit_page("snapping", "Snapping", "N"),
        edit_page("linked-selection", "Linked Selection", "Ctrl+Shift+L"),
        edit_page("link", "Link or Unlink Clips", "Ctrl+Alt+L"),
        edit_page("insert", "Insert", "F9"),
        edit_page("overwrite", "Overwrite", "F10"),
        edit_page("replace", "Replace", "F11"),
        edit_page("place-on-top", "Place on Top", "F12"),
        edit_page("ripple-overwrite", "Ripple Overwrite", "Shift+F10"),
        edit_page("fit-to-fill", "Fit to Fill", "Shift+F11"),
        edit_page("append", "Append at End", "Shift+F12"),
        edit_page("razor", "Razor", "Ctrl+B"),
        edit_page("split", "Split Clip", "Ctrl+\\"),
        edit_page("join", "Join Clips", "Alt+\\"),
        edit_page("lift", "Delete Selected", "Backspace"),
        edit_page("ripple-delete", "Ripple Delete", "Delete"),
        edit_page("close-gaps", "Delete Gaps", ""),
        edit_page("cut", "Cut", "Ctrl+X"),
        edit_page("ripple-cut", "Ripple Cut", "Ctrl+Shift+X"),
        edit_page("copy", "Copy", "Ctrl+C"),
        edit_page("paste", "Paste", "Ctrl+V"),
        edit_page("paste-insert", "Paste Insert", "Ctrl+Shift+V"),
        edit_page("paste-attributes", "Paste Attributes", "Alt+V"),
        edit_page("duplicate", "Duplicate", ""),
        edit_page("select-all", "Select All", "Ctrl+A"),
        edit_page("deselect", "Deselect All", "Ctrl+Shift+A"),
        edit_page("select-edit", "Select Nearest Edit Point", "V"),
        edit_page("select-clip", "Select Nearest Clip", "Shift+V"),
        edit_page("edit-type", "Edit Point Type", "U"),
        edit_page("edit-side", "Toggle Video, Audio or Both", "Alt+U"),
        edit_page("select-forward", "Select Clips Forward", "Y"),
        edit_page("select-forward-all", "Select Clips Forward on All Tracks", "Alt+Y"),
        edit_page("select-backward", "Select Clips Backward", "Ctrl+Y"),
        edit_page("select-backward-all", "Select Clips Backward on All Tracks", "Ctrl+Alt+Y"),
        edit_page("enable", "Enable Clip", "D"),
        edit_page("swap-left", "Swap Clips Towards Left", "Ctrl+Shift+,"),
        edit_page("swap-right", "Swap Clips Towards Right", "Ctrl+Shift+."),
        edit_page("clip-up", "Move Clip Up a Track", "Alt+Up"),
        edit_page("clip-down", "Move Clip Down a Track", "Alt+Down"),
        edit_page("flag", "Add Flag", "G"),
        edit_page("clear-flags", "Clear Flags", ""),
        edit_page("compound", "New Compound Clip", ""),
        edit_page("decompose", "Decompose in Place", ""),
        edit_page("open-in-timeline", "Open in Timeline", ""),
        edit_page("rename", "Rename Clip", ""),
        edit_page("change-speed", "Change Clip Speed", "Ctrl+R"),
        edit_page("freeze", "Freeze Frame", "Shift+R"),
        edit_page("speed-point", "Add Speed Point", ""),
        edit_page("clear-speed-points", "Reset Speed", ""),
        edit_page("fade-in", "Trim Fade In to Playhead", "Alt+["),
        edit_page("fade-out", "Trim Fade Out to Playhead", "Alt+]"),
        edit_page("volume-up", "Clip Volume Up 1 dB", "Ctrl+Alt+="),
        edit_page("volume-down", "Clip Volume Down 1 dB", "Ctrl+Alt+-"),
        edit_page("transition", "Add Transition", "Ctrl+T"),
        edit_page("transition-video", "Add Video Only Transition", "Alt+T"),
        edit_page("transition-audio", "Add Audio Only Transition", "Shift+T"),
        edit_page("nudge-left", "Nudge One Frame Left", ","),
        edit_page("nudge-right", "Nudge One Frame Right", "."),
        edit_page("nudge-left-more", "Nudge Five Frames Left", "Shift+,"),
        edit_page("nudge-right-more", "Nudge Five Frames Right", "Shift+."),
        edit_page("trim-start", "Trim Start to Playhead", "Shift+["),
        edit_page("trim-end", "Trim End to Playhead", "Shift+]"),
        edit_page("extend-edit", "Extend Edit", "E"),
        edit_page("mark-in", "Mark In", "I"),
        edit_page("mark-out", "Mark Out", "O"),
        edit_page("clear-in", "Clear In", "Alt+I"),
        edit_page("clear-out", "Clear Out", "Alt+O"),
        edit_page("clear-range", "Clear In and Out", "Alt+X"),
        edit_page("mark-clip", "Mark Clip", "X"),
        edit_page("mark-selection", "Mark Selection", "Shift+A"),
        edit_page("go-in", "Go to In", "Shift+I"),
        edit_page("go-out", "Go to Out", "Shift+O"),
        edit_page("marker", "Add Marker", "M"),
        edit_page("modify-marker", "Modify Marker", "Shift+M"),
        edit_page("delete-marker", "Delete Marker", "Alt+M"),
        edit_page("reverse", "Play Reverse", "J"),
        edit_page("stop", "Stop", "K"),
        edit_page("forward", "Play Forward", "L"),
        edit_page("play", "Play or Stop", "Space"),
        edit_page("fast-reverse", "Fast Reverse", "Shift+J"),
        edit_page("fast-forward", "Fast Forward", "Shift+L"),
        edit_page("play-around", "Play Around Current Frame", "/"),
        edit_page("loop", "Loop", "Ctrl+/"),
        edit_page("play-in-out", "Play In to Out", "Alt+/"),
        edit_page("step-left", "Step One Frame Left", "Left"),
        edit_page("step-right", "Step One Frame Right", "Right"),
        edit_page("second-left", "Step One Second Left", "Shift+Left"),
        edit_page("second-right", "Step One Second Right", "Shift+Right"),
        edit_page("previous-edit", "Previous Edit", "Up"),
        edit_page("next-edit", "Next Edit", "Down"),
        edit_page("clip-first", "First Frame of Clip", ";"),
        edit_page("clip-last", "Last Frame of Clip", "'"),
        edit_page("previous-marker", "Previous Marker", "Shift+Up"),
        edit_page("next-marker", "Next Marker", "Shift+Down"),
        edit_page("previous-key", "Previous Keyframe", "["),
        edit_page("next-key", "Next Keyframe", "]"),
        edit_page("previous-gap", "Previous Gap", "Ctrl+Alt+;"),
        edit_page("next-gap", "Next Gap", "Ctrl+Alt+'"),
        edit_page("start", "Go to Start", "Home"),
        edit_page("end", "Go to End", "End"),
        edit_page("match-frame", "Match Frame", "F"),
        edit_page("zoom-in", "Zoom In", "Ctrl+="),
        edit_page("zoom-out", "Zoom Out", "Ctrl+-"),
        edit_page("zoom-fit", "Zoom to Fit", "Shift+Z"),
        edit_page("viewer-toggle", "Source or Timeline Viewer", "Q"),
        edit_page("full-screen", "Full Screen Viewer", "Ctrl+F"),
        edit_page("add-video-track", "Add Video Track", ""),
        edit_page("add-audio-track", "Add Audio Track", ""),
        edit_page("delete-empty-tracks", "Delete Empty Tracks", ""),
        edit_page("deliver", "Export Timeline", "Ctrl+E"),
        edit_page("video-destination-1", "Video Destination V1", "Alt+1"),
        edit_page("video-destination-2", "Video Destination V2", "Alt+2"),
        edit_page("video-destination-3", "Video Destination V3", "Alt+3"),
        edit_page("video-destination-4", "Video Destination V4", "Alt+4"),
        edit_page("video-destination-5", "Video Destination V5", "Alt+5"),
        edit_page("video-destination-6", "Video Destination V6", "Alt+6"),
        edit_page("video-destination-7", "Video Destination V7", "Alt+7"),
        edit_page("video-destination-8", "Video Destination V8", "Alt+8"),
        edit_page("audio-destination-1", "Audio Destination A1", "Ctrl+Alt+1"),
        edit_page("audio-destination-2", "Audio Destination A2", "Ctrl+Alt+2"),
        edit_page("audio-destination-3", "Audio Destination A3", "Ctrl+Alt+3"),
        edit_page("audio-destination-4", "Audio Destination A4", "Ctrl+Alt+4"),
        edit_page("audio-destination-5", "Audio Destination A5", "Ctrl+Alt+5"),
        edit_page("audio-destination-6", "Audio Destination A6", "Ctrl+Alt+6"),
        edit_page("audio-destination-7", "Audio Destination A7", "Ctrl+Alt+7"),
        edit_page("audio-destination-8", "Audio Destination A8", "Ctrl+Alt+8"),
        edit_page("lock-1", "Lock Track V1", "Alt+Shift+1"),
        edit_page("lock-2", "Lock Track V2", "Alt+Shift+2"),
        edit_page("lock-3", "Lock Track V3", "Alt+Shift+3"),
        edit_page("lock-4", "Lock Track V4", "Alt+Shift+4"),
        edit_page("lock-5", "Lock Track V5", "Alt+Shift+5"),
        edit_page("lock-6", "Lock Track V6", "Alt+Shift+6"),
        edit_page("lock-7", "Lock Track V7", "Alt+Shift+7"),
        edit_page("lock-8", "Lock Track V8", "Alt+Shift+8"),
        edit_page("auto-select-1", "Auto Select V1", "Alt+F1"),
        edit_page("auto-select-2", "Auto Select V2", "Alt+F2"),
        edit_page("auto-select-3", "Auto Select V3", "Alt+F3"),
        // Alt+F4 closes windows nearly everywhere, so this one is left for the user to choose.
        edit_page("auto-select-4", "Auto Select V4", ""),
        edit_page("auto-select-5", "Auto Select V5", "Alt+F5"),
        edit_page("auto-select-6", "Auto Select V6", "Alt+F6"),
        edit_page("auto-select-7", "Auto Select V7", "Alt+F7"),
        edit_page("auto-select-8", "Auto Select V8", "Alt+F8"),

        // --- the show, global scope -------------------------------------------------------
        {"scene.switch", "Switch to Scene", "Scenes", Scope::Global, ArgumentKind::Scene, ""},
        {"deck.transition", "Transition", "Scenes", Scope::Global, ArgumentKind::None, ""},
        {"output.toggle-stream", "Start/Stop Streaming", "Outputs", Scope::Global,
         ArgumentKind::None, ""},
        {"output.toggle-record", "Start/Stop Recording", "Outputs", Scope::Global,
         ArgumentKind::None, ""},
        {"output.toggle-replay-buffer", "Start/Stop Replay Buffer", "Outputs", Scope::Global,
         ArgumentKind::None, ""},
        {"output.save-replay", "Save Replay", "Outputs", Scope::Global, ArgumentKind::None, ""},

        // --- graphics on air, global scope ------------------------------------------------
        {"graphic.play", "Play Graphic", "Graphics", Scope::Global, ArgumentKind::Graphic, ""},
        {"graphic.stop", "Stop Graphic", "Graphics", Scope::Global, ArgumentKind::Graphic, ""},
        {"graphic.toggle", "Play/Stop Graphic", "Graphics", Scope::Global, ArgumentKind::Graphic,
         ""},
        {"graphic.clear-all", "Clear All Graphics", "Graphics", Scope::Global,
         ArgumentKind::None, ""},

        // --- the safe state, global scope (ADR-0025) --------------------------------------
        //
        // The panic button is the trigger that will actually get used: someone walks in, a
        // message lands, a drink goes over. The crash case is the rare one.
        {"safe.panic", "Cut to the Emergency Scene", "Safety", Scope::Global, ArgumentKind::None,
         ""},
        {"safe.resume", "Return to the Live Scene", "Safety", Scope::Global, ArgumentKind::None,
         ""},

        // --- audio, global scope ----------------------------------------------------------
        {"audio.toggle-mute", "Mute/Unmute Microphone", "Audio", Scope::Global,
         ArgumentKind::None, ""},
        {"audio.push-to-talk", "Push to Talk", "Audio", Scope::Global, ArgumentKind::None, ""},
    };
    return actions;
}

constexpr std::string_view kSeparator = ":";

} // namespace

std::string_view to_string(Scope s) {
    switch (s) {
    case Scope::Application: return "application";
    case Scope::EditPage:    return "edit-page";
    case Scope::MediaPage:   return "media-page";
    case Scope::Global:      break;
    }
    return "global";
}

std::optional<Scope> scope_from_string(std::string_view s) {
    if (s == "application")
        return Scope::Application;
    if (s == "edit-page")
        return Scope::EditPage;
    if (s == "media-page")
        return Scope::MediaPage;
    if (s == "global")
        return Scope::Global;
    return std::nullopt;
}

const std::vector<ActionDef>& action_catalogue() { return catalogue(); }

const ActionDef* find_action(std::string_view id) {
    const auto& all = catalogue();
    const auto it = std::find_if(all.begin(), all.end(),
                                 [id](const ActionDef& a) { return a.id == id; });
    return it == all.end() ? nullptr : &*it;
}

std::string ActionRef::to_string() const {
    return argument ? std::format("{}{}{}", action, kSeparator, argument->to_string()) : action;
}

std::optional<ActionRef> ActionRef::parse(std::string_view text) {
    const auto at = text.find(kSeparator);
    ActionRef ref;
    if (at == std::string_view::npos) {
        ref.action = std::string{text};
    } else {
        ref.action = std::string{text.substr(0, at)};
        const auto id = ldoc::Id::parse(text.substr(at + 1));
        if (!id)
            return std::nullopt;
        ref.argument = *id;
    }
    if (ref.action.empty())
        return std::nullopt;
    return ref;
}

Resolved resolve(const ActionRef& ref, const ldoc::Project& project) {
    const ActionDef* def = find_action(ref.action);
    if (!def)
        return Resolved{Outcome::Unknown, std::nullopt,
                        std::format("'{}' is not an action this build knows", ref.action)};

    if (def->argument != ArgumentKind::None && !ref.argument)
        return Resolved{Outcome::Unknown, std::nullopt,
                        std::format("'{}' needs something to act on", def->title)};

    if (ref.action == "edit.undo")
        return Resolved{Outcome::Undo, std::nullopt, {}};
    if (ref.action == "edit.redo")
        return Resolved{Outcome::Redo, std::nullopt, {}};
    if (ref.action == "file.save")
        return Resolved{Outcome::Save, std::nullopt, {}};

    if (ref.action == "scene.switch") {
        if (!project.scene(*ref.argument))
            return Resolved{Outcome::Unknown, std::nullopt, "that scene no longer exists"};
        if (project.decks.empty())
            return Resolved{Outcome::Unknown, std::nullopt, "there is no deck to switch"};
        return Resolved{Outcome::Command,
                        ldoc::SetDeckProgram{project.decks.front().id, ref.argument}, {}};
    }

    if (ref.action == "safe.panic") {
        // The deck is pointed at the canvas's emergency scene. It is an ordinary command, so it
        // is journaled and undoable like anything else -- which matters, because the operator
        // will want to get back exactly where they were.
        if (project.decks.empty() || project.canvases.empty())
            return Resolved{Outcome::Unknown, std::nullopt, "there is nothing to cut away from"};
        const auto& canvas = project.canvases.front();
        if (!canvas.emergency_scene)
            return Resolved{Outcome::Unknown, std::nullopt,
                            std::format("canvas '{}' has no emergency scene set", canvas.name)};
        return Resolved{Outcome::Command,
                        ldoc::SetDeckProgram{project.decks.front().id, canvas.emergency_scene},
                        {}};
    }

    // Playing a graphic is not an edit: the project is the same before and after, and undo
    // should not put one back on air. The shell sends it to the renderer.
    if (ref.action.starts_with("graphic.")) {
        if (ref.argument && !project.source(*ref.argument))
            return Resolved{Outcome::Unknown, std::nullopt, "that graphic no longer exists"};
        return Resolved{Outcome::NotYetAvailable, std::nullopt, "graphics are played by the shell"};
    }

    // Workspace actions do not touch the document at all -- the layout is not part of it
    // (ADR-0021) -- so they resolve to nothing here and are performed by the shell.
    if (ref.action.starts_with("workspace.") || ref.action.starts_with("timeline."))
        return Resolved{Outcome::Workspace, std::nullopt, {}};

    return Resolved{Outcome::NotYetAvailable, std::nullopt,
                    std::format("'{}' is not wired up yet", def->title)};
}

std::vector<ActionRef> available_actions(const ldoc::Project& project) {
    std::vector<ActionRef> out;
    for (const ActionDef& def : catalogue()) {
        switch (def.argument) {
        case ArgumentKind::None:
            out.push_back(ActionRef{def.id, std::nullopt});
            break;
        case ArgumentKind::Scene:
            for (const ldoc::Scene& s : project.scenes)
                out.push_back(ActionRef{def.id, s.id});
            break;
        case ArgumentKind::Canvas:
            for (const ldoc::Canvas& c : project.canvases)
                out.push_back(ActionRef{def.id, c.id});
            break;
        case ArgumentKind::Graphic:
            for (const ldoc::Source& s : project.sources)
                if (s.type == "source.graphic")
                    out.push_back(ActionRef{def.id, s.id});
            break;
        }
    }
    return out;
}

std::string describe(const ActionRef& ref, const ldoc::Project& project) {
    const ActionDef* def = find_action(ref.action);
    if (!def)
        return ref.action;
    if (!ref.argument)
        return def->title;
    if (const ldoc::Scene* s = project.scene(*ref.argument))
        return std::format("{}: {}", def->title, s->name);
    if (const ldoc::Canvas* c = project.canvas(*ref.argument))
        return std::format("{}: {}", def->title, c->name);
    if (const ldoc::Source* s = project.source(*ref.argument))
        return std::format("{}: {}", def->title, s->name);
    return std::format("{}: (missing)", def->title);
}

// ---- bindings ---------------------------------------------------------------------------------

std::string Bindings::trigger_for(const ActionRef& ref) const {
    const auto it = overrides_.find(ref.to_string());
    if (it != overrides_.end())
        return it->second;
    const ActionDef* def = find_action(ref.action);
    // A parameterised action has no useful default: one default trigger shared by every scene
    // would bind them all to the same key.
    if (!def || def->argument != ArgumentKind::None)
        return {};
    return def->default_trigger;
}

bool Bindings::is_default(const ActionRef& ref) const {
    return !overrides_.contains(ref.to_string());
}

void Bindings::set_trigger(const ActionRef& ref, std::string trigger) {
    overrides_.insert_or_assign(ref.to_string(), std::move(trigger));
}

void Bindings::reset(const ActionRef& ref) { overrides_.erase(ref.to_string()); }

void Bindings::reset_all() { overrides_.clear(); }

std::optional<ActionRef> Bindings::conflict(const ActionRef& ref, std::string_view trigger,
                                            const ldoc::Project& project) const {
    if (trigger.empty())
        return std::nullopt;
    const ActionDef* def = find_action(ref.action);
    if (!def)
        return std::nullopt;

    for (const ActionRef& other : available_actions(project)) {
        if (other == ref)
            continue;
        const ActionDef* other_def = find_action(other.action);
        // Only within a scope. An application shortcut and a global one can share a key: they
        // are delivered by different things, in different circumstances, and refusing that would
        // make the global list needlessly cramped. The Edit page's own keys come before the
        // application's while it is on screen, so sharing one with it is not a clash either.
        if (!other_def || other_def->scope != def->scope)
            continue;
        if (trigger_for(other) == trigger)
            return other;
    }
    return std::nullopt;
}

std::string Bindings::to_toml() const {
    std::string out;
    out += "# MunkiCast key bindings.\n";
    out += "#\n";
    out += "# Only what differs from the defaults is written here, so a release that changes a\n";
    out += "# default changes it for everyone who never touched that binding, and leaves alone\n";
    out += "# everyone who did. Delete a line to go back to the default; an empty value means\n";
    out += "# deliberately unbound, which is not the same thing.\n\n";
    out += "version = 1\n\n[bindings]\n";
    for (const auto& [action, trigger] : overrides_)
        out += std::format("\"{}\" = \"{}\"\n", action, trigger);
    return out;
}

std::expected<Bindings, std::string> Bindings::from_toml(std::string_view text) {
    toml::table tbl;
    try {
        tbl = toml::parse(text);
    } catch (const toml::parse_error& e) {
        return std::unexpected(std::format("line {}: {}", e.source().begin.line,
                                           std::string_view{e.description()}));
    } catch (const std::exception& e) {
        // Same contract as the JSON side: a damaged file is refused, never thrown out of.
        return std::unexpected(e.what());
    } catch (...) {
        return std::unexpected("the file could not be parsed");
    }

    const auto version = tbl["version"].value<std::int64_t>();
    if (!version)
        return std::unexpected("missing 'version'");
    if (*version != 1)
        return std::unexpected(std::format("unsupported bindings version {}", *version));

    Bindings out;
    const toml::table* section = tbl["bindings"].as_table();
    if (!section)
        return out;
    for (const auto& [key, value] : *section) {
        const auto trigger = value.value<std::string>();
        if (!trigger)
            return std::unexpected(
                std::format("the binding for '{}' is not a string", std::string{key.str()}));
        const std::string action{key.str()};
        if (!ActionRef::parse(action))
            return std::unexpected(std::format("'{}' is not an action", action));
        out.overrides_.insert_or_assign(action, *trigger);
    }
    return out;
}

} // namespace lsession
