// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QTimer>
#include <QString>
#include <functional>
#include <cmath>
#include <span>
#include <stdexcept>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
}

// Qt's AVFoundation backend cannot deliver QAudioBufferOutput. Decode the file's audio using
// the existing FFmpeg dependency, paced by the same player position as the video.
class FileAudio {
    AVFormatContext* input_ = nullptr;
    AVCodecContext* decoder_ = nullptr;
    AVPacket* packet_ = nullptr;
    AVFrame* frame_ = nullptr;
    SwrContext* resample_ = nullptr;
    int stream_ = -1;
    QTimer timer_;
    std::function<qint64()> position_;
    std::function<void(std::span<const float>)> publish_;
    std::vector<float> pending_;
    qint64 due_ = 0, previous_ = 0, end_ = 0;
    std::function<void()> finished_;
    bool draining_ = false;

    void tick() {
        try {
            const auto now = position_();
            if (now + 5 < previous_) {
                if (av_seek_frame(input_, stream_, 0, AVSEEK_FLAG_BACKWARD) < 0)
                    throw std::runtime_error("cannot restart media audio");
                avcodec_flush_buffers(decoder_);
                if (swr_init(resample_) < 0) throw std::runtime_error("cannot restart audio resampler");
                pending_.clear();
                draining_ = false;
            }
            previous_ = now;
            if (!pending_.empty()) {
                if (now < due_) return;
                publish_(pending_);
                pending_.clear();
            }
            for (int attempt = 0; attempt < 64; ++attempt) {
                const int received = avcodec_receive_frame(decoder_, frame_);
                if (received == 0) {
                    const auto samples = swr_get_out_samples(resample_, frame_->nb_samples);
                    if (samples < 0 || samples > 96000)
                        throw std::runtime_error("media audio frame exceeds buffer budget");
                    pending_.resize(static_cast<std::size_t>(samples) * 2);
                    auto* output = reinterpret_cast<std::uint8_t*>(pending_.data());
                    const auto converted = swr_convert(resample_, &output, samples,
                        const_cast<const std::uint8_t**>(frame_->extended_data), frame_->nb_samples);
                    if (converted < 0) throw std::runtime_error("media audio conversion failed");
                    pending_.resize(static_cast<std::size_t>(converted) * 2);
                    const auto* stream = input_->streams[stream_];
                    const auto origin = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
                    due_ = frame_->best_effort_timestamp == AV_NOPTS_VALUE ? now :
                        av_rescale_q(frame_->best_effort_timestamp - origin, stream->time_base, AVRational{1, 1000});
                    end_ = due_ + av_rescale(frame_->nb_samples, 1000, decoder_->sample_rate);
                    av_frame_unref(frame_);
                    return;
                }
                if (received == AVERROR_EOF) {
                    if (now >= end_) {
                        timer_.stop();
                        if (finished_) finished_();
                    }
                    return;
                }
                if (received != AVERROR(EAGAIN) || draining_)
                    throw std::runtime_error("media audio decoder stalled");
                const auto read = av_read_frame(input_, packet_);
                if (read == AVERROR_EOF) {
                    draining_ = true;
                    if (avcodec_send_packet(decoder_, nullptr) < 0)
                        throw std::runtime_error("media audio flush failed");
                } else if (read < 0) {
                    throw std::runtime_error("media audio read failed");
                } else {
                    const auto sent = packet_->stream_index == stream_ ?
                        avcodec_send_packet(decoder_, packet_) : 0;
                    av_packet_unref(packet_);
                    if (sent < 0) throw std::runtime_error("media audio packet rejected");
                }
            }
        } catch (const std::exception& error) {
            timer_.stop();
            qWarning("media audio: %s", error.what());
        }
    }

  public:
    ~FileAudio() {
        timer_.stop();
        swr_free(&resample_);
        av_frame_free(&frame_);
        av_packet_free(&packet_);
        avcodec_free_context(&decoder_);
        avformat_close_input(&input_);
    }
    bool open(const QString& path, double speed, std::function<qint64()> position,
              std::function<void(std::span<const float>)> publish,
              std::function<void()> finished = {}) {
        if (!std::isfinite(speed) || speed < 0.25 || speed > 4) return false;
        if (avformat_open_input(&input_, path.toUtf8().constData(), nullptr, nullptr) < 0 ||
            avformat_find_stream_info(input_, nullptr) < 0) return false;
        stream_ = av_find_best_stream(input_, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (stream_ < 0) return false;
        const auto* params = input_->streams[stream_]->codecpar;
        decoder_ = avcodec_alloc_context3(avcodec_find_decoder(params->codec_id));
        if (!decoder_ || avcodec_parameters_to_context(decoder_, params) < 0 ||
            avcodec_open2(decoder_, avcodec_find_decoder(params->codec_id), nullptr) < 0) return false;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&resample_, &stereo, AV_SAMPLE_FMT_FLT, static_cast<int>(std::lround(48000 / speed)),
                &decoder_->ch_layout, decoder_->sample_fmt, decoder_->sample_rate, 0, nullptr) < 0 ||
            swr_init(resample_) < 0) return false;
        packet_ = av_packet_alloc();
        frame_ = av_frame_alloc();
        if (!packet_ || !frame_) return false;
        position_ = std::move(position);
        publish_ = std::move(publish);
        finished_ = std::move(finished);
        QObject::connect(&timer_, &QTimer::timeout, [this] { tick(); });
        timer_.start(5);
        return true;
    }
};
