// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Finding a camera's sound in a recording made apart from it.

#include "lcut/sync.hpp"

#include "ltest.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>
#include <vector>

namespace {

constexpr int kRate = 100;

/// Somebody talking: bursts of all lengths, with gaps between.
std::vector<float> talk(double seconds, unsigned seed) {
    std::mt19937 rng{seed};
    std::uniform_real_distribution<float> any{0.0F, 1.0F};
    std::vector<float> out;
    while (out.size() < std::size_t(seconds * kRate)) {
        const float loud = 0.15F + 0.8F * any(rng);
        const int length = 6 + int(any(rng) * 30.0F);
        for (int i = 0; i < length; ++i)
            out.push_back(loud * std::sin(3.14159F * float(i + 1) / float(length + 1)));
        out.insert(out.end(), std::size_t(2.0F + any(rng) * 40.0F), 0.0F);
    }
    out.resize(std::size_t(seconds * kRate));
    return out;
}

/// The same heard by a worse microphone further off.
std::vector<float> heard(const std::vector<float>& sound, std::size_t from, std::size_t length,
                         float gain, float noise, unsigned seed) {
    std::mt19937 rng{seed};
    std::uniform_real_distribution<float> any{0.0F, noise};
    std::vector<float> out;
    for (std::size_t i = from; i < from + length; ++i)
        out.push_back(std::min(1.0F, (i < sound.size() ? sound[i] : 0.0F) * gain + any(rng)));
    return out;
}

} // namespace

LTEST_CASE(a_take_is_found_in_a_long_recording) {
    const auto sound = talk(600.0, 1);
    for (const std::size_t at : {std::size_t{0}, std::size_t{12345}, std::size_t{57000}}) {
        const auto m = lcut::match_sound(heard(sound, at, 2000, 0.3F, 0.03F, 7), sound, kRate);
        REQUIRE(m.has_value());
        CHECK_NEAR(m->offset, double(at) / kRate, 0.011);
    }
}

LTEST_CASE(a_camera_that_started_first_is_before_the_beginning) {
    const auto whole = talk(120.0, 2);
    const std::vector<float> sound(whole.begin() + 1530, whole.end());
    const auto m = lcut::match_sound(heard(whole, 0, 9000, 0.5F, 0.02F, 3), sound, kRate);
    REQUIRE(m.has_value());
    CHECK_NEAR(m->offset, -15.3, 0.011);
}

LTEST_CASE(another_conversation_is_not_a_match) {
    int wrong = 0;
    for (unsigned seed = 10; seed < 40; ++seed)
        wrong += lcut::match_sound(talk(20.0, seed), talk(300.0, seed + 100), kRate).has_value();
    CHECK_EQ(wrong, 0);
}

LTEST_CASE(silence_and_steady_sound_match_nothing) {
    const auto sound = talk(60.0, 4);
    CHECK(!lcut::match_sound(std::vector<float>(2000, 0.0F), sound, kRate));
    CHECK(!lcut::match_sound(std::vector<float>(2000, 0.4F), sound, kRate));
    CHECK(!lcut::match_sound({}, sound, kRate));
    // A beat fits anywhere it falls on.
    std::vector<float> beat(6000);
    for (std::size_t i = 0; i < beat.size(); ++i)
        beat[i] = i % 50 < 8 ? 0.9F : 0.05F;
    CHECK(!lcut::match_sound(std::span(beat).first(1500), beat, kRate));
}

LTEST_CASE(an_hour_against_an_hour_does_not_take_all_day) {
    const auto sound = talk(3600.0, 5);
    const auto from = std::chrono::steady_clock::now();
    const auto m = lcut::match_sound(heard(sound, 40000, 300000, 0.4F, 0.03F, 6), sound, kRate);
    const std::chrono::duration<double> took = std::chrono::steady_clock::now() - from;
    REQUIRE(m.has_value());
    CHECK_NEAR(m->offset, 400.0, 0.011);
    CHECK_MSG(took.count() < 30.0, "{:.1f} s", took.count());
}

LTEST_MAIN("sync")
