// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lcomp/composite.hpp>
#include <QImage>
#include <cstring>
#include <QVideoFrame>
#include <algorithm>
#include <thread>
#include <utility>
extern "C" {
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

// Keep the driver's native YUV frames until conversion; Qt's generic conversion is costly at 4K.
class CaptureConversion {
    SwsContext* context_ = nullptr;
    int width_ = 0, height_ = 0;
    AVPixelFormat pixel_ = AV_PIX_FMT_NONE;

  public:
    CaptureConversion() = default;
    CaptureConversion(const CaptureConversion&) = delete;
    CaptureConversion& operator=(const CaptureConversion&) = delete;

    ~CaptureConversion() { sws_freeContext(context_); }

    static std::optional<lcomp::Picture> packed(QVideoFrame frame) {
        const auto format = frame.surfaceFormat();
        const int w = frame.width(), h = frame.height();
        if (w < 2 || h < 2 || w > 8192 || h > 8192 || w % 2 || h % 2 ||
            std::int64_t(w) * h * 4 > 128 * 1024 * 1024 ||
            frame.rotation() != QtVideo::Rotation::None || frame.mirrored() ||
            format.scanLineDirection() != QVideoFrameFormat::TopToBottom ||
            format.colorSpace() == QVideoFrameFormat::ColorSpace_BT2020 ||
            format.colorTransfer() == QVideoFrameFormat::ColorTransfer_ST2084 ||
            format.colorTransfer() == QVideoFrameFormat::ColorTransfer_STD_B67)
            return std::nullopt;
        const int layout = format.pixelFormat() == QVideoFrameFormat::Format_YUYV      ? 1
                           : format.pixelFormat() == QVideoFrameFormat::Format_YUV420P ? 2
                           : format.pixelFormat() == QVideoFrameFormat::Format_NV12    ? 3
                                                                                       : 0;
        if (!layout || !frame.map(QVideoFrame::ReadOnly))
            return std::nullopt;
        auto owner =
            std::shared_ptr<QVideoFrame>(new QVideoFrame(std::move(frame)), [](QVideoFrame* value) {
                value->unmap();
                delete value;
            });
        auto& mapped = *owner;
        const int planes = layout == 1 ? 1 : layout == 2 ? 3 : 2;
        if (mapped.planeCount() != planes)
            return std::nullopt;
        for (int i = 0; i < planes; ++i) {
            const int pitch = layout == 1 ? w * 2 : layout == 2 && i ? w / 2 : w;
            const int rows = i ? h / 2 : h;
            if (!mapped.bits(i) || mapped.bytesPerLine(i) < pitch ||
                std::int64_t(mapped.bytesPerLine(i)) * (rows - 1) + pitch > mapped.mappedBytes(i))
                return std::nullopt;
        }
        lcomp::Picture out;
        out.width = w;
        out.height = h;
        out.stride = layout == 1 ? w * 2 : w;
        out.yuv = static_cast<std::uint8_t>(layout);
        out.yuv_matrix = static_cast<std::uint8_t>(
            (format.colorSpace() == QVideoFrameFormat::ColorSpace_BT601 ? 0 : 1) |
            (format.colorRange() == QVideoFrameFormat::ColorRange_Full ? 2 : 0));
        bool contiguous = true;
        const auto expected = reinterpret_cast<std::uintptr_t>(mapped.bits(0));
        std::size_t offset = 0;
        for (int i = 0; i < planes; ++i) {
            const int pitch = layout == 1 ? w * 2 : layout == 2 && i ? w / 2 : w;
            const int rows = i ? h / 2 : h;
            contiguous = contiguous && mapped.bytesPerLine(i) == pitch &&
                         reinterpret_cast<std::uintptr_t>(mapped.bits(i)) == expected + offset;
            offset += std::size_t(pitch) * rows;
        }
        if (contiguous) {
            out.borrowed = mapped.bits(0);
            out.owner = std::move(owner);
            out.status = lcomp::PictureStatus::Complete;
            return out;
        }
        auto bytes = std::make_shared<std::vector<std::uint8_t>>(std::size_t(w) * h *
                                                                 (layout == 1 ? 4 : 3) / 2);
        auto* target = bytes->data();
        for (int i = 0; i < planes; ++i) {
            const int pitch = layout == 1 ? w * 2 : layout == 2 && i ? w / 2 : w;
            const int rows = i ? h / 2 : h;
            for (int row = 0; row < rows; ++row) {
                std::memcpy(target, mapped.bits(i) + std::size_t(row) * mapped.bytesPerLine(i),
                            pitch);
                target += pitch;
            }
        }
        out.borrowed = bytes->data();
        out.owner = std::move(bytes);
        out.status = lcomp::PictureStatus::Complete;
        return out;
    }

    QImage image(QVideoFrame frame) {
        const auto format = frame.surfaceFormat();
        if (frame.rotation() != QtVideo::Rotation::None || frame.mirrored() ||
            format.scanLineDirection() != QVideoFrameFormat::TopToBottom ||
            format.colorTransfer() == QVideoFrameFormat::ColorTransfer_ST2084 ||
            format.colorTransfer() == QVideoFrameFormat::ColorTransfer_STD_B67)
            return frame.toImage();
        AVPixelFormat pixel = AV_PIX_FMT_NONE;
        switch (format.pixelFormat()) {
        case QVideoFrameFormat::Format_NV12:
            pixel = AV_PIX_FMT_NV12;
            break;
        case QVideoFrameFormat::Format_NV21:
            pixel = AV_PIX_FMT_NV21;
            break;
        case QVideoFrameFormat::Format_YUV420P:
            pixel = AV_PIX_FMT_YUV420P;
            break;
        case QVideoFrameFormat::Format_YUYV:
            pixel = AV_PIX_FMT_YUYV422;
            break;
        case QVideoFrameFormat::Format_UYVY:
            pixel = AV_PIX_FMT_UYVY422;
            break;
        default:
            return frame.toImage();
        }
        const int w = frame.width(), h = frame.height();
        if (w < 1 || h < 1 || w > 8192 || h > 8192 || std::int64_t(w) * h * 4 > 128 * 1024 * 1024 ||
            !frame.map(QVideoFrame::ReadOnly))
            return {};

        struct Unmap {
            QVideoFrame& frame;

            ~Unmap() { frame.unmap(); }
        } unmap{frame};

        const uint8_t* data[4]{};
        int strides[4]{};
        for (int i = 0; i < frame.planeCount(); ++i) {
            const int rows = i == 0 ? h : (h + 1) / 2;
            strides[i] = frame.bytesPerLine(i);
            if (strides[i] < av_image_get_linesize(pixel, w, i) ||
                std::int64_t(strides[i]) * rows > frame.mappedBytes(i))
                return {};
            data[i] = frame.bits(i);
        }
        // swscale SIMD may write beyond a partial vector at a row end.
        QImage output((w + 15) & ~15, h, QImage::Format_RGBA8888);
        if (output.isNull())
            return {};
        if (w != width_ || h != height_ || pixel != pixel_) {
            sws_freeContext(context_);
            context_ = sws_alloc_context();
            width_ = height_ = 0;
            if (!context_)
                return {};
            for (const auto& [name, value] :
                 {std::pair{"srcw", w},
                  {"srch", h},
                  {"dstw", w},
                  {"dsth", h},
                  {"src_format", int(pixel)},
                  {"dst_format", int(AV_PIX_FMT_RGBA)},
                  {"sws_flags", SWS_BILINEAR},
                  {"threads",
                   w >= 1280 ? int(std::clamp(std::thread::hardware_concurrency(), 1u, 8u)) : 1}}) {
                if (av_opt_set_int(context_, name, value, 0) < 0)
                    return {};
            }
            if (sws_init_context(context_, nullptr, nullptr) < 0)
                return {};
            width_ = w;
            height_ = h;
            pixel_ = pixel;
        }
        if (!context_)
            return {};
        const int matrix =
            format.colorSpace() == QVideoFrameFormat::ColorSpace_BT601    ? SWS_CS_ITU601
            : format.colorSpace() == QVideoFrameFormat::ColorSpace_BT2020 ? SWS_CS_BT2020
                                                                          : SWS_CS_ITU709;
        const int* coefficients = sws_getCoefficients(matrix);
        if (sws_setColorspaceDetails(context_, coefficients,
                                     format.colorRange() == QVideoFrameFormat::ColorRange_Full,
                                     coefficients, 1, 0, 1 << 16, 1 << 16) < 0)
            return {};
        // Borrow mapped planes for the synchronous threaded scaler; never copy them into AVFrames.
        AVFrame source{}, destination{};
        source.width = destination.width = w;
        source.height = destination.height = h;
        source.format = pixel;
        destination.format = AV_PIX_FMT_RGBA;
        source.extended_data = source.data;
        destination.extended_data = destination.data;
        for (int i = 0; i < frame.planeCount(); ++i) {
            source.data[i] = const_cast<uint8_t*>(data[i]);
            source.linesize[i] = strides[i];
        }
        destination.data[0] = output.bits();
        destination.linesize[0] = static_cast<int>(output.bytesPerLine());
        const auto borrowed = [](void*, uint8_t*) {};
        source.buf[0] =
            av_buffer_create(source.data[0], frame.mappedBytes(0), borrowed, nullptr, 0);
        destination.buf[0] =
            av_buffer_create(destination.data[0], output.sizeInBytes(), borrowed, nullptr, 0);
        const int scaled = source.buf[0] && destination.buf[0]
                               ? sws_scale_frame(context_, &destination, &source)
                               : -1;
        av_frame_unref(&source);
        av_frame_unref(&destination);
        if (scaled < 0)
            return {};
        return output.width() == w ? output : output.copy(0, 0, w, h);
    }
};
