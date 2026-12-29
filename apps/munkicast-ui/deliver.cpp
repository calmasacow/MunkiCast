// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "deliver.hpp"

#include "editpaint.hpp"

#include <QFile>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <lcut/gpu.hpp>
#include <lencode/hardware.hpp>
#include <lcut/media.hpp>
#include <lcut/mix.hpp>
#include <lcut/render.hpp>
#include <ldoc/json.hpp>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace munkicast::ui {

namespace {

constexpr int kRate = 48000;

/// Set by a signal, read between frames: a cancelled export takes its working files with it.
volatile std::sig_atomic_t g_stop = 0;

/// Whether the export is to be given up. Windows has no signal to send a program without a
/// window, so there the studio writes to its standard input instead.
bool stopping() {
#ifdef _WIN32
    DWORD waiting = 0;
    if (PeekNamedPipe(GetStdHandle(STD_INPUT_HANDLE), nullptr, 0, nullptr, &waiting, nullptr) &&
        waiting > 0)
        g_stop = 1;
#endif
    return g_stop != 0;
}

/// What ffmpeg is to encode the picture with.
struct Picture {
    QString encoder; ///< "h264_nvenc". Empty for the processor.
    /// VAAPI only: the card, and what this chip's encoder has to be asked for with.
    QStringList device, options;
};

QStringList vaapi_device(const encode::Gpu& card) {
    return {"-init_hw_device",
            QStringLiteral("vaapi=va:%1,driver=%2")
                .arg(QString::fromStdString(card.node), QString::fromStdString(card.driver)),
            "-filter_hw_device", "va"};
}

bool encodes_a_frame(const QStringList& before, const QStringList& after) {
    QProcess probe;
    probe.start(QStringLiteral("ffmpeg"),
                QStringList{"-v", "quiet"} + before +
                    QStringList{"-f", "lavfi", "-i", "color=s=640x360:d=0.1:r=30"} + after +
                    QStringList{"-f", "null", "-"});
    return probe.waitForFinished(8000) && probe.exitStatus() == QProcess::NormalExit &&
           probe.exitCode() == 0;
}

/// The Intel or AMD card at `address`, or the first that works.
std::optional<Picture> on_vaapi(const QString& codec, const QString& address) {
    for (const auto& card : encode::gpus()) {
        if (card.driver.empty() ||
            (!address.isEmpty() && address != QString::fromStdString(card.address)))
            continue;
        const QString encoder = codec + QStringLiteral("_vaapi");
        // Newer Intel chips only have the fixed-function encoder, and it has to be asked for.
        for (const QStringList& options : {QStringList{}, QStringList{"-low_power", "1"}})
            if (encodes_a_frame(vaapi_device(card), QStringList{"-vf", "format=nv12,hwupload",
                                                                "-c:v", encoder} + options))
                return Picture{encoder, vaapi_device(card), options};
    }
    return std::nullopt;
}

/// Nothing when the one that was asked for is not to be had.
std::optional<Picture> picture_encoder(const QString& format, const QString& wanted) {
    if (format == QLatin1String("prores"))
        return Picture{card_encoder(QStringLiteral("prores")), {}, {}};
    if (format == QLatin1String("audio") || wanted == QLatin1String("software"))
        return Picture{};
    const QString codec = format == QLatin1String("h264") ? QStringLiteral("h264")
                                                          : QStringLiteral("hevc");
    if (wanted.startsWith(QLatin1String("vaapi")))
        return on_vaapi(codec, wanted.section(QLatin1Char('/'), 1));
    if (!wanted.isEmpty()) {
        const QString encoder = codec + QLatin1Char('_') + wanted;
        return gpu_encodes(encoder) ? std::optional<Picture>{{encoder, {}, {}}} : std::nullopt;
    }
    if (const QString best = card_encoder(codec); !best.isEmpty())
        return Picture{best, {}, {}};
    return on_vaapi(codec, {}).value_or(Picture{});
}

QStringList encoder_args(const QString& format, const Picture& picture, const QString& destination) {
    const bool h264 = format == QLatin1String("h264");
    const bool h265 = format == QLatin1String("h265");
    const QString& gpu = picture.encoder;
    QStringList args;
    if (h264 || h265) {
        if (gpu.endsWith(QLatin1String("_videotoolbox")))
            args << "-c:v" << gpu << "-q:v" << "70";
        else if (gpu.endsWith(QLatin1String("_qsv")))
            // Finer than NVIDIA's numbers: here is where it measured as good as x264 at 18.
            args << "-c:v" << gpu << "-global_quality:v" << (h264 ? "16" : "18");
        else if (gpu.endsWith(QLatin1String("_vaapi")))
            // Measured the same way on a UHD 630: as good as x264 at 18 and x265 at 20.
            args << QStringList{"-c:v", gpu} << picture.options << "-rc_mode" << "CQP"
                 << "-global_quality:v" << "18";
        else if (gpu.endsWith(QLatin1String("_amf")))
            args << "-c:v" << gpu << "-quality" << "quality" << "-rc" << "cqp" << "-qp_i" << "18"
                 << "-qp_p" << "20";
        else if (!gpu.isEmpty())
            args << "-c:v" << gpu << "-preset" << "p6" << "-rc" << "vbr" << "-cq"
                 << (h264 ? "19" : "21") << "-b:v" << "0";
        else
            args << "-c:v" << (h264 ? "libx264" : "libx265") << "-preset" << "medium" << "-crf"
                 << (h264 ? "18" : "20");
        if (h265)
            args << "-tag:v" << "hvc1";
        args << "-c:a" << "aac" << "-b:a" << "320k" << "-movflags" << "+faststart" << "-f" << "mp4";
    } else if (format == QLatin1String("prores")) {
        args << "-c:v" << (gpu.isEmpty() ? QStringLiteral("prores_ks") : gpu) << "-profile:v" << "3";
        if (gpu.isEmpty())
            args << "-vendor" << "apl0";
        args << "-c:a" << "pcm_s24le" << "-f" << "mov";
    } else {
        args << "-vn" << "-c:a" << "pcm_s24le" << "-f" << "wav";
    }
    return args << destination;
}

int fail(const QString& why) {
    std::fprintf(stderr, "export: %s\n", qPrintable(why));
    return 1;
}

} // namespace

bool gpu_encodes(const QString& encoder) {
    return encodes_a_frame(
        {}, QStringList{"-c:v", encoder} +
                // Quality by number is how it will be asked, which Intel Macs refuse.
                (encoder.endsWith(QLatin1String("_videotoolbox")) &&
                         !encoder.startsWith(QLatin1String("prores"))
                     ? QStringList{"-q:v", "60"}
                     : QStringList{}));
}

QString card_encoder(const QString& codec) {
    static QHash<QString, QString> known;
    if (const auto it = known.constFind(codec); it != known.constEnd())
        return *it;
#ifdef __APPLE__
    const QStringList kinds{"_videotoolbox"};
#else
    // None has ProRes. The others come after, and are what is left when NVIDIA's driver is older
    // than the FFmpeg asking it.
    // ponytail: VAAPI needs a device named, so exports ask for it themselves and proxies go to
    // the processor on a Linux machine without NVIDIA. Give `on_card` a device to change that.
    const QStringList kinds{"_nvenc", "_qsv", "_amf"};
#endif
    for (const QString& kind : kinds)
        if (gpu_encodes(codec + kind))
            return known[codec] = codec + kind;
    return known[codec] = QString{};
}

const std::vector<DeliveryFormat>& delivery_formats() {
    static const std::vector<DeliveryFormat> all{{"h264", "H.264 Master", "mp4"},
                                                 {"h265", "H.265 Master", "mp4"},
                                                 {"prores", "ProRes 422 HQ", "mov"},
                                                 {"audio", "Audio Only", "wav"}};
    return all;
}

const DeliveryFormat* delivery_format(const QString& id) {
    for (const DeliveryFormat& f : delivery_formats())
        if (id == QLatin1String(f.id))
            return &f;
    return nullptr;
}

QByteArray Delivery::json() const {
    QJsonObject inside;
    for (const auto& [path, t] : nested)
        inside.insert(QString::fromStdString(path),
                      QString::fromStdString(ldoc::timeline_to_json(t)));
    return QJsonDocument(QJsonObject{{QStringLiteral("timeline"),
                                      QString::fromStdString(ldoc::timeline_to_json(timeline))},
                                     {QStringLiteral("nested"), inside},
                                     {QStringLiteral("format"), format},
                                     {QStringLiteral("encoder"), encoder},
                                     {QStringLiteral("width"), width},
                                     {QStringLiteral("height"), height},
                                     {QStringLiteral("in"), qint64(in)},
                                     {QStringLiteral("out"), qint64(out)},
                                     {QStringLiteral("destination"), destination}})
        .toJson(QJsonDocument::Compact);
}

std::unique_ptr<Delivery> Delivery::from(const QByteArray& json, QString* error) {
    const QJsonObject plan = QJsonDocument::fromJson(json).object();
    auto made = std::make_unique<Delivery>();
    auto main = ldoc::timeline_from_json(plan[QStringLiteral("timeline")].toString().toStdString());
    if (!main) {
        *error = QString::fromStdString(main.error());
        return nullptr;
    }
    made->timeline = std::move(main->document);
    const QJsonObject inside = plan[QStringLiteral("nested")].toObject();
    for (auto it = inside.begin(); it != inside.end(); ++it)
        if (auto t = ldoc::timeline_from_json(it.value().toString().toStdString()))
            made->nested.emplace(it.key().toStdString(), std::move(t->document));
    made->format = plan[QStringLiteral("format")].toString();
    made->encoder = plan[QStringLiteral("encoder")].toString();
    made->width = plan[QStringLiteral("width")].toInt();
    made->height = plan[QStringLiteral("height")].toInt();
    made->in = plan[QStringLiteral("in")].toInteger();
    made->out = plan[QStringLiteral("out")].toInteger();
    made->destination = plan[QStringLiteral("destination")].toString();
    return made;
}

double Delivery::seconds() const {
    const ldoc::Frame end = out > 0 ? out : timeline.duration();
    return double(std::max<ldoc::Frame>(0, end - in)) / std::max(1.0, timeline.fps.hz());
}

bool is_delivery(int argc, char** argv) {
    return argc > 1 && std::string_view{argv[1]} == "--deliver";
}

int run_delivery(int argc, char** argv) {
    // For the fonts and the painter a title is drawn with. No window is ever made.
    qputenv("QT_QPA_PLATFORM", "offscreen");
#ifdef _WIN32
    qputenv("QT_QPA_FONTDIR", qgetenv("WINDIR") + "/Fonts");
#endif
    const QGuiApplication app(argc, argv);
    if (argc < 3)
        return fail(QStringLiteral("nothing to export was given"));
    std::signal(SIGTERM, [](int) { g_stop = 1; });
    std::signal(SIGINT, [](int) { g_stop = 1; });
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif

    QFile file(QString::fromLocal8Bit(argv[2]));
    if (!file.open(QIODevice::ReadOnly))
        return fail(QStringLiteral("the plan could not be read"));
    QString why;
    const auto plan = Delivery::from(file.readAll(), &why);
    if (!plan)
        return fail(why);

    const ldoc::Timeline& t = plan->timeline;
    const ldoc::Frame first = std::max<ldoc::Frame>(0, plan->in);
    const ldoc::Frame end = plan->out > 0 ? std::min(plan->out, t.duration()) : t.duration();
    if (end <= first)
        return fail(QStringLiteral("there is nothing between those frames"));
    const bool picture = plan->format != QLatin1String("audio");
    // Even, both ways: half of the colour goes with every other pixel.
    const int w = (plan->width > 0 ? plan->width : t.width) & ~1;
    const int h = (plan->height > 0 ? plan->height : t.height) & ~1;
    const double fps = t.fps.hz();

    std::map<std::string, std::shared_ptr<const ldoc::Timeline>> inside;
    for (const auto& [path, timeline] : plan->nested)
        inside.emplace(path, std::make_shared<const ldoc::Timeline>(timeline));
    lcut::MediaReader media;
    EditPainter painter;
    lcut::Sources sources;
    sources.media = [&](const std::string& path, double seconds, int bw, int bh) {
        return media.frame(path, seconds, bw, bh);
    };
    sources.drawn = [&](const ldoc::Clip& clip, ldoc::Frame into, int bw, int bh) {
        return painter.draw(clip, into, fps, bw, bh);
    };
    sources.nested = [&](const std::string& path) -> std::shared_ptr<const ldoc::Timeline> {
        const auto it = inside.find(path);
        return it == inside.end() ? nullptr : it->second;
    };

    // The sound first, whole, into a file beside the export. ffmpeg wants both streams at once
    // and there is one standard input.
    const QString sound = plan->destination + QStringLiteral(".pcm");
    const auto tidy = [&](int code) {
        QFile::remove(sound);
        return code;
    };
    const auto say = [&](double share) {
        // The sound is a small part of the work and is not worth a bar of its own.
        std::printf("out_time_ms=%lld\n",
                    static_cast<long long>(share * plan->seconds() * 1'000'000.0));
        std::fflush(stdout);
    };
    {
        QFile out(sound);
        if (!out.open(QIODevice::WriteOnly))
            return fail(QStringLiteral("%1 could not be written").arg(sound));
        lcut::Mixer mixer;
        std::vector<float> block(std::size_t(lcut::Mixer::kBlock) * 2);
        const auto total = std::int64_t(std::llround(double(end - first) / fps * kRate));
        for (std::int64_t at = 0; at < total; at += lcut::Mixer::kBlock) {
            if (stopping())
                return tidy(2);
            mixer.mix(t, double(first) + double(at) * fps / kRate, fps / kRate, block, media,
                      sources);
            for (float& v : block)
                v = std::clamp(v, -1.0F, 1.0F);
            const qint64 bytes =
                std::min<std::int64_t>(lcut::Mixer::kBlock, total - at) * 2 * qint64(sizeof(float));
            if (out.write(reinterpret_cast<const char*>(block.data()), bytes) != bytes)
                return tidy(fail(QStringLiteral("the disk is full")));
            if (!picture && at % kRate == 0)
                say(double(at) / double(total));
        }
    }

    const bool prores = plan->format == QLatin1String("prores");
    const auto with = picture_encoder(plan->format, plan->encoder);
    if (!with)
        return tidy(fail(QStringLiteral("the chosen video encoder does not open on this computer")));
    // What to leave with, or nothing when the card gave up part way.
    const auto encode = [&](const std::shared_ptr<lcut::Gpu>& gpu) -> std::optional<int> {
        lcut::MediaReader reader(gpu);
        sources.media = [&](const std::string& path, double seconds, int bw, int bh) {
            return reader.frame(path, seconds, bw, bh);
        };
        QStringList args = QStringList{"-hide_banner", "-v", "error", "-y"} + with->device;
        if (picture)
            args << "-f" << "rawvideo" << "-pix_fmt"
                 << (!gpu     ? "rgba"
                     : prores ? "yuv422p10le"
                              : "nv12")
                 << "-s" << QStringLiteral("%1x%2").arg(w).arg(h) << "-r"
                 << QStringLiteral("%1/%2").arg(t.fps.num).arg(t.fps.den) << "-i" << "pipe:0";
        args << "-f" << "f32le" << "-ar" << QString::number(kRate) << "-ac" << "2" << "-i" << sound;
        if (picture)
            // Said in full. Left to itself ffmpeg makes the colours the way standard definition
            // did, and labels them with nothing.
            args << "-vf"
                 << QString(gpu ? QStringLiteral(
                               "setparams=range=tv:color_primaries=bt709:color_trc=bt709:"
                               "colorspace=bt709")
                         : QStringLiteral("scale=in_range=pc:out_range=tv:out_color_matrix=bt709,"
                                          "format=%1")
                               .arg(prores ? QStringLiteral("yuv422p10le")
                                    : with->device.isEmpty() ? QStringLiteral("yuv420p")
                                                             : QStringLiteral("nv12"))) +
                        (with->device.isEmpty() ? QString{} : QStringLiteral(",hwupload"))
                 << "-color_primaries" << "bt709" << "-color_trc" << "bt709" << "-colorspace"
                 << "bt709"
                 << "-color_range" << "tv";
        args << encoder_args(plan->format, *with, plan->destination);

        QProcess encoder;
        encoder.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        encoder.start(QStringLiteral("ffmpeg"), args);
        if (!encoder.waitForStarted(10000))
            return tidy(fail(QStringLiteral("ffmpeg could not be started")));

        if (picture) {
            const std::vector<std::uint8_t> black(std::size_t(w) * std::size_t(h) * 4, 0);
            for (ldoc::Frame at = first; at < end; ++at) {
                if (stopping() || encoder.state() != QProcess::Running)
                    break;
                reader.next_picture();
                const auto made = lcut::render(t, at, w, h, sources, {.gpu = gpu.get()});
                const std::span<const std::uint8_t> bytes =
                    !made ? std::span<const std::uint8_t>(black)
                    : gpu ? gpu->wire(*made,
                                      prores ? lcut::Gpu::Wire::Yuv422p10 : lcut::Gpu::Wire::Nv12)
                          : std::span<const std::uint8_t>(made->px);
                if (gpu && gpu->failed()) {
                    encoder.kill();
                    encoder.waitForFinished(3000);
                    return std::nullopt;
                }
                encoder.write(reinterpret_cast<const char*>(bytes.data()), qint64(bytes.size()));
                // No more than a frame or two waiting: a picture is thirty megabytes at UHD.
                while (encoder.bytesToWrite() > qint64(bytes.size()) &&
                       encoder.state() == QProcess::Running)
                    if (!encoder.waitForBytesWritten(1000) && stopping())
                        break;
                say(double(at + 1 - first) / double(end - first));
            }
            while (encoder.bytesToWrite() > 0 && encoder.state() == QProcess::Running && !stopping())
                encoder.waitForBytesWritten(1000);
        }
        if (stopping()) {
            encoder.kill();
            encoder.waitForFinished(3000);
            return tidy(2);
        }
        encoder.closeWriteChannel();
        encoder.waitForFinished(-1);
        const bool good = encoder.exitStatus() == QProcess::NormalExit && encoder.exitCode() == 0;
        if (good)
            say(1.0);
        return tidy(good ? 0 : fail(QStringLiteral("ffmpeg stopped before the end")));
    };
    // The card makes the pictures and turns them into what the encoder takes, a third of the
    // bytes. If it gives up, the whole of it is done again without.
    const auto card = picture && w % 4 == 0 && h % 2 == 0 ? lcut::Gpu::open() : nullptr;
    if (card)
        if (const auto code = encode(card))
            return *code;
    return encode(nullptr).value_or(1);
}

} // namespace munkicast::ui
