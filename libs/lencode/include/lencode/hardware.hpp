// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace munkicast::encode {

/// A graphics card, as far as choosing an encoder needs to know it.
struct Gpu {
    /// What a document keeps, which survives a restart: its place on the PCI bus on Linux,
    /// "0000:00:02.0"; its make and model on Windows, "8086:3e98", with "#1" on a second one.
    std::string address;
    std::string node;    ///< Linux: the device file that opens it, "/dev/dri/renderD129".
    std::string name;    ///< "Intel UHD Graphics 630".
    /// Its VAAPI driver, or empty for one that cannot encode through VAAPI. Named outright because
    /// a desktop on another card often sets LIBVA_DRIVER_NAME for the whole session, and that
    /// driver cannot open this one.
    std::string driver;
    std::int64_t luid = 0; ///< Windows: what this run of it calls the card.
    unsigned vendor = 0; ///< PCI vendor: 0x8086 Intel, 0x10de NVIDIA, 0x1002 AMD.
};

/// One encoder that opened on this computer.
struct AvailableEncoder {
    std::string codec;          ///< "h264", "hevc", "av1".
    std::string implementation; ///< As `ldoc::EncoderConfig` spells it: "nvenc", "vaapi", "x264".
    std::string device;         ///< The `Gpu::address` for one that needs telling, else empty.
    std::string gpu;            ///< What it runs on, for people. Empty for the processor.
};

/// Empty where the system does not say, which is on a Mac.
[[nodiscard]] std::vector<Gpu> gpus();

/// Everything that really opens here, asked by opening it: an encoder FFmpeg was built with may
/// have no card or no driver behind it. Takes up to a few seconds the first time a driver loads.
[[nodiscard]] std::vector<AvailableEncoder> available_encoders();

} // namespace munkicast::encode
