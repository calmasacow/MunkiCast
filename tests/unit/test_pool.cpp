// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The media pool without the page: what is said about clips, bins inside bins, smart bins, undo,
// and the file it is all kept in.

#include "ldoc/pool.hpp"

#include "ltest.hpp"

using namespace ldoc;

namespace {

PoolBin bin(const std::string& name, const Id& parent = {}) {
    PoolBin b;
    b.id = Id::generate();
    b.name = name;
    b.parent = parent;
    return b;
}

Pool sample() {
    Pool p;
    PoolClip c;
    c.rating = 4;
    c.good = true;
    c.bytes = 5'000'000'000ULL;
    c.keywords = {"Interview", "Day 1"};
    c.notes = {{"scene", "12"}, {"description", "Louis at the \"diner\"\n\xC3\xA9"}};
    c.in = 1.5;
    c.markers = {{Id::generate(), 2.25, "laugh", 0xFF0000}};
    c.sound = "SourceMedia/boom.wav";
    c.sound_offset = -0.75;
    p.clips["Clips/a.mov"] = c;
    PoolClip part;
    part.file = "Clips/a.mov";
    part.name = "The answer";
    part.in = 3.0;
    part.out = 4.0;
    p.clips["Clips/a.mov#1"] = part;
    p.bins.push_back(bin("Interviews"));
    p.bins.push_back(bin("Louis", p.bins[0].id));
    p.bins[1].items = {"Clips/a.mov#1", "/elsewhere/b.mov"};
    PoolBin smart = bin("Best");
    smart.smart = smart.any = true;
    smart.rules = {{"rating", "at-least", "4"}, {"keyword", "is", "day 1"}};
    p.bins.push_back(smart);
    return p;
}

} // namespace

LTEST_CASE(a_pool_survives_its_file) {
    const Pool p = sample();
    const auto back = pool_from_json(pool_to_json(p));
    REQUIRE(back.has_value());
    CHECK(*back == p);
    CHECK_EQ(p.file_of("Clips/a.mov#1"), std::string{"Clips/a.mov"});
    CHECK_EQ(p.file_of("Clips/z.mov"), std::string{"Clips/z.mov"});
}

LTEST_CASE(shared_bins_go_to_the_other_file) {
    Pool p = sample();
    p.bins[2].shared = true;
    const auto here = pool_from_json(pool_to_json(p));
    const auto everywhere = pool_from_json(pool_to_json(p, true));
    REQUIRE(here && everywhere);
    CHECK_EQ(here->bins.size(), std::size_t{2});
    CHECK_EQ(everywhere->bins.size(), std::size_t{1});
    CHECK(everywhere->clips.empty());
}

LTEST_CASE(damage_and_newer_files_are_refused) {
    CHECK(!pool_from_json("{"));
    CHECK(!pool_from_json("[]"));
    CHECK(!pool_from_json(R"({"version": 99})"));
    CHECK(!pool_from_json(R"({"version": 1, "clips": {"a": {"rating": {}}}})"));
}

LTEST_CASE(undo_puts_back_exactly_what_was_there) {
    const Pool before = sample();
    PoolHistory h{before};
    PoolCommand c;
    c.label = "Rate";
    c.clips["Clips/a.mov"] = before.clips.at("Clips/a.mov");
    c.clips["Clips/a.mov"]->rating = 1;
    c.clips["Clips/new.mov"] = PoolClip{};
    c.clips["Clips/a.mov#1"] = std::nullopt;
    c.bins = std::vector<PoolBin>{before.bins[0]};
    REQUIRE(h.run(c).has_value());
    CHECK_EQ(h.document().clips.at("Clips/a.mov").rating, 1);
    CHECK_EQ(h.document().bins.size(), std::size_t{1});
    CHECK(!h.document().clips.contains("Clips/a.mov#1"));
    const Pool after = h.document();
    REQUIRE(h.undo().has_value());
    CHECK(h.document() == before);
    REQUIRE(h.redo().has_value());
    CHECK(h.document() == after);
}

LTEST_CASE(a_bin_cannot_be_inside_itself) {
    Pool p = sample();
    const Pool before = p;
    CHECK_EQ(p.family(p.bins[0].id).size(), std::size_t{2});
    PoolCommand c;
    c.bins = p.bins;
    (*c.bins)[0].parent = p.bins[1].id;
    CHECK(!apply(p, c));
    c.bins = std::vector<PoolBin>{p.bins[1]}; // Its parent is not in the list.
    CHECK(!apply(p, c));
    CHECK(p == before);
}

LTEST_CASE(rules_find_what_they_say) {
    const Pool p = sample();
    ClipFacts f;
    f.name = "A.MOV";
    f.folder = "Clips";
    f.kind = "video";
    f.fps = 30000.0 / 1001.0;
    f.seconds = 90.0;
    f.said = &p.clips.at("Clips/a.mov");
    CHECK(matches(PoolRule{"name", "contains", ".mov"}, f));
    CHECK(matches(PoolRule{"keyword", "is", "INTERVIEW"}, f));
    CHECK(!matches(PoolRule{"keyword", "is", "inter"}, f));
    CHECK(matches(PoolRule{"keyword", "contains", "inter"}, f));
    CHECK(matches(PoolRule{"keyword", "lacks", "night"}, f));
    CHECK(matches(PoolRule{"rating", "at-least", "4"}, f));
    CHECK(!matches(PoolRule{"rating", "at-most", "3"}, f));
    CHECK(matches(PoolRule{"fps", "is", "29.97"}, f));
    CHECK(matches(PoolRule{"scene", "is", "12"}, f));
    CHECK(matches(PoolRule{"camera", "is", ""}, f));
    CHECK(matches(PoolRule{"offline", "is", "false"}, f));
    CHECK(!matches(PoolRule{"rating", "at-least", "lots"}, f));
    CHECK(!matches(PoolRule{"rating", "between", "4"}, f));

    CHECK(found("louis DINER", f));
    CHECK(found("laugh", f));
    CHECK(!found("louis kitchen", f));
    CHECK(found("", f));

    PoolBin b;
    CHECK(!matches(b, f)); // Says nothing, holds nothing.
    b.rules = {{"rating", "is", "5"}, {"good", "is", "true"}};
    CHECK(!matches(b, f));
    b.any = true;
    CHECK(matches(b, f));
}

LTEST_CASE(the_stock_bins_hold_the_right_things) {
    const auto in = [](const char* key, const ClipFacts& f) {
        for (const StockBin& s : stock_bins())
            if (s.key == key)
                return matches(s.bin, f);
        return false;
    };
    ClipFacts f;
    f.name = "take.mkv";
    f.folder = "Recordings";
    CHECK(in("all", f) && in("today", f) && in("untagged", f) && in("unused", f));
    CHECK(!in("good", f) && !in("rejected", f) && !in("offline", f));
    PoolClip c;
    c.good = true;
    f.said = &c;
    f.used = 2;
    f.age_days = 1;
    CHECK(in("good", f));
    CHECK(!in("today", f) && !in("untagged", f) && !in("unused", f));
    c.rejected = true;
    CHECK(in("rejected", f) && !in("good", f));
}

LTEST_MAIN("pool")
