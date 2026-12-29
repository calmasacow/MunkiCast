// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "audio_sources.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <future>
#include <lcomp/composite.hpp>
#include <lcomp/preview.hpp>
#include <lcore/log.hpp>
#include <ldoc/document.hpp>
#include <lencode/encoder.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <objbase.h>
#endif

/// Every encoder that is running, and the recordings, stream and replay buffer they feed.
///
/// Destinations that name the same video and audio encodes share one encoder. Others get their
/// own, each on its own thread with its own short queue, so an encoder that cannot keep up costs
/// itself frames and nobody else.
///
/// Video and audio are stamped off one clock -- the wall clock at the first frame -- because
/// ADR-0017 does not care which clock the muxer is given, only that there is exactly one.
///
/// Used from the render thread only.
class Recorder {
  public:
    explicit Recorder(AudioSources& audio) : audio_(audio) {}

    ~Recorder() {
        const auto error = stop_all();
        if (!error.empty())
            lc::error("Recording did not close cleanly: {}", error);
    }

    [[nodiscard]] bool running() const { return !runs_.empty(); }

    /// The compositor's Vulkan device UUID, so NVENC opens on the same GPU and reads its frames
    /// in place. Zero (or unset) keeps system-memory frames.
    std::function<std::array<std::uint8_t, 16>()> gpu_uuid;
#ifdef _WIN32
    std::function<ID3D11Device*()> d3d11_device;
#endif

    /// Whether a canvas is being encoded, and so has to be composited at full size as well as
    /// preview size.
    [[nodiscard]] bool wants(const ldoc::Id& canvas) const {
        return std::ranges::any_of(runs_, [&](const auto& run) { return run->canvas == canvas; });
    }

    /// What the encoders on a canvas want to be handed, each request once. Asked before every
    /// frame, so also where an encoder finds out that its canvas has been removed.
    [[nodiscard]] std::vector<lcomp::EncoderInput> inputs(const ldoc::Id& canvas,
                                                          const ldoc::Project& project) {
        for (const auto& run : runs_)
            if (!run->failed() && !project.canvas(run->canvas))
                run->say({run->fail("Output stopped because its canvas was removed."), {}});
        std::vector<lcomp::EncoderInput> all;
        for (const auto& run : runs_)
            if (run->canvas == canvas && run->open &&
                std::ranges::none_of(all, [&](const auto& i) { return i.same_request(run->input); }))
                all.push_back(run->input);
        return all;
    }

    lcomp::RecordState control(const lcomp::RecordRequest& request, const ldoc::Project& project) {
        using lcomp::RecordOperation;
        if (request.operation == RecordOperation::ReplaySave) {
            auto* run = run_of(Kind::Replay);
            auto error = run ? run->ask(alone(),
                                        [path = request.path](Run& r) {
                                            std::string why;
                                            munkicast::encode::encoder_save_replay(*r.encoder, path,
                                                                                   why);
                                            return why;
                                        },
                                        request.path)
                             : std::string{"Start the replay buffer first."};
            auto state = status(error);
            if (!error.empty())
                state.clip_path = request.path;
            return state;
        }
        if (request.operation == RecordOperation::ReplayStop) {
            auto* run = run_of(Kind::Replay);
            if (run && run->counters().replay.saving)
                return status("Wait for the replay clip to finish saving.");
            return status(run ? stop_sink(*run, Kind::Replay, ldoc::Id::nil()) : std::string{});
        }
        if (!request.start) {
            if (request.encode.is_nil() && request.output.is_nil())
                return status(stop_all());
            // A recording may be named by its encode alone (ADR-0029), or by its destination.
            for (const auto& run : runs_)
                for (const auto& sink : run->sinks())
                    if (sink.kind != Kind::Replay &&
                        (request.output.is_nil()
                             ? sink.kind == Kind::File && run->encode == request.encode
                             : sink.id == request.output))
                        return status(stop_sink(*run, sink.kind, sink.id));
            return status(request.output.is_nil() ? std::string{}
                                                  : std::string{"That destination is not running."});
        }

        const ldoc::Encode* encode = project.encode(request.encode);
        if (!encode)
            return status("that encode is not in this project");
        const ldoc::Canvas* canvas = project.canvas(encode->canvas);
        if (!canvas)
            return status(std::format("encode '{}' has no canvas to record", encode->name));

        const ldoc::Output* destination = nullptr;
        for (const auto& o : project.outputs) {
            if ((!request.output.is_nil() && o.id == request.output) ||
                (request.output.is_nil() && o.encode == encode->id &&
                 o.destination.kind == ldoc::DestinationKind::File)) {
                destination = &o;
                break;
            }
        }
        const bool replay = request.operation == RecordOperation::ReplayStart;
        if (replay &&
            (!destination || destination->destination.kind != ldoc::DestinationKind::Replay ||
             !destination->enabled || destination->encode != encode->id))
            return status("Enable a connected Replay destination first.");
        const bool file =
            destination && destination->destination.kind == ldoc::DestinationKind::File;
        if (file && destination->encode != encode->id)
            return status("Connect the File destination to this encode first.");
        const bool streaming = !replay && !file && !request.output.is_nil();
        if (streaming &&
            (!destination || !destination->enabled || destination->encode != encode->id ||
             (destination->destination.kind != ldoc::DestinationKind::Rtmp &&
              destination->destination.kind != ldoc::DestinationKind::Rtmps)))
            return status("Choose an armed RTMP or RTMPS destination.");
        const bool network =
            request.path.starts_with("rtmp://") || request.path.starts_with("rtmps://");
        if (network != streaming)
            return status("The output address does not match its destination.");
        const ldoc::AudioEncode* audio = destination && destination->audio_encode
                                             ? project.audio_encode(*destination->audio_encode)
                                             : nullptr;
        // Legacy recording callers without a file destination use the first audio route.
        if (!destination && !streaming)
            for (const auto& o : project.outputs)
                if (o.encode == encode->id && o.audio_encode) {
                    audio = project.audio_encode(*o.audio_encode);
                    break;
                }
        if (streaming && (encode->encoder.codec != "h264" || !audio || audio->codec != "aac" ||
                          !project.bus(audio->bus)))
            return status("Basic RTMP needs H.264 video and a connected AAC audio encoder.");
        ldoc::AudioEncode silent;
        silent.bitrate_kbps = 0;

        auto cfg = munkicast::encode::runtime_config(*encode, audio ? *audio : silent, *canvas,
                                                    request.path);
        if (gpu_uuid)
            cfg.gpu_uuid = gpu_uuid();
#ifdef _WIN32
        if (d3d11_device)
            cfg.d3d11_device = d3d11_device();
#endif
        if (!audio) {
            cfg.audio_channels = 0; // no audio stream at all, rather than a silent one
            cfg.audio_bitrate = 0;
        }

        const Kind kind = replay ? Kind::Replay : streaming ? Kind::Stream : Kind::File;
        // A recording started without a destination is attributed to its encode, which is then
        // the most specific thing there is.
        const Sink sink{kind, request.output.is_nil() ? request.encode : request.output};
        for (const auto& run : runs_)
            for (const auto& other : run->sinks())
                if (other.kind == kind && (kind != Kind::File || other.id == sink.id))
                    return status("That destination is already running.");

        const auto open_replay =
            replay ? std::function<std::string(Run&)>{[seconds = destination->destination
                                                                     .replay_seconds,
                                                       megabytes = destination->destination
                                                                       .replay_memory_mb](Run& r) {
                std::string why;
                munkicast::encode::encoder_set_replay(
                    *r.encoder, seconds, static_cast<std::uint64_t>(megabytes) * 1048576, why);
                return why;
            }}
                   : std::function<std::string(Run&)>{};

        const auto audio_id = audio ? audio->id : ldoc::Id::nil();
        const auto shared = std::ranges::find_if(runs_, [&](const auto& run) {
            return run->encode == encode->id && run->audio == audio_id && !run->failed();
        });
        if (shared != runs_.end()) {
            Run& run = **shared;
            run.add(sink);
            const auto error = run.ask(alone(), [=, path = request.path](Run& r) {
                std::string why;
                if (open_replay)
                    why = open_replay(r);
                else if (const auto slot =
                             munkicast::encode::encoder_add_output(*r.encoder, path, why))
                    r.opened.push_back({sink, *slot});
                if (!why.empty())
                    r.drop(sink);
                return why;
            });
            return status(error);
        }

        auto run = std::make_unique<Run>();
        run->name = encode->name;
        run->encode = encode->id;
        run->audio = audio_id;
        run->canvas = canvas->id;
        run->width = cfg.source_width;
        run->height = cfg.source_height;
        run->rate = static_cast<double>(cfg.fps_num) / cfg.fps_den;
        if (audio)
            run->tap = audio_.tap(audio->bus);
        run->add(sink);
        // Opening takes a tenth of a second or more. Alone there is no picture to hold up, and
        // the answer can say what went wrong; beside a running output it must not wait.
        const bool wait = runs_.empty();
        runs_.push_back(std::move(run));
        Run& started = *runs_.back();
        started.start();
        const auto error = started.ask(wait, [cfg = std::move(cfg), open_replay, sink](Run& r) {
            std::string why;
            r.encoder = munkicast::encode::encoder_open(cfg, why);
            if (!r.encoder)
                return r.fail(why.empty() ? std::string{"the encoder would not open"} : why);
            if (open_replay)
                if (why = open_replay(r); !why.empty())
                    return r.fail(why);
            if (sink.kind != Kind::Replay)
                r.opened.push_back({sink, 0});
            using Input = lcomp::EncoderInput::Kind;
            r.input.kind = munkicast::encode::encoder_takes_device_frames(*r.encoder) ? Input::Device
                           : munkicast::encode::encoder_is_nv12(*r.encoder)           ? Input::Host
                                                                                      : Input::Rgba;
            r.input.width = static_cast<std::int32_t>(cfg.width);
            r.input.height = static_cast<std::int32_t>(cfg.height);
            r.input.filter = cfg.rescale_filter == "bilinear"  ? 1
                             : cfg.rescale_filter == "lanczos" ? 3
                                                               : 2;
            r.open = true;
            return std::string{};
        });
        if (!error.empty()) {
            runs_.pop_back();
            return status(error);
        }
        lc::info("{} {}", streaming ? "streaming" : replay ? "buffering" : "recording",
                 encode->name);
        return status({});
    }

    /// One composited frame; report a failed output back over the preview channel.
    std::optional<lcomp::RecordState> frame(const ldoc::Id& canvas, const lcomp::Picture& picture,
                                            std::chrono::steady_clock::time_point frame_time) {
        std::shared_ptr<const lcomp::Picture> pixels;
        for (const auto& run : runs_)
            if (run->canvas == canvas && run->open && !run->failed())
                offer(*run, picture, frame_time, pixels);

        for (auto at = runs_.begin(); at != runs_.end();) {
            take_events(**at);
            if ((*at)->failed()) {
                (*at)->join();
                take_events(**at);
                at = runs_.erase(at);
            } else
                ++at;
        }
        std::erase_if(closing_, [&](const auto& run) {
            const bool done = run->finished;
            if (done)
                run->join();
            take_events(*run);
            return done;
        });
        std::string error, clip;
        // A saved clip is answered on its own; anything else can share one message.
        while (!events_.empty() && clip.empty()) {
            auto event = std::move(events_.front());
            events_.pop_front();
            clip = std::move(event.clip);
            if (!event.error.empty())
                error += (error.empty() ? "" : " ") + event.error;
        }
        auto state = status(error);
        state.clip_path = clip;
        state.control_reply = false;
        return state;
    }

  private:
    enum class Kind { File, Stream, Replay };

    struct Sink {
        Kind kind;
        /// The document destination this was started for.
        ldoc::Id id;

        [[nodiscard]] bool same(const Sink& o) const { return kind == o.kind && id == o.id; }
    };

    /// A destination whose file or connection is open, and the encoder's own number for it. One
    /// that has only been asked for is not here yet, and must not be taken for one that failed.
    struct Opened {
        Sink sink;
        std::size_t slot;
    };

    struct Event {
        std::string error, clip;
    };

    struct Counters {
        std::uint64_t frames = 0, missed = 0, encode_lag = 0, bytes = 0;
        munkicast::encode::ReplayStats replay;
    };

    /// A frame as its encoder will read it, and the sound that goes with it.
    struct Item {
        lcomp::EncoderInput input;
        std::shared_ptr<const lcomp::Picture> pixels;
#ifdef _WIN32
        std::shared_ptr<const munkicast::capture::D3d11Frame> windows_frame;
#endif
#ifdef __APPLE__
        std::shared_ptr<__CVBuffer> apple_nv12;
#endif
        std::int64_t pts = 0;
        std::vector<float> samples;
        std::chrono::steady_clock::time_point scheduled;
    };

    /// One encoder on its own thread. Only that thread touches `encoder`; the members above it
    /// are set before the thread starts or belong to the render thread, and the rest is locked.
    struct Run {
        std::string name;
        ldoc::Id encode = ldoc::Id::nil(), audio = ldoc::Id::nil(), canvas = ldoc::Id::nil();
        std::uint32_t width = 0, height = 0;
        double rate = 60;
        std::shared_ptr<AudioSources::Tap> tap;
        std::optional<std::chrono::steady_clock::time_point> started;
        std::int64_t origin = -1, last_slot = -1;
        std::uint64_t refused = 0;

        std::atomic<bool> open = false, finished = false;
        lcomp::EncoderInput input; ///< Written once, before `open`.
        munkicast::encode::EncoderPtr encoder;
        std::vector<Opened> opened; ///< The encoder's thread only, like `encoder`.

        Run() = default;
        Run(const Run&) = delete;
        Run& operator=(const Run&) = delete;
        ~Run() { join(); }

        void start() {
            thread_ = std::thread([this] {
#ifdef _WIN32
                const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
                work();
#ifdef _WIN32
                if (SUCCEEDED(com))
                    CoUninitialize();
#endif
                finished = true;
            });
        }

        /// Do something to the encoder in its turn. Waiting returns what went wrong; otherwise it
        /// arrives as an event, with `clip` naming the replay clip it was about.
        std::string ask(bool wait, std::function<std::string(Run&)> job, std::string clip = {}) {
            auto answer = std::make_shared<std::promise<std::string>>();
            auto result = answer->get_future();
            {
                std::lock_guard lock(mu_);
                if (closing_ || failed_)
                    return "That output is closing.";
                queue_.emplace_back([=, job = std::move(job)](Run& r) {
                    auto why = r.failed() ? std::string{"That output has stopped."} : job(r);
                    r.count(false);
                    if (!wait && !why.empty())
                        r.say({why, clip});
                    answer->set_value(std::move(why));
                });
            }
            wake_.notify_one();
            return wait ? result.get() : std::string{};
        }

        /// False when the queue is full: the encoder is behind, and this frame is its loss.
        bool offer(Item item) {
            {
                std::lock_guard lock(mu_);
                if (frames_queued_ >= kMaxQueued || closing_ || failed_)
                    return false;
                ++frames_queued_;
                queue_.emplace_back([item = std::make_shared<Item>(std::move(item))](Run& r) mutable {
                    r.encode_one(*item);
                    item.reset();
                    std::lock_guard lock(r.mu_);
                    --r.frames_queued_;
                });
            }
            wake_.notify_one();
            return true;
        }

        /// Encode what is queued, close every file and end the thread.
        void close(std::vector<float> samples, std::int64_t pts) {
            {
                std::lock_guard lock(mu_);
                if (closing_)
                    return;
                closing_ = true;
                last_samples_ = std::move(samples);
                last_pts_ = pts;
            }
            wake_.notify_one();
        }

        void join() {
            if (!thread_.joinable())
                return;
            close({}, 0);
            thread_.join();
        }

        [[nodiscard]] bool failed() const {
            std::lock_guard lock(mu_);
            return failed_;
        }
        [[nodiscard]] std::vector<Sink> sinks() const {
            std::lock_guard lock(mu_);
            return sinks_;
        }
        [[nodiscard]] Counters counters() const {
            std::lock_guard lock(mu_);
            return counters_;
        }
        [[nodiscard]] std::vector<Event> events() {
            std::lock_guard lock(mu_);
            return std::exchange(events_, {});
        }
        void miss(std::uint64_t frames, std::uint64_t behind) {
            std::lock_guard lock(mu_);
            counters_.missed += frames;
            counters_.encode_lag += behind;
        }
        void add(const Sink& sink) {
            std::lock_guard lock(mu_);
            sinks_.push_back(sink);
        }
        void drop(const Sink& sink) {
            std::lock_guard lock(mu_);
            std::erase_if(sinks_, [&](const auto& s) { return s.same(sink); });
        }
        void say(Event event) {
            std::lock_guard lock(mu_);
            events_.push_back(std::move(event));
        }
        /// Nothing more will be encoded; what is on disk is closed as it is.
        std::string fail(std::string why) {
            open = false;
            {
                std::lock_guard lock(mu_);
                failed_ = true;
                sinks_.clear();
            }
            wake_.notify_one();
            return why;
        }

      private:
        // ponytail: a fixed few frames of slack. An eighth of a second at 60 rides out a hiccup;
        // more would only put off saying that the encoder is too slow.
        static constexpr int kMaxQueued = 8;

        void work() {
            for (;;) {
                std::function<void(Run&)> next;
                {
                    std::unique_lock lock(mu_);
                    wake_.wait(lock, [&] { return !queue_.empty() || closing_ || failed_; });
                    if (queue_.empty())
                        break;
                    next = std::move(queue_.front());
                    queue_.pop_front();
                }
                next(*this);
            }
            finish();
        }

        void finish() {
            if (!encoder)
                return;
            std::string error;
            if (!last_samples_.empty())
                (void)munkicast::encode::encoder_audio(
                    *encoder, last_samples_.data(),
                    static_cast<std::uint32_t>(last_samples_.size() / 2), last_pts_, error);
            std::string closing;
            if (!munkicast::encode::encoder_finish(*encoder, closing))
                error += (error.empty() ? "" : " ") + closing;
            encoder.reset();
            if (!error.empty())
                say({error, {}});
        }

        bool submit(Item& item, std::string& error) {
            namespace enc = munkicast::encode;
#ifdef _WIN32
            if (item.windows_frame && enc::encoder_takes_device_frames(*encoder))
                return enc::encoder_video_d3d11(*encoder, item.windows_frame, item.pts, error);
#endif
#ifdef __APPLE__
            if (item.apple_nv12)
                return enc::encoder_video_apple(*encoder, item.apple_nv12.get(), item.apple_nv12,
                                                item.pts, error);
#endif
            if (const auto& gpu = item.input.device)
                return enc::encoder_video_device(*encoder, gpu->fd, gpu->size, gpu->id, gpu->pitch,
                                                 gpu, item.pts, error);
            if (const auto& host = item.input.host) {
                const auto stride = static_cast<int>(item.input.stride);
                return enc::encoder_video_nv12(
                    *encoder, host->data(), stride,
                    host->data() + std::size_t{item.input.stride} *
                                       static_cast<std::size_t>(item.input.height),
                    stride, item.pts, error, host);
            }
            return enc::encoder_video(*encoder, item.pixels->read_from(), item.pixels->stride,
                                      item.pts, error);
        }

        void encode_one(Item& item) {
            if (!encoder || failed())
                return;
            namespace enc = munkicast::encode;
            const auto begin = std::chrono::steady_clock::now();
            std::string error;
            const bool encoded = submit(item, error);
            if (error.empty() && !item.samples.empty())
                enc::encoder_audio(*encoder, item.samples.data(),
                                   static_cast<std::uint32_t>(item.samples.size() / 2), item.pts,
                                   error);
            const auto& stats = enc::encoder_stats(*encoder);
            if (static const bool bench = std::getenv("MUNKICAST_BENCHMARK") != nullptr;
                bench && error.empty() && !stats.video_encode_ms.empty()) {
                const double convert = stats.convert_ms.empty() ? 0.0 : stats.convert_ms.back();
                std::fprintf(
                    stderr,
                    "OUTPUT_ENCODE sample_ns=%lld convert_ms=%.3f codec_ms=%.3f other_ms=%.3f\n",
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               item.scheduled.time_since_epoch())
                                               .count()),
                    convert, stats.video_encode_ms.back(),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                              begin)
                            .count() -
                        convert - stats.video_encode_ms.back());
            }
            if (!error.empty()) {
                say({fail(error), {}});
                return;
            }
            // A destination can fail on its own: a full disk, a dropped connection.
            std::erase_if(opened, [&](const auto& o) {
                if (enc::encoder_output_active(*encoder, o.slot))
                    return false;
                say({enc::encoder_output_error(*encoder, o.slot), {}});
                drop(o.sink);
                return true;
            });
            if (auto saved = enc::encoder_poll_replay(*encoder))
                say({saved->error, saved->path});
            count(encoded);
            if (sinks().empty())
                fail({});
        }

        /// Publish where the encoder stands.
        void count(bool encoded) {
            if (!encoder)
                return;
            const auto& stats = munkicast::encode::encoder_stats(*encoder);
            const auto replay = munkicast::encode::encoder_replay_stats(*encoder);
            std::lock_guard lock(mu_);
            counters_.frames += encoded;
            // Video and audio together: what a destination row means by "sent" is everything
            // that went down the wire, not the video track alone.
            counters_.bytes = stats.video_bytes + stats.audio_bytes;
            counters_.replay = replay;
        }

        mutable std::mutex mu_;
        std::condition_variable wake_;
        std::deque<std::function<void(Run&)>> queue_;
        int frames_queued_ = 0;
        bool closing_ = false, failed_ = false;
        std::vector<float> last_samples_;
        std::int64_t last_pts_ = 0;
        std::vector<Sink> sinks_;
        std::vector<Event> events_;
        Counters counters_;
        std::thread thread_;
    };

    /// Whether answering can wait for the encoder: with another output running it cannot, because
    /// that one's pictures come from this thread.
    [[nodiscard]] bool alone() const { return runs_.size() == 1; }

    [[nodiscard]] Run* run_of(Kind kind) const {
        for (const auto& run : runs_)
            for (const auto& sink : run->sinks())
                if (sink.kind == kind)
                    return run.get();
        return nullptr;
    }

    void offer(Run& run, const lcomp::Picture& picture,
               std::chrono::steady_clock::time_point frame_time,
               std::shared_ptr<const lcomp::Picture>& pixels) {
        if (picture.width != static_cast<std::int32_t>(run.width) ||
            picture.height != static_cast<std::int32_t>(run.height)) {
            run.say({run.fail("Output stopped because the canvas size changed."), {}});
            return;
        }
        Item item;
        const auto made = std::ranges::find_if(picture.encoder_inputs, [&](const auto& input) {
            return input.same_request(run.input) && (input.device || input.host);
        });
        bool ready = made != picture.encoder_inputs.end();
        if (ready)
            item.input = *made;
#ifdef _WIN32
        if (!ready && run.input.kind == lcomp::EncoderInput::Kind::Device && picture.windows_frame) {
            item.windows_frame = picture.windows_frame;
            ready = true;
        }
#endif
#ifdef __APPLE__
        if (!ready && run.input.kind == lcomp::EncoderInput::Kind::Device && picture.apple_nv12) {
            item.apple_nv12 = picture.apple_nv12;
            ready = true;
        }
#endif
        const bool has_pixels =
            picture.read_from() && (picture.borrowed || !picture.pixels.empty());
        if (!ready && !has_pixels) {
            // One that opened while this frame was being drawn was not asked for. Any later one is
            // a frame that should have been here.
            if (run.last_slot >= 0)
                run.say({run.fail("Output stopped because the rendered frame is unavailable."), {}});
            return;
        }
        if (!run.started) {
            run.started = frame_time;
            if (run.tap) // Sound from before the first picture belongs to nothing.
                (void)audio_.drain(*run.tap);
        }
        item.pts =
            std::chrono::duration_cast<std::chrono::nanoseconds>(frame_time - *run.started).count();
        item.scheduled = frame_time;
        // Match the encoder time base; early ticks must not submit duplicate timestamps.
        if (run.origin < 0)
            run.origin = item.pts;
        const auto slot =
            std::llround(static_cast<double>(item.pts - run.origin) * run.rate / 1e9);
        if (slot <= run.last_slot)
            return;
        if (!ready) {
            if (!pixels) {
                // The renderer draws the next frame into this one's storage. Copied once however
                // many encoders want it, and not at all when somebody else already owns it.
                auto copy = std::make_shared<lcomp::Picture>();
                copy->width = picture.width;
                copy->height = picture.height;
                copy->stride = picture.stride;
                if (picture.borrowed && picture.owner) {
                    copy->borrowed = picture.borrowed;
                    copy->owner = picture.owner;
                } else
                    copy->pixels.assign(picture.read_from(),
                                        picture.read_from() +
                                            std::size_t{picture.stride} *
                                                static_cast<std::size_t>(picture.height));
                pixels = std::move(copy);
            }
            item.pixels = pixels;
        }
        if (run.tap)
            item.samples = audio_.drain(*run.tap);
        if (auto samples = item.samples; !run.offer(std::move(item))) {
            ++run.refused;
            // The picture is lost; the sound is not, or every later word would be early.
            if (run.tap)
                audio_.give_back(*run.tap, std::move(samples));
            return;
        }
        const auto gap = static_cast<std::uint64_t>(slot - run.last_slot - 1);
        if (gap)
            run.miss(gap, std::min(gap, run.refused));
        run.refused = 0;
        run.last_slot = slot;
    }

    void take_events(Run& run) {
        for (auto& event : run.events()) {
            if (!event.error.empty())
                lc::error("{}: {}", run.name, event.error);
            events_.push_back(std::move(event));
        }
    }

    /// Stop one destination, and its encoder with it when nothing else uses that.
    std::string stop_sink(Run& run, Kind kind, const ldoc::Id& id) {
        const auto sinks = run.sinks();
        const auto found = std::ranges::find_if(
            sinks, [&](const auto& s) { return s.kind == kind && (id.is_nil() || s.id == id); });
        if (found == sinks.end())
            return {};
        if (sinks.size() == 1) {
            if (alone())
                return stop_all();
            begin_close(run);
            const auto at =
                std::ranges::find_if(runs_, [&](const auto& r) { return r.get() == &run; });
            closing_.push_back(std::move(*at));
            runs_.erase(at);
            return {};
        }
        run.drop(*found);
        return run.ask(alone(), [sink = *found](Run& r) {
            std::string why;
            if (sink.kind == Kind::Replay)
                munkicast::encode::encoder_set_replay(*r.encoder, 0, 0, why);
            else if (const auto o = std::ranges::find_if(
                         r.opened, [&](const auto& open) { return open.sink.same(sink); });
                     o != r.opened.end()) {
                munkicast::encode::encoder_remove_output(*r.encoder, o->slot, why);
                r.opened.erase(o);
            }
            return why;
        });
    }

    void begin_close(Run& run) {
        run.close(run.tap ? audio_.drain(*run.tap) : std::vector<float>{},
                  run.started ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - *run.started)
                                    .count()
                              : 0);
    }

    /// Flush and close everything, even after a failure. Returns what went wrong.
    std::string stop_all() {
        for (const auto& run : runs_)
            begin_close(*run);
        std::string error;
        for (auto* list : {&closing_, &runs_}) {
            for (const auto& run : *list) {
                run->join();
                take_events(*run);
            }
            list->clear();
        }
        for (const auto& event : std::exchange(events_, {}))
            if (!event.error.empty())
                error += (error.empty() ? "" : " ") + event.error;
        return error;
    }

    lcomp::RecordState status(const std::string& error) {
        lcomp::RecordState state;
        state.running = running();
        state.error = error;
        const Run* shown = nullptr;
        Kind shown_kind = Kind::Replay;
        for (const auto& run : runs_) {
            const auto counters = run->counters();
            for (const auto& sink : run->sinks()) {
                (sink.kind == Kind::Stream ? state.streaming
                 : sink.kind == Kind::File ? state.recording
                                           : state.replay) = true;
                if (sink.kind == Kind::Replay) {
                    state.replay = !run->open || counters.replay.active;
                    state.replay_saving = counters.replay.saving;
                    state.replay_bytes = counters.replay.bytes;
                    state.replay_duration_ms = counters.replay.duration_ms;
                }
                state.outputs.push_back({sink.id, counters.frames, counters.missed,
                                         counters.encode_lag, counters.bytes});
                // The live destination is the one an operator is watching.
                const auto rank = [](Kind k) {
                    return k == Kind::Stream ? 2 : k == Kind::File ? 1 : 0;
                };
                if (!shown || rank(sink.kind) > rank(shown_kind)) {
                    shown = run.get();
                    shown_kind = sink.kind;
                    state.output = sink.id;
                    state.frames = counters.frames;
                    state.missed = counters.missed;
                    state.encode_lag = counters.encode_lag;
                    state.bytes = counters.bytes;
                }
            }
        }
        // What the last output came to stays readable after it has stopped.
        if (shown)
            last_ = {state.frames, state.missed, state.encode_lag, state.bytes, {}};
        else {
            state.frames = last_.frames;
            state.missed = last_.missed;
            state.encode_lag = last_.encode_lag;
            state.bytes = last_.bytes;
        }
        return state;
    }

    AudioSources& audio_;
    std::vector<std::unique_ptr<Run>> runs_;
    /// Stopped, and writing out what they still hold while the others carry on.
    std::vector<std::unique_ptr<Run>> closing_;
    std::deque<Event> events_;
    Counters last_;
};
