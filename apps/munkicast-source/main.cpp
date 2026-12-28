// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "alpha_video.hpp"
#ifdef __APPLE__
#include "file_audio.hpp"
#endif
#ifndef _WIN32
#include "decklink.hpp"
#else
#include "frame_win32.hpp"

#include <QAudioDevice>
#include <QCamera>
#include <QCameraDevice>
#include <QCameraFormat>
#include <QCapturableWindow>
#include <QMediaCaptureSession>
#include <QMediaDevices>
#include <QWindowCapture>
#include <windows.h>

#endif

#include <QApplication>
#include <QAudioBuffer>
#include <QAudioBufferOutput>
#include <QChronoTimer>
#include <QElapsedTimer>
#include <QDateTime>
#include <lcomp/countdown.hpp>
#include <lcomp/graphic_source.hpp>
#include <QFileInfo>
#include <QFont>
#include <QFontMetrics>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMediaMetaData>
#include <QMediaPlayer>
#include <QMovie>
#include <QPainter>
#include <QTimer>
#include <QVideoFrame>
#include <QVideoSink>
#include <QWebEngineScript>
#include <QWebEngineScriptCollection>
#include <QWebEngineView>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstring>
#include <lcapture/audio.hpp>
#include <lcomp/preview.hpp>
#include <lcomp/text_metrics.hpp>
#include <mutex>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace {
class Content : public QObject {
    ldoc::Source source_;
    QSize size_;
    QImage image_;
    std::optional<lcomp::Picture> packed_;
    std::unique_ptr<QMediaPlayer> player_;
    std::unique_ptr<AlphaVideo> alpha_;
#ifdef _WIN32
    std::unique_ptr<QMediaCaptureSession> capture_;
    std::unique_ptr<QCamera> camera_;
    std::unique_ptr<QWindowCapture> window_;
    CaptureConversion capture_conversion_;
    QTimer camera_watchdog_;
    QElapsedTimer camera_arrival_;
#endif
    QElapsedTimer media_position_clock_;
    qint64 media_position_ = 0;
    bool active_ = true;
    bool allow_player_ = true, waiting_for_player_ = false;
    std::int64_t restart_generation_ = 0;
    QTimer countdown_timer_;
    QElapsedTimer countdown_clock_;
    qint64 countdown_epoch_ = 0;
    std::string countdown_last_;
    /// The longest caption this timer can ever show, which is what its font size is fitted to.
    /// Settled once per configure so that the size cannot change while it counts.
    std::unique_ptr<QMovie> movie_;
    std::unique_ptr<QAudioBufferOutput> audio_;
#ifdef __APPLE__
    std::unique_ptr<FileAudio> file_audio_;
    bool native_playing_ = false;
    qint64 native_offset_ = 0;
    qint64 native_position() const {
        return native_offset_ + (native_playing_ && media_position_clock_.isValid() ?
            media_position_clock_.elapsed() : 0);
    }
#endif
    std::vector<float> audio_pending_;
    std::mutex audio_mu_;
#ifndef _WIN32
    std::unique_ptr<munkicast::capture::AudioSink> browser_sink_;
#endif
    std::unique_ptr<munkicast::capture::AudioCapture> browser_audio_;
#ifndef _WIN32
    std::unique_ptr<Decklink> decklink_;
#endif
    std::string error_;
    double negotiated_fps_ = 0;
    std::uint64_t received_ = 0;
    QElapsedTimer received_clock_;
    std::atomic<bool> vendor_frame_pending_{false};
    std::atomic<bool> camera_frame_pending_{false};
    std::uint64_t generation_ = 0;
    std::unique_ptr<QVideoSink> video_;
    QTimer slides_;
    /// A picture is taken when the page paints one, not by a clock of our own. Two clocks at
    /// the same rate drift against each other: at 62.5 Hz a 60 Hz page was shown twice every 24
    /// frames, and at exactly 60 a quarter of its frames were missed whenever the two met.
    /// The timer only holds back a page that paints faster than its source is set to.
    QChronoTimer web_frames_;
    std::chrono::steady_clock::time_point web_due_{};
    /// Once in a while whatever happens, so a paint nobody told us about is not lost for good.
    QTimer web_idle_;
    bool web_ready_ = false, web_grabbing_ = false;
    /// The loaded page has put a frame on screen. Before that a grab is the blank view, and
    /// would go to air as one.
    bool web_painted_ = false;

    /// Asks the page, in a script world its own code cannot see, whether two animation frames
    /// have passed since it loaded: the second starts once the first has been drawn. A page that
    /// never says so is shown after a second all the same.
    void await_first_paint(std::uint64_t generation, std::chrono::steady_clock::time_point give_up) {
        if (generation != generation_ || !web_ || !web_ready_)
            return;
        web_->page()->runJavaScript(
            QStringLiteral("(()=>{const w=window;if(w.munkicastDrawn===undefined){"
                           "w.munkicastDrawn=false;requestAnimationFrame(()=>"
                           "requestAnimationFrame(()=>{w.munkicastDrawn=true;}));}"
                           "return w.munkicastDrawn;})()"),
            QWebEngineScript::ApplicationWorld,
            [this, generation, give_up](const QVariant& drawn) {
                if (generation != generation_ || !web_ || !web_ready_ || web_painted_)
                    return;
                const auto now = std::chrono::steady_clock::now();
                if (!drawn.toBool() && now < give_up) {
                    QTimer::singleShot(8, this, [this, generation, give_up] {
                        await_first_paint(generation, give_up);
                    });
                    return;
                }
                web_painted_ = true;
                // One more frame for the picture to reach the view from Chromium.
                web_due_ = now + web_period();
                web_frames_.setInterval(web_period());
                web_frames_.start();
            });
    }
    void take_web_picture() {
        if (!web_ || !web_ready_ || !web_painted_)
            return;
        web_grabbing_ = true;
        publish(web_->grab().toImage());
        web_grabbing_ = false;
    }

    std::chrono::nanoseconds web_period() const {
        return std::chrono::nanoseconds{std::chrono::seconds{1}} /
               std::clamp(number("fps", 30), 1, 60);
    }

    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::ChildAdded) {
            auto* child = static_cast<QChildEvent*>(event)->child();
            child->installEventFilter(this);
        } else if (event->type() == QEvent::Paint && web_painted_ && !web_grabbing_ &&
                   !web_frames_.isActive()) {
            // Not from inside the paint: `grab` paints the same widget again.
            const auto now = std::chrono::steady_clock::now();
            // A page at the source's own rate arrives a little early as often as a little late.
            const auto wait = web_due_ - now - web_period() / 4;
            web_frames_.setInterval(std::max(wait, std::chrono::steady_clock::duration{}));
            web_frames_.start();
        }
        return QObject::eventFilter(watched, event);
    }
    std::unique_ptr<QWebEngineView> web_;
    QStringList files_;
    qsizetype index_ = 0;
    bool valid_ = false;
    /// A graphic's settings that reach the page while it plays, and what has been done about
    /// them. See `lcomp::kLiveGraphicKeys`.
    ldoc::ParamMap live_;
    bool reload_when_clear_ = false;

    static std::string live_text(const ldoc::ParamMap& live, const char* key) {
        const auto it = live.find(key);
        const auto* value = it == live.end() ? nullptr : std::get_if<std::string>(&it->second);
        return value ? *value : std::string{};
    }

    void run_in_page(const QString& script) {
        if (web_ && web_ready_)
            web_->page()->runJavaScript(script);
    }

    void send_fields() {
        // Parsed and written again, so that what reaches the page as code is JSON and nothing
        // else, whatever the project file held.
        const auto values =
            QJsonDocument::fromJson(QByteArray::fromStdString(live_text(live_, "fields")));
        if (values.isObject())
            run_in_page(QStringLiteral("setFields(%1)")
                            .arg(QString::fromUtf8(values.toJson(QJsonDocument::Compact))));
    }

    void send_command(const std::string& command) {
        if (command == "play")
            run_in_page(QStringLiteral("play()"));
        else if (command == "stop")
            run_in_page(QStringLiteral("stop()"));
        else if (command == "clear")
            run_in_page(QStringLiteral("remove()"));
    }

    void apply_live(ldoc::ParamMap live, bool activated, bool deactivated) {
        const auto old = std::exchange(live_, std::move(live));
        if (live_text(old, "fields") != live_text(live_, "fields"))
            send_fields();
        if (lcomp::timer_number(old, "live.serial") != lcomp::timer_number(live_, "live.serial"))
            send_command(live_text(live_, "live.command"));
        else if (lcomp::timer_flag(live_, "autoPlay") && (activated || deactivated))
            send_command(activated ? "play" : "clear");
        if (lcomp::timer_number(old, "live.revision") !=
            lcomp::timer_number(live_, "live.revision"))
            reload_when_clear_ = true;
    }

    /// Off air is when nobody sees a page start again. On air, the version that was played goes
    /// on playing.
    void reload_if_clear() {
        if (!reload_when_clear_ || !web_ || !web_ready_)
            return;
        web_->page()->runJavaScript(
            QStringLiteral("graphicState().mode"), [this, generation = generation_](const QVariant& mode) {
                if (generation != generation_ || !reload_when_clear_ ||
                    mode.toString() != QLatin1String("idle"))
                    return;
                reload_when_clear_ = false;
                web_->reload();
            });
    }

    void append_audio(std::span<const float> samples) {
        std::lock_guard lock(audio_mu_);
        audio_pending_.insert(audio_pending_.end(), samples.begin(), samples.end());
        if (audio_pending_.size() > 9600)
            audio_pending_.erase(audio_pending_.begin(), audio_pending_.end() - 9600);
    }

    std::string text(const char* key, const char* fallback = "") const {
        auto it = source_.settings.find(key);
        if (it != source_.settings.end())
            if (const auto* value = std::get_if<std::string>(&it->second))
                return *value;
        return fallback;
    }

    int number(const char* key, int fallback) const {
        auto it = source_.settings.find(key);
        if (it != source_.settings.end())
            if (const auto* value = std::get_if<std::int64_t>(&it->second))
                return static_cast<int>(
                    std::clamp(*value, std::int64_t{-100000}, std::int64_t{100000}));
        return fallback;
    }

    bool flag(const char* key, bool fallback) const {
        auto it = source_.settings.find(key);
        if (it != source_.settings.end())
            if (const auto* value = std::get_if<bool>(&it->second))
                return *value;
        return fallback;
    }

    void publish_planes(lcomp::Picture planes) {
        publish_as(true);
        packed_ = std::move(planes);
        dirty = true;
    }

    void publish(const QImage& image) {
        publish_as(!image.isNull());
        show(image);
    }

    void publish_as(bool valid) {
        packed_.reset();
        valid_ = valid;
        if (valid_ && !active_ && flag("restartOnActivate", true)) {
#ifdef __APPLE__
            native_playing_ = false;
            native_offset_ = 0;
#endif
            if (player_) player_->pause();
            if (alpha_) alpha_->pause();

            if (movie_) movie_->setPaused(true);
        }
    }

    void show(const QImage& image) {
        if (valid_ &&
            (image.width() > 8192 || image.height() > 8192 ||
             static_cast<std::int64_t>(image.width()) * image.height() * 4 > 128 * 1024 * 1024)) {
            qWarning("source frame exceeds image budget");
            valid_ = false;
        }
        if (valid_ && (image.size() == size_ ||
#ifdef _WIN32
                       source_.type == "source.v4l2" || source_.type == "source.blackmagic" ||
                       source_.type == "source.window" || source_.type == "source.game" ||
#endif
                       source_.type == "source.media" || source_.type == "source.playlist" ||
                       source_.type == "source.text")) {
            image_ = image.convertToFormat(QImage::Format_RGBA8888);
            dirty = true;
            return;
        }
        image_ = QImage(size_, QImage::Format_RGBA8888);
        image_.fill(Qt::transparent);
        if (valid_) {
            QPainter painter(&image_);
            painter.setRenderHint(QPainter::SmoothPixmapTransform);
            const auto fit = image.size().scaled(size_, Qt::KeepAspectRatio);
            painter.drawImage(QRect(QPoint((size_.width() - fit.width()) / 2,
                                           (size_.height() - fit.height()) / 2),
                                    fit),
                              image);
        }
        dirty = true;
    }

    void show_slide() {
        if (files_.empty()) {
            publish({});
            return;
        }
        QImageReader reader(files_[index_]);
        const QSize original = reader.size();
        if (!original.isValid() || original.width() > 8192 || original.height() > 8192) {
            publish({});
            return;
        }
        reader.setAutoTransform(true);
        publish(reader.read());
    }

    void media_finished() {
        if (index_ + 1 < files_.size()) {
            ++index_;
            play_file();
        } else if (flag("loop", true)) {
            index_ = 0;
            play_file();
        } else if (flag("clearOnEnd", true))
            publish({});
    }

    qint64 media_position() {
        const auto position = player_->position();
        if (!player_->isPlaying()) {
            media_position_clock_.invalidate();
            return position;
        }
        // Qt publishes position in coarse steps. Interpolate between them so a
        // 30/60 Hz alpha stream does not arrive in 50 ms bursts.
        if (!media_position_clock_.isValid() || position != media_position_) {
            media_position_ = position;
            media_position_clock_.start();
        }
        return position + static_cast<qint64>(static_cast<double>(media_position_clock_.elapsed()) *
                                              player_->playbackRate());
    }

    void play_file() try {
        media_position_clock_.invalidate();
#ifdef __APPLE__
        file_audio_.reset();
#endif
        alpha_.reset();

        movie_.reset();
        if (player_)
            player_->stop();
        if (files_.empty()) {
            publish({});
            return;
        }
        const auto path = files_[index_];
        if (!QFileInfo(path).isFile()) {
            qWarning("media source: file does not exist: %s", qPrintable(path));
            publish({});
            return;
        }
        const auto suffix = QFileInfo(path).suffix().toLower();
        const auto generation = generation_;
        const auto finished = [this, generation] {
            QTimer::singleShot(0, this, [this, generation] {
                if (generation == generation_)
                    media_finished();
            });
        };
        if (suffix == "webp") {
            QImageReader reader(path);
            if (!reader.supportsAnimation() || reader.imageCount() == 1) {
                publish(reader.read());
                return;
            }
            movie_ = std::make_unique<QMovie>(path);
            if (!movie_->isValid()) {
                qWarning("media source: cannot decode WebP");
                publish({});
                return;
            }
            movie_->setSpeed(std::clamp(number("speedPercent", 100), 25, 400));
            connect(movie_.get(), &QMovie::frameChanged, this,
                    [this, first = true, finished](int frame) mutable {
                        if (!first && frame == 0 && !flag("loop", true)) {
                            movie_->stop();
                            finished();
                            return;
                        }
                        first = false;
                        publish(movie_->currentImage());
                    });
            connect(movie_.get(), &QMovie::finished, this, finished);
            connect(movie_.get(), &QMovie::error, this, [this](auto) {
                qWarning("media source: %s", qPrintable(movie_->lastErrorString()));
                movie_->stop();
                publish({});
            });
            movie_->start();
            return;
        }
#ifdef __APPLE__
        if (!allow_player_) { waiting_for_player_ = true; return; }
        waiting_for_player_ = false;
        auto decoded = std::make_unique<AlphaVideo>();
        if (decoded->open(path, false, flag("hardwareDecode", true))) alpha_ = std::move(decoded);
        const double speed = std::clamp(number("speedPercent", 100), 25, 400) / 100.0;
        native_playing_ = true;
        native_offset_ = 0;
        media_position_clock_.start();
        auto position = [this, speed] {
            return static_cast<qint64>(static_cast<double>(native_position()) * speed);
        };
        file_audio_.reset();
        if ((!alpha_ || alpha_->has_audio()) && ldoc::has_audio(source_)) {
            auto audio = std::make_unique<FileAudio>();
            if (!audio->open(path, speed, position, [this](auto samples) { append_audio(samples); },
                             alpha_ ? std::function<void()>{} : finished))
                throw std::runtime_error("Media audio decoder could not open.");
            file_audio_ = std::move(audio);
        }
        // ponytail: decoded and coloured on the card, but copied from one process to the other as
        // NV12. Pass the IOSurface itself when two copies of a frame are too many.
        if (alpha_)
            alpha_->start(speed, position, [this](const QImage& image) { publish(image); }, finished,
                          flag("worker.rawYuv", false)
                              ? [this](lcomp::Picture planes) { publish_planes(std::move(planes)); }
                              : std::function<void(lcomp::Picture)>{});
        else {
            if (!file_audio_) throw std::runtime_error("Media file has no supported audio or video.");
            QImage silence(size_, QImage::Format_RGBA8888);
            silence.fill(Qt::transparent);
            publish(silence);
        }
        return;
#else
        if (suffix == "webm") {
            auto alpha = std::make_unique<AlphaVideo>();
            if (alpha->open(path))
                alpha_ = std::move(alpha);
        }
        const double speed = std::clamp(number("speedPercent", 100), 25, 400) / 100.0;
        if (alpha_ && !alpha_->has_audio()) {
            // Silent alpha needs a clock, not a second media pipeline/device probe.
            media_position_clock_.start();
            alpha_->start(
                speed,
                [this, speed] {
                    return static_cast<qint64>(
                        static_cast<double>(media_position_clock_.elapsed()) * speed);
                },
                [this](const QImage& image) { publish(image); }, finished);
            return;
        }
        if (!allow_player_) {
            waiting_for_player_ = true;
            return;
        }
        waiting_for_player_ = false;
        ensure_player();
        player_->setPlaybackRate(speed);
        player_->setVideoSink(alpha_ ? nullptr : video_.get());

        player_->setSource(QUrl::fromLocalFile(path));
        player_->play();
        if (alpha_)
            alpha_->start(
                player_->playbackRate(), [this] { return media_position(); },
                [this](const QImage& image) { publish(image); }, finished);
#endif
    } catch (const std::exception& error) {
        qWarning("media source: %s", error.what());
        alpha_.reset();

        movie_.reset();
        publish({});
    }

    void ensure_player() {
        if (player_)
            return;
        // Qt caches this policy per process; settings changes restart the worker.
        if (!flag("hardwareDecode", true))
            qputenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES", QByteArray{});
        // QMediaPlayer probes hardware decoders; text and still-image workers need none.
        player_ = std::make_unique<QMediaPlayer>();
        video_ = std::make_unique<QVideoSink>();
        QAudioFormat format;
        format.setSampleRate(48000);
        format.setChannelCount(2);
        format.setSampleFormat(QAudioFormat::Float);
        audio_ = std::make_unique<QAudioBufferOutput>(format);
#ifndef __APPLE__
        player_->setAudioBufferOutput(audio_.get());
#endif
        connect(player_.get(), &QMediaPlayer::tracksChanged, this, [this] {
            const bool alpha = bool(alpha_);
            player_->setActiveVideoTrack(alpha || player_->videoTracks().isEmpty() ? -1 : 0);
        });
        connect(
            audio_.get(), &QAudioBufferOutput::audioBufferReceived, this,
            [this](const QAudioBuffer& buffer) {
                if (!buffer.isValid() || buffer.format().sampleFormat() != QAudioFormat::Float ||
                    buffer.format().channelCount() != 2 || buffer.format().sampleRate() != 48000)
                    return;
                const auto* samples = buffer.constData<float>();
                const auto count = static_cast<std::size_t>(buffer.sampleCount());
                append_audio({samples, count});
            });
        player_->setVideoSink(video_.get());
        connect(video_.get(), &QVideoSink::videoFrameChanged, this, [this](const QVideoFrame& frame) {
            if (frame.isValid())
                publish(frame.toImage());
        });
        connect(player_.get(), &QMediaPlayer::errorOccurred, this,
                [this](auto, const QString& error) {
                    qWarning("media source: %s", qPrintable(error));
                    error_ = error.toStdString();
                    publish({});
                });
        connect(player_.get(), &QMediaPlayer::mediaStatusChanged, this, [this](auto status) {
            const bool alpha = bool(alpha_);
            if (status == QMediaPlayer::EndOfMedia && !alpha && !movie_)
                media_finished();
        });
    }

#ifdef _WIN32
    void configure_capture() {
        camera_watchdog_.stop();
        capture_ = std::make_unique<QMediaCaptureSession>();
        video_ = std::make_unique<QVideoSink>();
        capture_->setVideoSink(video_.get());
        const auto generation = generation_;
        connect(
            video_.get(), &QVideoSink::videoFrameChanged, this,
            [this, generation](const QVideoFrame& frame) {
                if (camera_frame_pending_.exchange(true))
                    return;
                // ponytail: one pending CPU conversion; shared GPU surfaces remove the readback
                // ceiling.
                QMetaObject::invokeMethod(
                    this,
                    [this, generation, frame] {
                        if (generation == generation_) {
                            auto raw = flag("worker.rawYuv", false)
                                           ? CaptureConversion::packed(frame)
                                           : std::nullopt;
                            if (raw) {
                                packed_ = std::move(raw);
                                valid_ = true;
                                if (++received_ == 1)
                                    received_clock_.start();
                                camera_arrival_.restart();
                                error_.clear();
                                dirty = true;
                                camera_frame_pending_ = false;
                                return;
                            }
                            auto image = capture_conversion_.image(frame);
                            if (image.isNull()) {
                                error_ = "Capture device delivered an invalid or unsupported frame";
                                publish({});
                            } else {
                                if (++received_ == 1)
                                    received_clock_.start();
                                camera_arrival_.restart();
                                error_.clear();
                                publish(image);
                            }
                        }
                        camera_frame_pending_ = false;
                    },
                    Qt::QueuedConnection);
            },
            Qt::DirectConnection);
        if (source_.type == "source.window" || source_.type == "source.game") {
            if (!flag("captureConsent", false))
                throw std::runtime_error("Window capture requires consent in source settings");
            const auto identity = QString::fromStdString(text("window"));
            const auto parts = identity.split(':');
            bool handle_valid = false, pid_valid = false;
            const auto handle = reinterpret_cast<HWND>(parts.value(0).toULongLong(&handle_valid));
            const auto pid = parts.value(1).toULong(&pid_valid);
            DWORD owner = 0;
            GetWindowThreadProcessId(handle, &owner);
            wchar_t title[1024]{};
            GetWindowTextW(handle, title, 1024);
            if (!handle_valid || !pid_valid || owner != pid || !IsWindow(handle) || !title[0])
                throw std::runtime_error("Selected window closed; choose it again");
            const auto caption = QString::fromWCharArray(title);
            const auto windows = QWindowCapture::capturableWindows();
            const auto matches =
                std::count_if(windows.begin(), windows.end(),
                              [&](const auto& item) { return item.description() == caption; });
            if (matches != 1)
                throw std::runtime_error(
                    "Window title is ambiguous; give the window a unique title");
            for (qsizetype i = 0; i < windows.size(); ++i) {
                if (caption != windows[i].description())
                    continue;
                window_ = std::make_unique<QWindowCapture>();
                capture_->setWindowCapture(window_.get());
                connect(window_.get(), &QWindowCapture::errorOccurred, this,
                        [this](auto, const QString& message) {
                            error_ = message.toStdString();
                            publish({});
                        });
                window_->setWindow(windows[i]);
                window_->start();
                return;
            }
            throw std::runtime_error("Selected window is unavailable; choose it again");
        }
        const auto resolution = QString::fromStdString(text("resolution", "Auto"));
        const auto parts = resolution.split('x');
        const bool explicit_size = resolution != QLatin1String("Auto");
        bool width_ok = false, height_ok = false;
        const QSize requested(parts.value(0).toInt(&width_ok), parts.value(1).toInt(&height_ok));
        if (explicit_size && (parts.size() != 2 || !width_ok || !height_ok ||
                              requested.width() <= 0 || requested.height() <= 0))
            throw std::runtime_error("Invalid requested capture resolution");
        const auto rate_text = QString::fromStdString(text("frameRate", "Auto"));
        bool explicit_rate = false;
        const double rate = rate_text.toDouble(&explicit_rate);
        if (rate_text != QLatin1String("Auto") &&
            (!explicit_rate || !std::isfinite(rate) || rate <= 0))
            throw std::runtime_error("Invalid requested capture frame rate");
        const auto identity = QByteArray::fromStdString(text("device"));
        for (const auto& device : QMediaDevices::videoInputs()) {
            if (device.id() != identity)
                continue;
            if (source_.type == "source.blackmagic" &&
                !device.description().contains("Blackmagic", Qt::CaseInsensitive) &&
                !device.description().contains("DeckLink", Qt::CaseInsensitive))
                throw std::runtime_error("Select a Blackmagic Windows capture driver");
            QCameraFormat selected;
            const auto format_name = text("videoFormat", "Auto");
            for (const auto& format : device.videoFormats()) {
                if (explicit_size && format.resolution() != requested)
                    continue;
                if (explicit_rate &&
                    (rate < format.minFrameRate() - 0.01 || rate > format.maxFrameRate() + 0.01))
                    continue;
                if (format_name != "Auto" &&
                    format_name !=
                        QVideoFrameFormat::pixelFormatToString(format.pixelFormat()).toStdString())
                    continue;
                // The driver puts its preferred/current mode first. Explicit fields filter it;
                // never replace a requested rate with a nearby unsupported rate.
                selected = format;
                break;
            }
            if (selected.isNull())
                throw std::runtime_error("Device does not support the selected capture mode");
            negotiated_fps_ = selected.maxFrameRate();
            camera_ = std::make_unique<QCamera>(device);
            camera_->setCameraFormat(selected);
            connect(camera_.get(), &QCamera::errorOccurred, this,
                    [this](auto, const QString& message) {
                        error_ = message.toStdString();
                        publish({});
                    });
            capture_->setCamera(camera_.get());
            camera_arrival_.start();
            camera_watchdog_.start(1000);
            camera_->start();
            return;
        }
        throw std::runtime_error("Selected video device is unavailable");
    }
#endif

  public:
    lcomp::CaptureState capture_state() const {
        const auto elapsed = received_clock_.isValid() ? received_clock_.elapsed() : 0;
        return {source_.id, static_cast<std::uint32_t>(negotiated_fps_ * 1000),
                elapsed > 0 ? static_cast<std::uint32_t>((received_ - 1) * 1000000 /
                                                         static_cast<std::uint64_t>(elapsed))
                            : 0,
                error_};
    }
    std::atomic<bool> dirty{true};

    Content() {
        web_frames_.setTimerType(Qt::PreciseTimer);
        web_frames_.setSingleShot(true);
        connect(&web_frames_, &QChronoTimer::timeout, this, [this] {
            const auto now = std::chrono::steady_clock::now();
            web_due_ = std::max(web_due_ + web_period(), now);
            take_web_picture();
        });
        web_idle_.setInterval(250);
        connect(&web_idle_, &QTimer::timeout, this, [this] {
            reload_if_clear();
            if (std::chrono::steady_clock::now() - web_due_ > std::chrono::milliseconds(200))
                take_web_picture();
        });
#ifdef _WIN32
        connect(&camera_watchdog_, &QTimer::timeout, this, [this] {
            if (camera_ && camera_arrival_.isValid() && camera_arrival_.elapsed() > 5000) {
                error_ = "Capture device stopped delivering frames";
                publish({});
            }
        });
#endif
        connect(&countdown_timer_, &QTimer::timeout, this, [this] { draw_text(); });
        connect(&slides_, &QTimer::timeout, this, [this] {
            if (files_.empty())
                return;
            if (index_ + 1 < files_.size())
                ++index_;
            else if (flag("loop", true))
                index_ = 0;
            else {
                slides_.stop();
                return;
            }
            show_slide();
        });
    }

    ~Content() override {
#ifndef _WIN32
        decklink_.reset();
#else
        camera_.reset();
        window_.reset();
        capture_.reset();
#endif
        web_.reset();
        browser_audio_.reset();
#ifndef _WIN32
        browser_sink_.reset();
#endif
    }

    /// Draw a caption giving every digit the same advance, so a clock does not move as its
    /// digits change. Only when the operator ticked "Force fixed-width", and only while the
    /// timer is counting -- an end message has no ticking digits.
    ///
    /// A proportional face draws "1" narrower than "8", and most of the faces actually
    /// installed on a Linux box -- Liberation Sans among them -- carry no `tnum` table to ask
    /// for tabular figures with. So the digits are placed here instead: each one is given the
    /// width of the widest digit in this face and centred in it, while everything that is not
    /// a digit keeps its natural advance. Nothing is required of the font.
    ///
    static void draw_levelled_digits(QPainter& painter, const QRect& box, int flags,
                                       const QString& text) {
        const QFontMetrics metrics = painter.fontMetrics();
        // The same cell the surface was measured with, from the same function, so the drawing
        // cannot be wider than the surface it is drawn into.
        const int cell = lcomp::digit_cell(painter.font());
        int total = 0;
        for (const QChar c : text)
            total += c.isDigit() ? cell : metrics.horizontalAdvance(c);
        const QRect line = metrics.boundingRect(box, flags, text);
        qreal x = (flags & Qt::AlignHCenter) ? box.x() + (box.width() - total) / 2.0
                  : (flags & Qt::AlignRight) ? box.right() - total
                                             : box.x();
        const int baseline = line.y() + metrics.ascent();
        for (const QChar c : text) {
            const int advance = c.isDigit() ? cell : metrics.horizontalAdvance(c);
            // Centred in its cell, so a narrow digit sits where a wide one would rather than
            // hugging the left of the space it was given.
            const qreal inset = c.isDigit() ? (cell - metrics.horizontalAdvance(c)) / 2.0 : 0.0;
            painter.drawText(QPointF(x + inset, baseline), QString(c));
            x += advance;
        }
    }

    void draw_text() {
        const std::int64_t now = countdown_epoch_ + countdown_clock_.elapsed();
        const bool counting = flag("countdown.enabled", false);
        QColor colour(Qt::white);
        auto it = source_.settings.find("color");
        if (it != source_.settings.end())
            if (auto rgba = std::get_if<ldoc::Rgba>(&it->second)) {
                auto bytes = rgba->to_srgb8();
                colour = QColor(bytes[0], bytes[1], bytes[2], bytes[3]);
            }
        if (counting) {
            const auto value = lcomp::countdown(source_.settings, now);
            // A colour rule overrides the source's own colour, which is what makes "red under
            // ten seconds" mean anything. This and the string are the whole of what a countdown
            // changes about a text source -- the face, the size, the spacing and the layout all
            // come from the text source itself.
            if (value.has_colour) {
                const auto bytes = value.colour.to_srgb8();
                colour = QColor(bytes[0], bytes[1], bytes[2], bytes[3]);
            }
            // Skipped only when nothing about the drawing would change. The caption is the
            // usual case -- a timer ticks four times a second and the string changes once --
            // but the fixed-width setting and the colour are part of the picture too, so a
            // toggle that leaves the digits reading the same must still repaint. Keyed on all
            // three rather than the string alone, which is what made Force fixed-width look
            // dead until the next tick that happened to change a digit.
            const auto stamp = value.text + (lcomp::fixed_width_digits(source_.settings,
                                                                       value.ended)
                                                 ? "\x01" : "\x02") +
                               colour.name(QColor::HexArgb).toStdString();
            if (stamp == countdown_last_) return;
            countdown_last_ = stamp;
        }
        // The surface is whatever the laid-out text measures, not a fixed resolution the
        // operator also has to set. A text layer drawn larger than a fixed surface was scaled
        // up, which measured 3.1x softer glyph edges at 4K (4.24 px against 1.35) -- and the
        // softness followed the surface-to-drawn ratio, so it was there at every type size.
        //
        // Measured in `lcomp::text_surface` rather than here, because the shell has to put
        // selection handles around this same rectangle and a second copy of the measurement is
        // a second answer.
        const auto surface = lcomp::text_surface(source_.settings, now);
        const QString drawn = lcomp::text_shown(source_.settings, now);
        const int flags = lcomp::text_flags(source_.settings);
        QImage image(surface.bounds.size(), QImage::Format_RGBA8888);
        image.fill(Qt::transparent);
        QPainter painter(&image);
        painter.setFont(surface.font);
        painter.setPen(colour);
        // Qt's bounding rect can report a left or top bearing, so the drawing origin is offset
        // by it rather than assumed to be zero: a face with a negative left bearing would
        // otherwise have its first glyph clipped by exactly that much.
        const QRect box(-surface.bounds.left(), -surface.bounds.top(), surface.bounds.width(),
                        surface.bounds.height());
        if (surface.fixed_digits)
            draw_levelled_digits(painter, box, flags, drawn);
        else
            painter.drawText(box, flags, drawn);
        painter.end();
        publish(image);
    }

    void activate(bool active) {
        if (active_ == active) return;
        active_ = active;
        if (!flag("restartOnActivate", true)) return;
#ifdef __APPLE__
        native_playing_ = active;
        native_offset_ = 0;
#endif
        if (active) {
            media_position_clock_.start();
            if (player_) player_->play();
            if (alpha_) alpha_->resume();

            if (movie_) movie_->setPaused(false);
        } else {
            media_position_clock_.start();
            if (player_) { player_->pause(); player_->setPosition(0); }
            if (alpha_) alpha_->rewind();

            if (movie_) { movie_->jumpToFrame(0); movie_->setPaused(true); }
        }
    }

    void configure(ldoc::Source source) {
        allow_player_ = lcomp::timer_flag(source.settings, "worker.allowPlayer", true);
        source.settings.erase("worker.allowPlayer");
        const auto restart = lcomp::timer_number(source.settings, "worker.restart");
        source.settings.erase("worker.restart");
        const bool restarted = restart != restart_generation_;
        restart_generation_ = restart;
        bool active = true;
        if (auto it = source.settings.find("worker.active"); it != source.settings.end()) {
            if (const auto* value = std::get_if<bool>(&it->second)) active = *value;
            source.settings.erase(it);
        }
        auto live = lcomp::take_live_settings(source.type, source.settings);
        if (source_.id == source.id && source_.type == source.type &&
            source_.settings == source.settings) {
            const bool was_active = active_;
            activate(active);
            if (source.type == "source.graphic")
                apply_live(std::move(live), active && !was_active, !active && was_active);
            if (waiting_for_player_ && allow_player_) play_file();
            if (restarted) {
#ifdef __APPLE__
                native_playing_ = active_ || !flag("restartOnActivate", true);
                native_offset_ = 0;
#endif
                media_position_clock_.start();
                if (player_) { player_->setPosition(0); if (active_) player_->play(); }
                if (alpha_)
                    alpha_->rewind();

                if (movie_) { movie_->jumpToFrame(0); movie_->setPaused(!active_); }
            }
            return;
        }
        active_ = active;
        waiting_for_player_ = false;
        slides_.stop();
        countdown_timer_.stop();
        countdown_last_.assign(1, '\0');
        countdown_epoch_ = QDateTime::currentMSecsSinceEpoch();
        countdown_clock_.start();
        alpha_.reset();

        movie_.reset();
#ifdef __APPLE__
        file_audio_.reset();
#endif
#ifndef _WIN32
        decklink_.reset();
#else
        camera_.reset();
        window_.reset();
        capture_.reset();
#endif
        ++generation_;
        web_frames_.stop();
        web_idle_.stop();
        web_ready_ = web_painted_ = false;
        web_.reset();
        browser_audio_.reset();
#ifndef _WIN32
        browser_sink_.reset();
#endif
        if (player_)
            player_->stop();
        {
            std::lock_guard lock(audio_mu_);
            audio_pending_.clear();
        }
        error_.clear();
        negotiated_fps_ = 0;
        received_ = 0;
        received_clock_.invalidate();
        source_ = source;
        live_ = std::move(live);
        reload_when_clear_ = false;
        size_ = QSize(number("width", 1920), number("height", 1080));
        if (size_.width() < 1 || size_.height() < 1 || size_.width() > 4096 ||
            size_.height() > 4096)
            throw std::runtime_error("source dimensions must be between 1 and 4096");
        index_ = 0;
        publish({});
        if (source.type == "source.text") {
            draw_text();
            if (flag("countdown.enabled", false)) countdown_timer_.start(100);
#ifndef _WIN32
        } else if (source.type == "source.blackmagic") {
            std::string error;
            const auto generation = generation_;
            decklink_ = Decklink::open(
                number("deviceIndex", 0), text("mode", "HD 1080p60"),
                [this, generation](QImage image) {
                    if (vendor_frame_pending_.exchange(true))
                        return;
                    QMetaObject::invokeMethod(
                        this,
                        [this, generation, image = std::move(image)] {
                            if (generation == generation_)
                                publish(image);
                            vendor_frame_pending_ = false;
                        },
                        Qt::QueuedConnection);
                },
                [this](std::span<const float> pcm) { append_audio(pcm); }, error);
            if (!decklink_)
                throw std::runtime_error(error);
#else
        } else if (source.type == "source.v4l2" || source.type == "source.blackmagic" ||
                   source.type == "source.window" || source.type == "source.game") {
            try {
                configure_capture();
            } catch (const std::exception& e) {
                // Send the actual device/mode failure through CaptureState before supervision
                // retries; exiting here would replace it with the generic "worker exited".
                error_ = e.what();
                publish({});
            }
#endif
        } else if (source.type == "source.browser" || source.type == "source.graphic") {
            const bool graphic = source.type == "source.graphic";
            if (graphic && text("page").empty())
                return; // Nothing chosen yet. A gap, not a fault.
            const QUrl url = graphic ? QUrl::fromLocalFile(QString::fromStdString(text("page")))
                                     : QUrl(QString::fromStdString(text("url")));
            if (!url.isValid() ||
                (url.scheme() != "https" && url.scheme() != "http" && url.scheme() != "file"))
                throw std::runtime_error("browser URL must use http, https or file");
            if (ldoc::has_audio(source)) {
                std::string audio_error;
#ifdef __APPLE__
                // Chromium plays from this process; tap it, silenced locally (Linux: private sink).
                browser_audio_ = munkicast::capture::AudioCapture::open(
                    "process:" + std::to_string(getpid()), false,
                    [this](auto pcm) { append_audio(pcm); }, audio_error);
#elif defined(_WIN32)
                if (QMediaDevices::audioOutputs().isEmpty())
                    audio_error = "Browser playback requires an active Windows audio output";
                else
                    browser_audio_ = munkicast::capture::AudioCapture::open(
                        "process:" + std::to_string(QCoreApplication::applicationPid()), true,
                        [this](auto pcm) { append_audio(pcm); }, audio_error, true);
#else
                const std::string sink = "munkicast_browser_" + std::to_string(getpid());
                browser_sink_ = munkicast::capture::AudioSink::open(sink, audio_error);
                if (browser_sink_) {
                    qputenv("PULSE_SINK", QByteArray::fromStdString(sink));
                    browser_audio_ = munkicast::capture::AudioCapture::open(
                        sink + ".monitor", false, [this](auto pcm) { append_audio(pcm); }, audio_error);
                }
#endif
                if (!browser_audio_) {
                    error_ = "Browser audio: " + audio_error;
                    qWarning("browser audio: %s", audio_error.c_str());
                }
            }
            web_ = std::make_unique<QWebEngineView>();
            web_->setAttribute(Qt::WA_TranslucentBackground, flag("transparentBackground", true));
            web_->setAttribute(Qt::WA_DontShowOnScreen);
            web_->resize(size_);
            web_->page()->setBackgroundColor(flag("transparentBackground", true) ? Qt::transparent
                                                                                 : Qt::black);
            web_->page()->setAudioMuted(!browser_audio_);
            QWebEngineScript css;
            css.setName("source stylesheet");
            css.setInjectionPoint(QWebEngineScript::DocumentReady);
            const QByteArray quoted = QJsonDocument(QJsonArray{QString::fromStdString(text("css"))})
                                          .toJson(QJsonDocument::Compact);
            css.setSourceCode(QStringLiteral("{const "
                                             "s=document.createElement('style');s.textContent=%1[0]"
                                             ";document.head.appendChild(s);}")
                                  .arg(QString::fromUtf8(quoted)));
            web_->page()->scripts().insert(css);
            connect(web_.get(), &QWebEngineView::loadFinished, this, [this](bool ok) {
                web_ready_ = ok;
                if (ok) {
                    if (source_.type == "source.graphic") {
                        send_fields();
                        // A worker started, or started again, while the graphic is meant to be
                        // on air has to put it there.
                        if (live_text(live_, "live.command") == "play" ||
                            (live_text(live_, "live.command").empty() && active_ &&
                             lcomp::timer_flag(live_, "autoPlay")))
                            send_command("play");
                    }
                    web_painted_ = false;
                    await_first_paint(generation_, std::chrono::steady_clock::now() +
                                                       std::chrono::seconds(1));
                    web_idle_.start();
                } else {
                    web_frames_.stop();
                    web_idle_.stop();
                    publish({});
                }
            });
            web_->installEventFilter(this);
            for (auto* child : web_->findChildren<QWidget*>())
                child->installEventFilter(this);
            web_->show();
            web_->load(url);
        } else if (source.type == "source.slideshow") {
            files_ = QString::fromStdString(text("files")).split('\n', Qt::SkipEmptyParts);
            show_slide();
            slides_.start(std::clamp(number("intervalMs", 5000), 100, 100000));
        } else if (source.type == "source.media" || source.type == "source.playlist") {
            files_ = source.type == "source.media"
                         ? QStringList{QString::fromStdString(text("localFile"))}
                         : QString::fromStdString(text("files")).split('\n', Qt::SkipEmptyParts);
            play_file();
        } else
            throw std::runtime_error("unsupported source worker type");
    }

    lcomp::AudioPacket take_audio() {
        std::lock_guard lock(audio_mu_);
        auto samples = std::move(audio_pending_);
        audio_pending_.clear();
        return {source_.id, std::move(samples)};
    }

    lcomp::Picture picture() const {
        if (packed_)
            return *packed_;
        lcomp::Picture out;
        out.width = image_.width();
        out.height = image_.height();
        out.stride = static_cast<std::uint32_t>(out.width) * 4;
        out.status = waiting_for_player_ ? lcomp::PictureStatus::NoProgram
                      : valid_ ? lcomp::PictureStatus::Complete : lcomp::PictureStatus::Partial;
        auto lease = std::make_shared<QImage>(image_);
        out.borrowed = lease->constBits();
        out.owner = std::move(lease);
        return out;
    }
};
} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    if (argc != 2 || !std::string_view(argv[1]).starts_with("--channel-handle="))
        return 2;
    std::uintptr_t value = 0;
    const auto spec = std::string_view(argv[1]).substr(17);
    const auto parsed = std::from_chars(spec.data(), spec.data() + spec.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != spec.data() + spec.size() || !value)
        return 2;
    const auto handle = reinterpret_cast<HANDLE>(value);
    if (!SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0))
        return 2;
#else
    const char* spec = std::getenv("MUNKICAST_CHANNEL_FD");
    int fd = -1;
    if (!spec)
        return 2;
    auto parsed = std::from_chars(spec, spec + std::strlen(spec), fd);
    if (parsed.ec != std::errc{} || *parsed.ptr || fd < 0)
        return 2;
#endif
    // ponytail: Qt 6.12 image conversion uses a separate eight-thread GUI pool
    // per worker. Media sources already have concurrent decoder threads.
    qputenv("QT_NO_GUI_THREADPOOL", "1");
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QTWEBENGINE_CHROMIUM_FLAGS",
            qgetenv("QTWEBENGINE_CHROMIUM_FLAGS") +
                " --disable-gpu --autoplay-policy=no-user-gesture-required"
#ifdef __APPLE__
                // Keep Chromium's audio in this process so the browser-source tap can see it.
                " --disable-features=AudioServiceOutOfProcess"
#endif
            );
#ifdef _WIN32
    qputenv("QT_QPA_FONTDIR", qgetenv("WINDIR") + "/Fonts");
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
#endif
    QApplication app(argc, argv);
    QImageReader::setAllocationLimit(128);
    Content content;
    std::thread transport([&] {
        try {
            auto result = lcomp::serve_preview(
#ifdef _WIN32
                lipc::Channel{lipc::Resource{handle}}, {}, {},
#else
                lipc::Channel{lipc::Fd{fd}}, {}, {},
#endif
                [&] { return content.dirty.exchange(false); },
                [&](const ldoc::Project& project, const ldoc::Id&, std::uint32_t, lcomp::Picture*,
                    bool, std::chrono::steady_clock::time_point) {
                    lcomp::Picture frame;
                    std::string error;
                    QMetaObject::invokeMethod(
                        &content,
                        [&] {
                            try {
                                if (project.sources.size() != 1)
                                    throw std::runtime_error("worker requires one source");
                                content.configure(project.sources.front());
                                frame = content.picture();
                            } catch (const std::exception& e) {
                                error = e.what();
                            }
                        },
                        Qt::BlockingQueuedConnection);
                    if (!error.empty())
                        throw std::runtime_error(error);
                    return frame;
                },
                {},
                [&] {
                    lcomp::AudioPacket packet;
                    QMetaObject::invokeMethod(
                        &content, [&] { packet = content.take_audio(); },
                        Qt::BlockingQueuedConnection);
                    return packet;
                },
                {},
                [&] {
                    lcomp::CaptureState state;
                    QMetaObject::invokeMethod(
                        &content, [&] { state = content.capture_state(); },
                        Qt::BlockingQueuedConnection);
                    return std::vector{state};
                });
            if (!result)
                qWarning("source worker: %s", result.error().c_str());
        } catch (const std::exception& e) {
            qWarning("source worker: %s", e.what());
        }
        QMetaObject::invokeMethod(&app, &QCoreApplication::quit, Qt::QueuedConnection);
    });
    app.exec();
    transport.join();
}
