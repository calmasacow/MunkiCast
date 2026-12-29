// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <ldoc/subdocument.hpp>

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <map>
#include <memory>
#include <string>

namespace munkicast::ui {

/// One timeline to be made into a file, with everything about how written down in it.
///
/// It carries the timeline itself and every timeline inside it rather than the names of their
/// files, so what comes out is what was there when Export was pressed: an edit made while the
/// queue is working is in the next export, not half in this one.
struct Delivery {
    ldoc::Timeline timeline;
    std::map<std::string, ldoc::Timeline> nested;
    /// One of `delivery_formats`.
    QString format;
    /// What encodes the picture: empty for the best there is, "software", or an encoder of
    /// `Document::encoders` without its codec, "nvenc" or "vaapi/0000:00:02.0".
    QString encoder;
    /// The size it is made at; zero is the timeline's own.
    int width = 0;
    int height = 0;
    /// The frames to make, `out` not included. A zero `out` is the whole timeline.
    ldoc::Frame in = 0;
    ldoc::Frame out = 0;
    /// Where the file goes while it is being made.
    QString destination;

    [[nodiscard]] QByteArray json() const;
    [[nodiscard]] static std::unique_ptr<Delivery> from(const QByteArray& json, QString* error);
    [[nodiscard]] double seconds() const;
};

struct DeliveryFormat {
    const char* id;
    const char* title;
    const char* suffix;
};
/// What a timeline can be exported as, in the order they are offered.
[[nodiscard]] const std::vector<DeliveryFormat>& delivery_formats();
[[nodiscard]] const DeliveryFormat* delivery_format(const QString& id);

/// Whether this machine really can encode on the GPU. Asked by encoding a frame: an ffmpeg
/// that was built with the encoder lists it whether or not there is a card to run it.
[[nodiscard]] bool gpu_encodes(const QString& encoder);

/// The encoder this machine has on its card for "h264", "hevc" or "prores", or empty when the
/// processor has to. Asked of the machine once.
[[nodiscard]] QString card_encoder(const QString& codec);

/// True when this process was started to export a timeline, rather than to be the studio.
///
/// Exporting is a process of its own. It draws for minutes at a time with every core it can
/// get, the show may be on air in this one, and whatever goes wrong in a codec goes wrong over
/// there.
[[nodiscard]] bool is_delivery(int argc, char** argv);
/// Make the file. Progress goes to standard output in the words ffmpeg uses for its own, so
/// that the export queue reads either. Returns what the process should.
[[nodiscard]] int run_delivery(int argc, char** argv);

} // namespace munkicast::ui
