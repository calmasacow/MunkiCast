// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ldoc/pool.hpp"

#include <json/json.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>
#include <iterator>
#include <locale>
#include <memory>
#include <sstream>

namespace ldoc {
namespace {

constexpr int kPoolVersion = 1;

// ponytail: only ASCII folds, so "É" is not found by "é". Fold in the shell, which has Qt's
// tables, if that is ever missed.
constexpr char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string lower(std::string_view text) {
    std::string out{text};
    for (char& c : out)
        c = ascii_lower(c);
    return out;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (ascii_lower(a[i]) != ascii_lower(b[i]))
            return false;
    return true;
}

bool is_searchable_note(std::string_view key) {
    return key == "description" || key == "comments" || key == "scene" || key == "shot" ||
           key == "take" || key == "camera";
}

bool icontains(std::string_view haystack, std::string_view needle) {
    if (needle.empty())
        return true;
    if (needle.size() > haystack.size())
        return false;
    const char first = ascii_lower(needle[0]);
    const std::size_t last = haystack.size() - needle.size();
    for (std::size_t i = 0; i <= last; ++i) {
        if (ascii_lower(haystack[i]) != first)
            continue;
        std::size_t j = 1;
        while (j < needle.size() && ascii_lower(haystack[i + j]) == ascii_lower(needle[j]))
            ++j;
        if (j == needle.size())
            return true;
    }
    return false;
}

std::optional<double> to_number(std::string_view text) {
    if (text == "true")
        return 1.0;
    if (text == "false")
        return 0.0;
    // Fast locale-independent decimal parser so evaluating rules across thousands of clips does
    // not construct an istringstream and classic locale on every check.
    std::size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t'))
        ++i;
    if (i == text.size())
        return std::nullopt;
    bool neg = false;
    if (text[i] == '-') {
        neg = true;
        ++i;
    } else if (text[i] == '+') {
        ++i;
    }
    double val = 0.0;
    bool any = false;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
        val = val * 10.0 + double(text[i] - '0');
        any = true;
        ++i;
    }
    if (i < text.size() && text[i] == '.') {
        ++i;
        double scale = 0.1;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            val += double(text[i] - '0') * scale;
            scale *= 0.1;
            any = true;
            ++i;
        }
    }
    if (!any)
        return std::nullopt;
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        std::istringstream in{std::string{text}};
        in.imbue(std::locale::classic());
        double parsed = 0.0;
        if (!(in >> parsed) || !std::isfinite(parsed))
            return std::nullopt;
        return parsed;
    }
    if (neg)
        val = -val;
    return std::isfinite(val) ? std::optional<double>{val} : std::nullopt;
}

/// What is wrong with a set of bins, or nothing.
std::string trouble(const std::vector<PoolBin>& bins) {
    std::map<Id, Id> parent;
    for (const PoolBin& b : bins) {
        if (b.id.is_nil() || b.name.empty())
            return "a bin has no name";
        if (!parent.emplace(b.id, b.parent).second)
            return std::format("there are two of the bin '{}'", b.name);
    }
    for (const PoolBin& b : bins) {
        Id at = b.parent;
        for (std::size_t steps = 0; !at.is_nil(); ++steps) {
            const auto it = parent.find(at);
            if (it == parent.end())
                return std::format("the bin that '{}' is in is not there", b.name);
            if (at == b.id || steps > bins.size())
                return std::format("'{}' cannot be put inside itself", b.name);
            at = it->second;
        }
    }
    return {};
}

} // namespace

bool PoolClip::tagged() const {
    return rating != 0 || good || rejected || color != 0 || !keywords.empty() ||
           std::ranges::any_of(notes, [](const auto& n) { return !n.second.empty(); });
}

const PoolBin* Pool::bin(const Id& id) const {
    const auto it = std::ranges::find(bins, id, &PoolBin::id);
    return it == bins.end() ? nullptr : &*it;
}

const std::string& Pool::file_of(const std::string& key) const {
    const auto it = clips.find(key);
    return it == clips.end() || it->second.file.empty() ? key : it->second.file;
}

std::vector<Id> Pool::family(const Id& id) const {
    std::vector<Id> out{id};
    for (std::size_t i = 0; i < out.size(); ++i)
        for (const PoolBin& b : bins)
            if (b.parent == out[i] && std::ranges::find(out, b.id) == out.end())
                out.push_back(b.id);
    return out;
}

std::expected<PoolApplied, std::string> apply(Pool& pool, const PoolCommand& command) {
    if (command.bins)
        if (std::string bad = trouble(*command.bins); !bad.empty())
            return std::unexpected(std::move(bad));
    PoolApplied done;
    done.description = command.label;
    done.inverse.label = command.label;
    for (const auto& [key, clip] : command.clips) {
        const auto it = pool.clips.find(key);
        done.inverse.clips[key] =
            it == pool.clips.end() ? std::nullopt : std::optional{std::move(it->second)};
        if (clip)
            pool.clips.insert_or_assign(key, *clip);
        else if (it != pool.clips.end())
            pool.clips.erase(it);
    }
    if (command.bins) {
        done.inverse.bins = std::move(pool.bins);
        pool.bins = *command.bins;
    }
    return done;
}

std::optional<double> ClipFacts::number(std::string_view field) const {
    static const PoolClip nothing;
    const PoolClip& c = said ? *said : nothing;
    if (field == "rating")
        return c.rating;
    if (field == "good")
        return c.good;
    if (field == "rejected")
        return c.rejected;
    if (field == "tagged")
        return c.tagged();
    if (field == "marked")
        return c.in.has_value() || c.out.has_value();
    if (field == "subclip")
        return c.subclip();
    if (field == "synced")
        return !c.sound.empty();
    if (field == "used")
        return used;
    if (field == "offline")
        return offline;
    if (field == "seconds")
        return seconds;
    if (field == "fps")
        return fps;
    if (field == "width")
        return width;
    if (field == "height")
        return height;
    if (field == "age")
        return age_days;
    return std::nullopt;
}

std::vector<std::string> ClipFacts::text(std::string_view field) const {
    if (field == "name")
        return {lower(name)};
    if (field == "folder")
        return {lower(folder)};
    if (field == "kind")
        return {kind};
    if (field == "codec")
        return {lower(codec)};
    if (!said)
        return field == "anything" ? std::vector{lower(name), lower(folder), lower(codec)}
                                   : std::vector<std::string>{};
    std::vector<std::string> out;
    if (field == "anything") {
        for (const char* one : {"name", "folder", "codec", "keyword", "description", "comments",
                                "scene", "shot", "take", "camera"})
            std::ranges::move(text(one), std::back_inserter(out));
        for (const PoolMarker& m : said->markers)
            out.push_back(lower(m.name));
    } else if (field == "keyword") {
        for (const std::string& k : said->keywords)
            out.push_back(lower(k));
    } else if (field == "color") {
        out.push_back(std::to_string(said->color));
    } else if (const auto it = said->notes.find(std::string{field}); it != said->notes.end()) {
        out.push_back(lower(it->second));
    }
    return out;
}

bool matches(const PoolRule& rule, const ClipFacts& clip) {
    if (const auto have = clip.number(rule.field)) {
        const auto want = to_number(rule.value);
        if (!want)
            return false;
        // A camera's 29.97 is what somebody means by 30000/1001.
        const bool same = std::abs(*have - *want) < 0.01;
        if (rule.op == "at-least")
            return *have > *want || same;
        if (rule.op == "at-most")
            return *have < *want || same;
        return rule.op == "is" ? same : rule.op == "is-not" && !same;
    }
    const std::string_view want = rule.value;
    const std::string_view field = rule.field;
    const bool exact = (rule.op == "is" || rule.op == "is-not");
    const bool invert = (rule.op == "is-not" || rule.op == "lacks");
    if (!exact && rule.op != "contains" && rule.op != "lacks")
        return false;

    // Visit each text value for `field` without allocating vectors or lowercased copies.
    // Returns true if the predicate matched (or for exact+empty, whether all values were empty).
    bool any_match = false;
    bool all_empty = true;
    const auto visit = [&](std::string_view v) {
        if (!v.empty())
            all_empty = false;
        if (any_match)
            return;
        if (exact) {
            if (!want.empty() && iequals(v, want))
                any_match = true;
        } else {
            if (icontains(v, want))
                any_match = true;
        }
    };

    if (field == "name") {
        visit(clip.name);
    } else if (field == "folder") {
        visit(clip.folder);
    } else if (field == "kind") {
        visit(clip.kind);
    } else if (field == "codec") {
        visit(clip.codec);
    } else if (field == "anything") {
        visit(clip.name);
        visit(clip.folder);
        visit(clip.codec);
        if (clip.said) {
            for (const std::string& k : clip.said->keywords)
                visit(k);
            if (!clip.said->notes.empty()) {
                for (const auto& [nk, nv] : clip.said->notes)
                    if (is_searchable_note(nk))
                        visit(nv);
            }
            for (const PoolMarker& m : clip.said->markers)
                visit(m.name);
        }
    } else if (clip.said) {
        if (field == "keyword") {
            for (const std::string& k : clip.said->keywords)
                visit(k);
        } else if (field == "color") {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%u", clip.said->color);
            visit(buf);
        } else if (const auto it = clip.said->notes.find(rule.field); it != clip.said->notes.end()) {
            visit(it->second);
        }
    }

    const bool hit = (exact && want.empty()) ? all_empty : any_match;
    return invert ? !hit : hit;
}

bool matches(const PoolBin& bin, const ClipFacts& clip) {
    if (bin.rules.empty())
        return false;
    const auto one = [&](const PoolRule& r) { return matches(r, clip); };
    return bin.any ? std::ranges::any_of(bin.rules, one) : std::ranges::all_of(bin.rules, one);
}

bool found(std::string_view search, const ClipFacts& clip) {
    const auto has_word = [&](std::string_view word) {
        if (icontains(clip.name, word) || icontains(clip.folder, word) ||
            icontains(clip.codec, word))
            return true;
        if (!clip.said)
            return false;
        for (const std::string& k : clip.said->keywords)
            if (icontains(k, word))
                return true;
        if (!clip.said->notes.empty()) {
            for (const auto& [nk, nv] : clip.said->notes)
                if (is_searchable_note(nk) && icontains(nv, word))
                    return true;
        }
        for (const PoolMarker& m : clip.said->markers)
            if (icontains(m.name, word))
                return true;
        return false;
    };

    std::size_t i = 0;
    while (i < search.size()) {
        while (i < search.size() &&
               (search[i] == ' ' || search[i] == '\t' || search[i] == '\n' || search[i] == '\r'))
            ++i;
        const std::size_t start = i;
        while (i < search.size() &&
               search[i] != ' ' && search[i] != '\t' && search[i] != '\n' && search[i] != '\r')
            ++i;
        if (i > start && !has_word(search.substr(start, i - start)))
            return false;
    }
    return true;
}

const std::vector<StockBin>& stock_bins() {
    static const std::vector<StockBin> stock = [] {
        std::vector<StockBin> out;
        const auto add = [&](const char* key, const char* name, std::vector<PoolRule> rules) {
            PoolBin b;
            b.name = name;
            b.smart = true;
            b.rules = std::move(rules);
            out.push_back({key, std::move(b)});
        };
        add("all", "All Media", {{"name", "contains", ""}});
        add("today", "Today's Recordings", {{"age", "at-most", "0"}, {"folder", "is", "recordings"}});
        add("good", "Good Takes", {{"good", "is", "true"}, {"rejected", "is", "false"}});
        add("untagged", "Untagged", {{"tagged", "is", "false"}});
        add("unused", "Unused", {{"used", "is", "0"}, {"rejected", "is", "false"}});
        add("rejected", "Rejected", {{"rejected", "is", "true"}});
        add("offline", "Offline", {{"offline", "is", "true"}});
        return out;
    }();
    return stock;
}

std::string pool_to_json(const Pool& pool, bool shared) {
    Json::Value root{Json::objectValue};
    root["version"] = kPoolVersion;
    Json::Value bins{Json::arrayValue};
    for (const PoolBin& b : pool.bins) {
        if (b.shared != shared)
            continue;
        Json::Value v{Json::objectValue};
        v["id"] = b.id.to_string();
        if (!b.parent.is_nil())
            v["parent"] = b.parent.to_string();
        v["name"] = b.name;
        v["color"] = b.color;
        if (b.smart) {
            v["smart"] = true;
            v["any"] = b.any;
            Json::Value rules{Json::arrayValue};
            for (const PoolRule& r : b.rules) {
                Json::Value rule{Json::objectValue};
                rule["field"] = r.field;
                rule["op"] = r.op;
                rule["value"] = r.value;
                rules.append(rule);
            }
            v["rules"] = rules;
        } else {
            Json::Value items{Json::arrayValue};
            for (const std::string& i : b.items)
                items.append(i);
            v["items"] = items;
        }
        bins.append(v);
    }
    root["bins"] = bins;
    if (!shared) {
        Json::Value clips{Json::objectValue};
        for (const auto& [key, c] : pool.clips) {
            Json::Value v{Json::objectValue};
            if (c.subclip())
                v["file"] = c.file;
            if (!c.name.empty())
                v["name"] = c.name;
            if (c.bytes)
                v["bytes"] = Json::UInt64{c.bytes};
            v["rating"] = c.rating;
            v["good"] = c.good;
            v["rejected"] = c.rejected;
            v["color"] = c.color;
            Json::Value keywords{Json::arrayValue};
            for (const std::string& k : c.keywords)
                keywords.append(k);
            v["keywords"] = keywords;
            Json::Value notes{Json::objectValue};
            for (const auto& [field, words] : c.notes)
                notes[field] = words;
            v["notes"] = notes;
            if (c.in)
                v["in"] = *c.in;
            if (c.out)
                v["out"] = *c.out;
            Json::Value markers{Json::arrayValue};
            for (const PoolMarker& m : c.markers) {
                Json::Value mark{Json::objectValue};
                mark["id"] = m.id.to_string();
                mark["at"] = m.at;
                mark["name"] = m.name;
                mark["color"] = m.color;
                markers.append(mark);
            }
            v["markers"] = markers;
            if (!c.sound.empty()) {
                v["sound"] = c.sound;
                v["sound_offset"] = c.sound_offset;
            }
            clips[key] = v;
        }
        root["clips"] = clips;
    }
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "  ";
    return Json::writeString(builder, root) + "\n";
}

std::expected<Pool, std::string> pool_from_json(std::string_view text) try {
    Json::Value root;
    std::string errors;
    Json::CharReaderBuilder builder;
    const std::unique_ptr<Json::CharReader> reader{builder.newCharReader()};
    if (!reader->parse(text.data(), text.data() + text.size(), &root, &errors))
        return std::unexpected(errors);
    if (!root.isObject())
        return std::unexpected("it is not an object");
    if (const int version = root.get("version", 0).asInt(); version > kPoolVersion)
        return std::unexpected(std::format("it was written by a newer build (version {}; this "
                                           "build understands {})",
                                           version, kPoolVersion));
    Pool pool;
    // A bin whose parent is gone is at the top rather than nowhere.
    for (const Json::Value& v : root["bins"]) {
        PoolBin b;
        b.id = Id::parse(v.get("id", "").asString()).value_or(Id{});
        b.name = v.get("name", "").asString();
        if (b.id.is_nil() || b.name.empty() || pool.bin(b.id))
            continue;
        b.parent = Id::parse(v.get("parent", "").asString()).value_or(Id{});
        b.color = v.get("color", 0).asUInt();
        b.smart = v.get("smart", false).asBool();
        b.any = v.get("any", false).asBool();
        for (const Json::Value& r : v["rules"])
            b.rules.push_back({r.get("field", "").asString(), r.get("op", "").asString(),
                               r.get("value", "").asString()});
        for (const Json::Value& i : v["items"])
            b.items.push_back(i.asString());
        pool.bins.push_back(std::move(b));
    }
    for (PoolBin& b : pool.bins)
        if (!b.parent.is_nil() && !pool.bin(b.parent))
            b.parent = {};
    if (const std::string bad = trouble(pool.bins); !bad.empty())
        return std::unexpected(bad);

    const Json::Value& clips = root["clips"];
    for (const std::string& key : clips.isObject() ? clips.getMemberNames()
                                                   : std::vector<std::string>{}) {
        const Json::Value& v = clips[key];
        PoolClip c;
        c.file = v.get("file", "").asString();
        c.name = v.get("name", "").asString();
        c.bytes = v.get("bytes", 0).asUInt64();
        c.rating = std::clamp(v.get("rating", 0).asInt(), 0, 5);
        c.good = v.get("good", false).asBool();
        c.rejected = v.get("rejected", false).asBool();
        c.color = v.get("color", 0).asUInt();
        for (const Json::Value& k : v["keywords"])
            c.keywords.push_back(k.asString());
        if (const Json::Value& notes = v["notes"]; notes.isObject())
            for (const std::string& field : notes.getMemberNames())
                c.notes[field] = notes[field].asString();
        if (v.isMember("in"))
            c.in = v["in"].asDouble();
        if (v.isMember("out"))
            c.out = v["out"].asDouble();
        for (const Json::Value& m : v["markers"])
            c.markers.push_back({Id::parse(m.get("id", "").asString()).value_or(Id::generate()),
                                 m.get("at", 0.0).asDouble(), m.get("name", "").asString(),
                                 m.get("color", 0).asUInt()});
        c.sound = v.get("sound", "").asString();
        c.sound_offset = v.get("sound_offset", 0.0).asDouble();
        if (c.subclip() && !(c.in && c.out && *c.out > *c.in))
            continue; // A stretch of nothing.
        pool.clips.emplace(key, std::move(c));
    }
    return pool;
} catch (const std::exception& e) {
    // A value of the wrong kind: damage, or a hand's slip. Refused rather than guessed at, so
    // that nothing writes over what is left.
    return std::unexpected(e.what());
}

} // namespace ldoc
