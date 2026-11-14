// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "decklink.hpp"

struct Decklink::State {};
Decklink::Decklink(std::unique_ptr<State> state) : state_(std::move(state)) {}
Decklink::~Decklink() = default;
std::unique_ptr<Decklink> Decklink::open(int, const std::string&, Video, Audio, std::string& error) {
    error = "Blackmagic capture is unavailable in this macOS build.";
    return {};
}
