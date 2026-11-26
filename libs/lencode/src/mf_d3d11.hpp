// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lencode/encoder.hpp"
#include "lcapture/d3d11.hpp"
#include <functional>
#include <span>

namespace munkicast::encode {

bool mf_hardware_h264_available();

/// Native GPU input, compressed packets out. Muxing, audio and replay remain in Encoder.
class MfD3d11Encoder {
  public:
    using Output = std::function<bool(std::span<const std::uint8_t>, std::int64_t, std::int64_t,
                                      bool, std::span<const std::uint8_t>, std::string&)>;
    static std::unique_ptr<MfD3d11Encoder> open(const RuntimeConfig&, std::string& error);
    ~MfD3d11Encoder();
    const std::string& name() const;
    std::span<const std::uint8_t> header() const;
    bool frame(std::shared_ptr<const capture::D3d11Frame>, std::int64_t pts_ns, bool keyframe,
               const Output&, std::string& error);
    bool host_frame(const std::uint8_t* y, int y_stride, const std::uint8_t* uv, int uv_stride,
                    std::int64_t pts_ns, bool keyframe, const Output&, std::string& error);
    bool finish(const Output&, std::string& error);

  private:
    struct Impl;
    explicit MfD3d11Encoder(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};
} // namespace munkicast::encode
