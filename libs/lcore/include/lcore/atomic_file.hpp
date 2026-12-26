// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace lc {

/// Write `data` to `path` so that a reader sees either the old contents or the new ones, never a
/// mixture and never a truncated file.
///
/// ADR-0015 rule 5 exists because of a specific failure: "randomly rearranging things" is what a
/// torn layout file looks like on the next launch. A plain `ofstream` truncates first and writes
/// second, so a crash or a full disk between the two leaves a zero-length file where a valid
/// layout used to be. This flushes a sibling temporary before replacing the target. Linux also
/// fsyncs the directory; Windows flushes the file again after a same-volume handle rename.
/// Durability still depends on the filesystem and storage device honoring flushes; network
/// filesystems need qualification.
[[nodiscard]] std::expected<void, std::string> write_atomic(const std::filesystem::path& path,
                                                            std::string_view data);

[[nodiscard]] std::expected<std::string, std::string> read_file(const std::filesystem::path& path);

} // namespace lc
