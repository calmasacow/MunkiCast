// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Edit page's edits, without the page: every tool as arithmetic on a timeline, and the one
// undoable command each becomes.

#include "ldoc/edits.hpp"
#include "ldoc/history.hpp"
#include "ldoc/json.hpp"

#include "ltest.hpp"

#include <algorithm>
#include <random>
#include <string>

using namespace ldoc;

namespace {

Clip clip(const std::string& name, Frame start, Frame duration, Frame source_in = 0) {
    Clip c;
    c.id = Id::generate();
    c.name = name;
    c.source = "/media/" + name + ".mov";
    c.start = start;
    c.duration = duration;
    c.source_in = source_in;
    return c;
}

Track lane(const std::string& name, TrackKind kind, std::vector<Clip> clips = {}) {
    Track t;
    t.id = Id::generate();
    t.name = name;
    t.kind = kind;
    t.clips = std::move(clips);
    return t;
}

/// V1: A 0-100, B 100-200, C 250-300. A1: B's sound, linked. A2: a music bed under all of it.
struct Fixture {
    Timeline t;
    Id v1, a1, a2, a, b, c, bs, bed;

    Fixture() {
        t.id = Id::generate();
        t.name = "Cut";
        Clip ca = clip("a", 0, 100, 10);
        Clip cb = clip("b", 100, 100, 20);
        Clip cc = clip("c", 250, 50, 30);
        Clip sb = clip("b", 100, 100, 20);
        cb.link = sb.link = Id::generate();
        Clip music = clip("music", 0, 400, 0);
        a = ca.id;
        b = cb.id;
        c = cc.id;
        bs = sb.id;
        bed = music.id;
        t.tracks = {lane("V1", TrackKind::Video, {ca, cb, cc}),
                    lane("A1", TrackKind::Audio, {sb}), lane("A2", TrackKind::Audio, {music})};
        v1 = t.tracks[0].id;
        a1 = t.tracks[1].id;
        a2 = t.tracks[2].id;
    }

    const Clip& at(const Id& id) { return *find_clip(t, id).clip; }
    std::string lay(const Id& track) {
        std::string out;
        for (const Clip& k : t.track(track)->clips)
            out += k.name + ":" + std::to_string(k.start) + "+" + std::to_string(k.duration) +
                   "@" + std::to_string(k.source_in) + " ";
        return out;
    }
};

/// Every file is 130 frames, except the music.
Frame length_of(const Clip& c) { return c.name == "music" ? 0 : 130; }

} // namespace

LTEST_CASE(overwriting_trims_and_splits_what_is_underneath_and_moves_nothing) {
    Fixture f;
    REQUIRE(overwrite(f.t, {{f.v1, clip("n", 40, 20)}}).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+40@10 n:40+20@0 a:60+40@70 b:100+100@20 c:250+50@30 ");
    REQUIRE(overwrite(f.t, {{f.v1, clip("m", 90, 200)}}).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+40@10 n:40+20@0 a:60+30@70 m:90+200@0 c:290+10@70 ");
    CHECK(!f.t.validate().has_value());
}

LTEST_CASE(inserting_in_the_middle_of_a_clip_splits_it_and_moves_every_track) {
    Fixture f;
    REQUIRE(insert(f.t, 150, 30, {{f.v1, clip("n", 150, 30)}}).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+50@20 n:150+30@0 b:180+50@70 c:280+50@30 ");
    CHECK_EQ(f.lay(f.a1), "b:100+50@20 b:180+50@70 ");
    CHECK_EQ(f.lay(f.a2), "music:0+150@0 music:180+250@150 ");
    // The right-hand halves are a pair of their own.
    const Clip& right = f.t.track(f.v1)->clips[3];
    CHECK_EQ(right.link, f.t.track(f.a1)->clips[1].link);
    CHECK(right.link != f.at(f.b).link);
}

LTEST_CASE(a_track_with_auto_select_off_or_locked_stays_put_when_another_one_ripples) {
    Fixture f;
    f.t.track(f.a2)->auto_select = false;
    f.t.track(f.a1)->locked = true;
    REQUIRE(insert(f.t, 150, 30, {{f.v1, clip("n", 150, 30)}}).has_value());
    CHECK_EQ(f.lay(f.a1), "b:100+100@20 ");
    CHECK_EQ(f.lay(f.a2), "music:0+400@0 ");
    CHECK(!insert(f.t, 150, 30, {{f.a1, clip("n", 150, 30)}}).has_value());
}

LTEST_CASE(ripple_delete_closes_up_once_for_a_picture_and_its_sound_and_leaves_the_bed) {
    Fixture f;
    REQUIRE(ripple_delete(f.t, with_links(f.t, {f.b})).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 c:150+50@30 ");
    CHECK_EQ(f.lay(f.a1), "");
    CHECK_EQ(f.lay(f.a2), "music:0+400@0 ");
}

LTEST_CASE(lifting_leaves_a_gap_and_the_gap_can_then_be_closed) {
    Fixture f;
    REQUIRE(lift(f.t, {f.b, f.bs}).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 c:250+50@30 ");
    const auto gap = gap_at(*f.t.track(f.v1), 180);
    REQUIRE(gap.has_value());
    CHECK_EQ(gap->first, 100);
    CHECK_EQ(gap->second, 250);
    REQUIRE(close_gap(f.t, f.v1, 180).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 c:100+50@30 ");
}

LTEST_CASE(closing_every_gap_leaves_the_ones_something_plays_over) {
    Fixture f;
    f.t.track(f.a2)->auto_select = false;
    // The picture goes and its sound stays: that stretch is not empty, and the one after it,
    // between the sound's end and the next picture, is.
    REQUIRE(lift(f.t, {f.b}).has_value());
    REQUIRE(close_gaps(f.t).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 c:200+50@30 ");
    REQUIRE(lift(f.t, {f.bs}).has_value());
    REQUIRE(close_gaps(f.t).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 c:100+50@30 ");
    CHECK_EQ(f.lay(f.a2), "music:0+400@0 ");
    CHECK(!close_gaps(f.t).has_value());
}

LTEST_CASE(a_speed_point_can_be_taken_away_again) {
    Fixture f;
    const Timeline before = f.t;
    REQUIRE(set_ramp(f.t, f.b, 130, 2.0).has_value());
    CHECK(!clear_ramp(f.t, f.b, 131).has_value());
    REQUIRE(clear_ramp(f.t, f.b, 130).has_value());
    CHECK(f.t == before);
}

LTEST_CASE(extracting_a_range_takes_it_out_of_every_track) {
    Fixture f;
    REQUIRE(extract(f.t, 80, 120, true).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+80@10 b:80+80@40 c:210+50@30 ");
    CHECK_EQ(f.lay(f.a2), "music:0+80@0 music:80+280@120 ");
}

LTEST_CASE(moving_overwrites_where_it_lands_and_inserting_pushes_along) {
    Fixture f;
    REQUIRE(move_clips(f.t, {f.c}, -190, 0, TrackKind::Video).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+60@10 c:60+50@30 b:110+90@30 ");
    Fixture g;
    g.t.track(g.a1)->auto_select = false;
    g.t.track(g.a2)->auto_select = false;
    REQUIRE(move_clips(g.t, {g.c}, -150, 0, TrackKind::Video, true).has_value());
    CHECK_EQ(g.lay(g.v1), "a:0+100@10 c:100+50@30 b:150+100@20 ");
}

LTEST_CASE(clips_stop_at_zero_and_at_the_top_track_keeping_their_shape) {
    Fixture f;
    REQUIRE(move_clips(f.t, {f.a, f.b}, -500, 3, TrackKind::Video).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+100@20 c:250+50@30 ");
    f.t.tracks.insert(f.t.tracks.begin() + 1, lane("V2", TrackKind::Video));
    const Id v2 = f.t.tracks[1].id;
    REQUIRE(move_clips(f.t, {f.b, f.bs}, 10, 4, TrackKind::Video).has_value());
    CHECK_EQ(f.lay(v2), "b:110+100@20 ");
    CHECK_EQ(f.lay(f.a1), "b:110+100@20 ");
}

LTEST_CASE(the_first_free_track_above_is_used_and_one_is_made_when_there_is_none) {
    Fixture f;
    const Id top = track_on_top(f.t, 50, 150);
    CHECK_EQ(f.t.tracks.size(), std::size_t{4});
    CHECK_EQ(f.t.tracks[1].id, top);
    CHECK_EQ(track_on_top(f.t, 50, 150), top);
    CHECK_EQ(track_on_top(f.t, 205, 240), f.v1);
}

LTEST_CASE(replacing_keeps_the_place_and_the_length_and_lines_the_frames_up) {
    Fixture f;
    // The source playhead is on frame 40 and the timeline's is 20 into the clip, so the new shot
    // opens on its frame 20.
    REQUIRE(replace(f.t, 120, {{f.v1, clip("n", 80, 1, 0)}}, length_of).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 n:100+100@20 c:250+50@30 ");
    // With its frame 60 there it would open on 40 and run out before the end.
    CHECK(!replace(f.t, 120, {{f.v1, clip("m", 60, 1, 0)}}, length_of).has_value());
}

LTEST_CASE(ripple_overwrite_swaps_a_shot_for_one_of_another_length) {
    Fixture f;
    f.t.track(f.a2)->auto_select = false;
    REQUIRE(ripple_overwrite(f.t, 100, 200, {{f.v1, clip("n", 0, 40)}}).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 n:100+40@0 c:190+50@30 ");
}

LTEST_CASE(a_trim_stops_at_the_neighbour_at_one_frame_and_where_the_media_runs_out) {
    Fixture f;
    // Room for 10 more in the media, 50 on the track.
    CHECK_EQ(trim(f.t, {{f.b, Edge::Tail}}, 40, length_of).value(), 10);
    CHECK_EQ(trim(f.t, {{f.b, Edge::Head}}, -5, length_of).value(), 0);
    CHECK_EQ(trim(f.t, {{f.c, Edge::Head}}, 500, length_of).value(), 49);
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+110@20 c:299+1@79 ");
}

LTEST_CASE(a_ripple_trim_moves_what_follows_on_every_track_once) {
    Fixture f;
    CHECK_EQ(ripple_trim(f.t, {{f.b, Edge::Tail}, {f.bs, Edge::Tail}}, -30, length_of).value(),
             -30);
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+70@20 c:220+50@30 ");
    CHECK_EQ(f.lay(f.a1), "b:100+70@20 ");
    CHECK_EQ(ripple_trim(f.t, {{f.b, Edge::Head}, {f.bs, Edge::Head}}, 20, length_of).value(),
             20);
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+50@40 c:200+50@30 ");
}

LTEST_CASE(a_roll_moves_the_cut_and_nothing_else) {
    Fixture f;
    CHECK_EQ(roll(f.t, {f.b}, 15, length_of).value(), 15);
    CHECK_EQ(f.lay(f.v1), "a:0+115@10 b:115+85@35 c:250+50@30 ");
    // 20 frames of A's media are left at most: 130 - 10 - 115.
    CHECK_EQ(roll(f.t, {f.b}, 50, length_of).value(), 5);
    CHECK(!roll(f.t, {f.c}, 5, length_of).has_value());
}

LTEST_CASE(a_slip_changes_the_picture_and_a_slide_changes_the_neighbours) {
    Fixture f;
    CHECK_EQ(slip(f.t, {f.b, f.bs}, 40, length_of).value(), 10);
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+100@30 c:250+50@30 ");
    CHECK_EQ(slip(f.t, {f.b, f.bs}, -100, length_of).value(), -30);
    CHECK_EQ(slide(f.t, {f.b, f.bs}, 15, length_of).value(), 15);
    CHECK_EQ(f.lay(f.v1), "a:0+115@10 b:115+100@0 c:250+50@30 ");
    CHECK_EQ(f.lay(f.a1), "b:115+100@0 ");
}

LTEST_CASE(trimming_the_start_and_end_to_the_playhead_uses_the_nearest_cut) {
    Fixture f;
    CHECK_EQ(trim_to(f.t, 130, Edge::Head, length_of).value(), 30);
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+70@50 c:220+50@30 ");
    CHECK_EQ(f.lay(f.a2), "music:0+400@0 ");
    CHECK_EQ(trim_to(f.t, 150, Edge::Tail, length_of).value(), -20);
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+50@50 c:200+50@30 ");
}

LTEST_CASE(a_cut_that_changes_nothing_can_be_joined_again) {
    Fixture f;
    const Timeline was = f.t;
    REQUIRE(split(f.t, 150).has_value());
    CHECK_EQ(f.t.track(f.v1)->clips.size(), std::size_t{4});
    CHECK(through_edit(*f.t.track(f.v1), f.t.track(f.v1)->clips[2]));
    CHECK(!through_edit(*f.t.track(f.v1), f.t.track(f.v1)->clips[1]));
    REQUIRE(join(f.t, 150).has_value());
    CHECK_EQ(f.t, was);
}

LTEST_CASE(a_slowed_clip_cut_in_two_shows_the_same_frames_as_before) {
    Fixture f;
    Clip& b = *find_clip(f.t, f.b).clip;
    b.speed = 0.4;
    b.ramp = {{30, 1.5}, {70, 0.25}};
    b.params["zoom_x"].keys = {{0, 1.0}, {50, 2.0}};
    const Clip whole = b;
    for (const Frame cut : {101, 117, 130, 131, 169, 170, 199}) {
        Timeline t = f.t;
        REQUIRE(split(t, cut, {f.b}).has_value());
        for (Frame at = 100; at < 200; ++at) {
            const Clip* c = t.tracks[0].clip_at(at);
            REQUIRE(c != nullptr);
            CHECK_EQ(c->source_at(at), whole.source_at(at));
            CHECK(std::abs(c->param("zoom_x", at) - whole.param("zoom_x", at)) < 0.03);
        }
    }
}

LTEST_CASE(speed_keeps_the_media_and_changes_the_length) {
    Fixture f;
    f.t.track(f.a2)->auto_select = false;
    REQUIRE(set_speed(f.t, {f.b, f.bs}, 2.0, true, length_of).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+50@20 c:200+50@30 ");
    REQUIRE(set_speed(f.t, {f.b, f.bs}, 0.5, true, length_of).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+200@20 c:350+50@30 ");
    // Backwards opens on the last frame it showed.
    REQUIRE(set_speed(f.t, {f.b, f.bs}, -1.0, true, length_of).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+100@119 c:250+50@30 ");
    CHECK_EQ(f.at(f.b).source_at(199), 20);
    REQUIRE(set_speed(f.t, {f.b, f.bs}, 1.0, true, length_of).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+100@20 c:250+50@30 ");
    // Without a ripple it stops at the next clip.
    REQUIRE(set_speed(f.t, {f.b, f.bs}, 0.25, false, length_of).has_value());
    CHECK_EQ(f.at(f.b).end(), 250);
}

LTEST_CASE(clips_change_places) {
    Fixture f;
    REQUIRE(swap_clip(f.t, f.b, +1).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 c:100+50@30 b:200+100@20 ");
    REQUIRE(swap_clip(f.t, f.b, -1).has_value());
    CHECK_EQ(f.lay(f.v1), "a:0+100@10 b:100+100@20 c:250+50@30 ");
}

LTEST_CASE(a_transition_goes_when_the_clip_before_it_does) {
    Fixture f;
    find_clip(f.t, f.b).clip->transition = {TransitionKind::CrossDissolve, 20,
                                            TransitionAlign::Centre};
    Timeline moved = f.t;
    REQUIRE(roll(moved, {f.b}, 5, length_of).has_value());
    CHECK(find_clip(moved, f.b).clip->transition.real());
    REQUIRE(lift(f.t, {f.a}).has_value());
    CHECK(!f.at(f.b).transition.real());
}

/// Thousands of edits at random. Whatever they do, the timeline is one that would load, the
/// difference becomes one command, and undoing them all gives back exactly the beginning.
LTEST_CASE(any_run_of_edits_leaves_a_valid_timeline_and_undoes_to_where_it_began) {
    std::mt19937 rng(20261226);
    const auto pick = [&](Frame low, Frame high) {
        return std::uniform_int_distribution<Frame>(low, high)(rng);
    };
    int done = 0;
    for (int round = 0; round < 40; ++round) {
        Fixture f;
        f.t.tracks.insert(f.t.tracks.begin() + 1, lane("V2", TrackKind::Video));
        Clip& dressed = *find_clip(f.t, f.b).clip;
        dressed.params["opacity"].keys = {{0, 0.0, Ease::Linear}, {30, 100.0, Ease::Hold}};
        dressed.params["pan"].constant = -40.0;
        dressed.flags = {0xFF0000, 0x00FF00};
        dressed.markers = {{Id::generate(), 12, "here", 0x00AAFF, "look at this", 5}};
        dressed.transition = {TransitionKind::ClockWipe, 24, TransitionAlign::Centre};
        dressed.blend = BlendMode::Screen;
        dressed.flip_x = true;
        dressed.fade_in = 8;
        dressed.fade_out = 9;
        f.t.first_timecode = 108000;
        Timeline live = f.t;
        std::vector<Timeline> states{live};
        std::vector<TimelineCommand> undo;
        for (int step = 0; step < 60; ++step) {
            Timeline t = live;
            std::vector<Id> ids;
            for (const Track& track : t.tracks)
                for (const Clip& c : track.clips)
                    if (pick(0, 3) == 0)
                        ids.push_back(c.id);
            std::vector<ClipEdge> edges;
            for (const Id& id : ids)
                edges.push_back({id, pick(0, 1) ? Edge::Tail : Edge::Head});
            const Frame at = pick(0, 450);
            const Frame by = pick(-60, 60);
            const Id lane_id = t.tracks[static_cast<std::size_t>(
                pick(0, static_cast<Frame>(t.tracks.size()) - 1))].id;
            bool ok = false;
            const Frame op = pick(0, 18);
            switch (op) {
            case 0: ok = overwrite(t, {{lane_id, clip("n", at, pick(1, 90))}}).has_value(); break;
            case 1: ok = insert(t, at, 33, {{lane_id, clip("n", at, 33)}}).has_value(); break;
            case 2: ok = lift(t, ids).has_value(); break;
            case 3: ok = ripple_delete(t, with_links(t, ids)).has_value(); break;
            case 4: ok = extract(t, at, at + pick(1, 60), pick(0, 1)).has_value(); break;
            case 5: ok = close_gap(t, lane_id, at).has_value(); break;
            case 6: ok = move_clips(t, ids, by, static_cast<int>(pick(-1, 1)), TrackKind::Video,
                                    pick(0, 1)).has_value(); break;
            case 7: ok = !ids.empty() && swap_clip(t, ids[0], pick(0, 1) ? 1 : -1).has_value(); break;
            case 8: ok = split(t, at).has_value(); break;
            case 9: ok = join(t, at).has_value(); break;
            case 10: ok = trim(t, edges, by, length_of).has_value(); break;
            case 11: ok = ripple_trim(t, edges, by, length_of).has_value(); break;
            case 12: ok = !ids.empty() && roll(t, {ids[0]}, by, length_of).has_value(); break;
            case 13: ok = slip(t, ids, by, length_of).has_value(); break;
            case 14: ok = slide(t, ids, by, length_of).has_value(); break;
            case 15: ok = trim_to(t, at, pick(0, 1) ? Edge::Head : Edge::Tail, length_of)
                              .has_value(); break;
            case 16: ok = set_speed(t, ids, static_cast<double>(pick(-8, 8)) / 4.0, pick(0, 1),
                                    length_of).has_value(); break;
            case 17: ok = !ids.empty() &&
                          set_ramp(t, ids[0], at, static_cast<double>(pick(1, 8)) / 4.0)
                              .has_value(); break;
            case 18: ok = ripple_overwrite(t, at, at + pick(1, 50),
                                           {{lane_id, clip("n", 0, pick(1, 60))}}).has_value();
                break;
            default: break;
            }
            if (!ok)
                continue;
            const auto wrong = t.validate();
            REQUIRE_MSG(!wrong, "op {}: {}", op, wrong.value_or(""));
            const auto change = timeline_change(live, t, "Edit");
            if (!change)
                continue;
            auto applied = apply(live, *change);
            REQUIRE_MSG(applied.has_value(), "op {}: {}", op, applied ? "" : applied.error());
            CHECK_EQ(live, t);
            const auto read = timeline_from_json(timeline_to_json(live));
            REQUIRE_MSG(read.has_value(), "op {} does not load", op);
            CHECK_EQ(read->document, live);
            undo.push_back(applied->inverse);
            states.push_back(live);
            ++done;
        }
        for (std::size_t i = undo.size(); i-- > 0;) {
            REQUIRE(ldoc::apply(live, undo[i]).has_value());
            CHECK_EQ(live, states[i]);
        }
    }
    CHECK(done > 700);
}

LTEST_MAIN("edits")
