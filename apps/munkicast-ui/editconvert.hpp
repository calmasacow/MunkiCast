// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lcore/ulid.hpp>
#include <ldoc/subcommand.hpp>

#include <QString>

/// What the Edit controller's source files share.
namespace munkicast::ui {

inline QString to_qt(const ldoc::Id& id) {
    return id.is_nil() ? QString{} : QString::fromStdString(id.to_string());
}

inline ldoc::Id from_qt(const QString& text) {
    const auto parsed = lc::Ulid::parse(text.toStdString());
    return parsed ? *parsed : ldoc::Id{};
}

/// `SetTrack` carrying a track's current value, for a caller to change one field of.
///
/// Every setter needs every field, and spelling them out at each call site is how one of them
/// ends up quietly reset when another is added -- which is exactly what happened when pan and
/// automation arrived.
[[nodiscard]] inline ldoc::SetTrack track_as_is(const ldoc::Track& t) {
    return ldoc::SetTrack{t.id,       t.name,        t.enabled, t.locked,
                          t.muted,    t.solo,        t.gain_db, t.pan,
                          t.automation, t.patched,   t.armed,   t.auto_select,
                          t.color,    t.height};
}

} // namespace munkicast::ui
