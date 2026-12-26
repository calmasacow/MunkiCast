// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <QStringList>

#include <ldoc/subdocument.hpp>

#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>

/// Graphics as files other things can use: the page a source plays, the formats other playout
/// systems read, and the bundles templates are kept in.
namespace munkicast::ui {

/// A graphic and every graphic that plays inside it, at any depth.
struct GraphicBundle {
    ldoc::Graphic root;
    std::map<ldoc::Id, ldoc::Graphic> nested;
};

using GraphicLookup = std::function<std::optional<ldoc::Graphic>(const ldoc::Id&)>;

/// Gathers what `root` plays. A graphic that cannot be found is left out, and the layer that
/// plays it draws nothing.
[[nodiscard]] GraphicBundle bundle_graphic(ldoc::Graphic root, const GraphicLookup& find);

/// Whether playing `inside` within `outer` would put a graphic inside itself.
[[nodiscard]] bool would_nest_itself(const ldoc::Id& outer, const ldoc::Id& inside,
                                     const GraphicLookup& find);

/// Puts font files into the bundle itself, on its root, and with `pictures` every picture too.
/// Returns the files that could not be read.
QStringList embed_files(GraphicBundle& bundle, bool pictures);

/// `document, frame, nested` for `showGraphic`, or `document, nested` for `openGraphic`.
[[nodiscard]] QString show_arguments(const GraphicBundle& bundle, ldoc::Frame frame);
[[nodiscard]] QString open_arguments(const GraphicBundle& bundle);

/// The page every graphic is drawn by, with `body` run once the renderer is loaded.
[[nodiscard]] QString graphic_page(const QString& title, const QString& body,
                                   const QString& head = {});

/// Where the page an on-air source plays is kept.
[[nodiscard]] std::filesystem::path air_page_path(const std::filesystem::path& project,
                                                  const ldoc::Id& graphic);

/// "html", "casparcg", "spx" or "ograf", into `folder`. Returns the file to open.
[[nodiscard]] std::expected<QString, QString> export_graphic(GraphicBundle bundle,
                                                             const QString& format,
                                                             const QString& folder);

[[nodiscard]] QByteArray bundle_to_json(const GraphicBundle& bundle);
[[nodiscard]] std::expected<GraphicBundle, QString> bundle_from_json(const QByteArray& text);

/// Writes the whole file or none of it: a source may be reading the old one.
[[nodiscard]] bool write_whole(const QString& path, const QByteArray& bytes);

} // namespace munkicast::ui
