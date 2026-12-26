// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <lcomp/countdown.hpp>
#include <lcore/log.hpp>
#include <ldoc/document.hpp>
#include <map>
#include <optional>

class SceneTransitions {
    struct Transition {
        std::optional<ldoc::Id> target, from;
        ldoc::Id source, overlay = ldoc::Id::generate(), underlay = ldoc::Id::generate(),
                         scene = ldoc::Id::generate();
        std::chrono::steady_clock::time_point start{};
        std::int64_t cut_ms = 500, duration_ms = 1000;
        bool playing = false, manual = false;
        std::string kind;
    };

    static void mix_transition(ldoc::Project& project, const ldoc::Deck& deck,
                               const Transition& state, std::optional<ldoc::Id> from,
                               std::optional<ldoc::Id> to, bool black, double progress) {
        progress = std::clamp(progress, 0.0, 1.0);
        const double incoming = black ? std::max(0.0, progress * 2 - 1) : progress;
        const double outgoing = black ? std::max(0.0, 1 - progress * 2) : 1;
        ldoc::Scene scene;
        scene.id = state.scene;
        scene.canvas = deck.canvas;
        scene.name = "Live transition";
        const auto add = [&](std::optional<ldoc::Id> target, const ldoc::Id& id, double opacity,
                             double audio_gain) {
            if (!target || !project.scene(*target))
                return;
            auto node = ldoc::make_node(ldoc::NodeKind::Precomp, "Transition scene");
            node.id = id;
            std::get<ldoc::PrecompData>(node.data).scene = *target;
            node.blend.opacity = opacity;
            project.settings.extra["ui.transition-gain." + id.to_string()] = audio_gain;
            scene.roots.push_back(std::move(node));
        };
        add(to, state.overlay, incoming, black ? incoming : progress);
        add(from, state.underlay, outgoing, black ? outgoing : 1 - progress);
        const auto selected = std::ranges::find(project.decks, deck.id, &ldoc::Deck::id);
        if (selected != project.decks.end())
            selected->program_scene = scene.id;
        project.scenes.push_back(std::move(scene));
    }

    std::map<ldoc::Id, Transition> transitions_;
    std::optional<ldoc::Project> effective_;
    bool transition_dirty_ = false;

  public:
    bool fresh() const {
        return transition_dirty_ || std::ranges::any_of(transitions_, [](const auto& entry) {
                   return entry.second.playing;
               });
    }

    const ldoc::Project& project(const ldoc::Project& original) const {
        return effective_ ? *effective_ : original;
    }

    const ldoc::Project&
    prepare(const ldoc::Project& project, const std::function<bool(const ldoc::Source&)>& restart,
            const std::function<void(const ldoc::Project&, const ldoc::Id&)>& warm_scene,
            std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        effective_.reset();
        transition_dirty_ = false;
        std::erase_if(transitions_, [&](const auto& entry) {
            return std::ranges::none_of(project.decks,
                                        [&](const auto& deck) { return deck.id == entry.first; });
        });
        for (const auto& deck : project.decks) {
            auto [it, inserted] = transitions_.try_emplace(deck.id);
            auto& state = it->second;
            if (inserted)
                state.target = deck.program_scene;
            const auto manual = project.settings.extra.find("ui.manual." + deck.id.to_string());
            if (manual != project.settings.extra.end()) {
                const auto* progress = std::get_if<double>(&manual->second);
                if (progress && std::isfinite(*progress)) {
                    state.target = deck.program_scene;
                    state.from = deck.preview_scene;
                    state.playing = false;
                    state.manual = true;
                    if (!effective_)
                        effective_ = project;
                    mix_transition(*effective_, deck, state, deck.preview_scene, deck.program_scene,
                                   deck.transition == "transition.fade-to-black", *progress);
                    continue;
                }
            }
            const bool immediate = lcomp::timer_flag(
                project.settings.extra, ("ui.immediate." + deck.id.to_string()).c_str());
            if (state.manual && !immediate) {
                state.manual = false;
                state.target = state.from;
            }
            if (immediate) {
                transition_dirty_ = transition_dirty_ || state.manual || state.playing ||
                                    state.target != deck.program_scene;
                state.manual = state.playing = false;
                state.target = deck.program_scene;
                continue;
            }
            if (inserted)
                continue;
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - state.start).count();
            auto previous = state.playing && elapsed < state.cut_ms ? state.from : state.target;
            if (state.target != deck.program_scene) {
                transition_dirty_ = true;
                state.target = deck.program_scene;
                state.playing = false;
                state.kind = deck.transition;
                if (previous && state.target && project.scene(*previous) &&
                    (deck.transition == "transition.fade" ||
                     deck.transition == "transition.fade-to-black")) {
                    state.from = previous;
                    state.start = now;
                    state.duration_ms = std::clamp<std::int64_t>(deck.transition_ms, 0, 600000);
                    state.playing = state.duration_ms > 0;
                }
                if (previous && state.target && project.scene(*previous) &&
                    deck.transition.starts_with("transition.stinger:")) {
                    const auto id = ldoc::Id::parse(deck.transition.substr(19));
                    const auto* source = id ? project.source(*id) : nullptr;
                    if (source && source->type == "source.media" &&
                        lcomp::timer_flag(source->settings, "transitionStinger")) {
                        const auto cut = std::clamp<std::int64_t>(
                            lcomp::timer_number(source->settings, "stingerCutMs", 500), 0, 600000);
                        const auto duration = std::clamp<std::int64_t>(
                            lcomp::timer_number(source->settings, "stingerDurationMs", 1000), 1,
                            600000);
                        if (cut > duration)
                            continue;
                        if (restart(*source)) {
                            state.source = *id;
                            state.from = previous;
                            state.start = now;
                            state.cut_ms = cut;
                            state.duration_ms = duration;
                            state.playing = true;
                        } else
                            lc::warn("stinger {} is not preloaded; using Cut", source->name);
                    } else
                        lc::warn("stinger source missing; using Cut");
                }
            }
            if (!state.playing)
                continue;
            const auto position =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - state.start).count();
            const bool fade =
                state.kind == "transition.fade" || state.kind == "transition.fade-to-black";
            if (position >= state.duration_ms || (!fade && !project.source(state.source))) {
                state.playing = false;
                transition_dirty_ = true;
                continue;
            }
            if (!effective_)
                effective_ = project;
            if (fade) {
                mix_transition(*effective_, deck, state, state.from, state.target,
                               state.kind == "transition.fade-to-black",
                               static_cast<double>(position) /
                                   static_cast<double>(state.duration_ms));
                continue;
            }
            auto selected = std::ranges::find(effective_->decks, deck.id, &ldoc::Deck::id);
            const auto scene_id = position < state.cut_ms ? state.from : state.target;
            if (position < state.cut_ms && state.target)
                warm_scene(project, *state.target);
            const auto* source = effective_->source(state.source);
            const auto* canvas = effective_->canvas(deck.canvas);
            if (!scene_id || !effective_->scene(*scene_id) || !source || !canvas)
                continue;
            auto overlay = ldoc::make_node(ldoc::NodeKind::Source, source->name);
            overlay.id = state.overlay;
            auto& data = std::get<ldoc::SourceData>(overlay.data);
            data.source = state.source;
            if (!effective_->buses.empty())
                data.audio.bus = effective_->buses.front().id;
            overlay.transform.scale = {
                static_cast<double>(canvas->width) /
                    static_cast<double>(std::max<std::int64_t>(
                        1, lcomp::timer_number(source->settings, "width", 1920))),
                static_cast<double>(canvas->height) /
                    static_cast<double>(std::max<std::int64_t>(
                        1, lcomp::timer_number(source->settings, "height", 1080)))};
            auto underlay = ldoc::make_node(ldoc::NodeKind::Precomp, "Transition scene");
            underlay.id = state.underlay;
            std::get<ldoc::PrecompData>(underlay.data).scene = *scene_id;
            ldoc::Scene scene;
            scene.id = state.scene;
            scene.name = "Stinger transition";
            scene.canvas = deck.canvas;
            scene.roots = {std::move(overlay), std::move(underlay)};
            selected->program_scene = scene.id;
            effective_->scenes.push_back(std::move(scene));
        }
        return effective_ ? *effective_ : project;
    }
};
