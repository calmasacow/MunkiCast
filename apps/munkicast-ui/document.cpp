// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "document.hpp"
#include "deliver.hpp"

#ifdef _WIN32
#include "credentials_win32.hpp"
#elif defined(__APPLE__)
#include "credentials_macos.hpp"
#endif

#include "assetcache.hpp"
#include "lcomp/composite.hpp"
#include "ldoc/command.hpp"
#include "preferences.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFontDatabase>
#include <lcomp/text_metrics.hpp>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QThreadPool>
#include <QTransform>
#include <QUrl>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <functional>
#include <lcapture/audio.hpp>
#include <lcapture/screen.hpp>
#include <lcapture/video.hpp>
#include <lcomp/countdown.hpp>
#include <lcomp/filters.hpp>
#include <lcore/log.hpp>
#include <lencode/hardware.hpp>
#include <lcut/media.hpp>
#include <numeric>
#include <set>
#include <span>
#include <unordered_set>

namespace munkicast::ui {
namespace {

std::filesystem::path g_project_dir;

QString qstr(const std::string& s) { return QString::fromStdString(s); }

std::string to_std(const QString& s) {
    const QByteArray b = s.toUtf8();
    return std::string{b.constData(), static_cast<std::size_t>(b.size())};
}

QString id_str(const ldoc::Id& id) { return QString::fromStdString(id.to_string()); }

std::optional<ldoc::Id> parse_id(const QString& s) {
    return ldoc::Id::parse(to_std(s));
}

/// A node's kind as a string for QML. Since the format bump this is simply the format's own
/// word: `to_string` says "source" where it used to say "layer" (ADR-0028).
QString kind_str(ldoc::NodeKind k) {
    const auto s = ldoc::to_string(k);
    return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size()));
}

QString node_display_name(const ldoc::Project& project, const ldoc::Node& node) {
    if (const auto* placed = std::get_if<ldoc::SourceData>(&node.data))
        if (placed->source)
            if (const auto* source = project.source(*placed->source))
                return qstr(source->name);
    return qstr(node.name);
}

/// Recorders have not always had an arming switch. A project from before says nothing about them,
/// and there every one records, as it did then; `arming_said` writes that down.
constexpr const char* kRecordersArmed = "recorders.arming";

bool armed(const ldoc::Project& p, const ldoc::Output& o) {
    return o.enabled || (o.destination.kind == ldoc::DestinationKind::File &&
                         !p.settings.extra.contains(kRecordersArmed));
}

std::vector<ldoc::Command> arming_said(const ldoc::Project& p) {
    std::vector<ldoc::Command> steps;
    if (p.settings.extra.contains(kRecordersArmed))
        return steps;
    for (ldoc::Output o : p.outputs)
        if (o.destination.kind == ldoc::DestinationKind::File && !o.enabled) {
            o.enabled = true;
            steps.push_back(ldoc::SetOutput{std::move(o)});
        }
    auto settings = p.settings;
    settings.extra[kRecordersArmed] = true;
    steps.push_back(ldoc::SetProjectSettings{std::move(settings)});
    return steps;
}

/// Where a new card goes on the Encoder Flow page: under the lowest one in its column. One that
/// was never given a place is drawn by its number, and counts from there.
ldoc::Vec2 below_encoders(const ldoc::Project& p) {
    ldoc::Vec2 at{400.0, 60.0};
    double row = 0;
    const auto past = [&](const ldoc::Vec2& taken) {
        const double y = taken == ldoc::Vec2{} ? 60.0 + 170.0 * row : taken.y;
        at.y = std::max(at.y, y + 170.0);
        ++row;
    };
    for (const auto& e : p.encodes) past(e.position);
    for (const auto& e : p.audio_encodes) past(e.position);
    if (!p.encodes.empty() && p.encodes.back().position != ldoc::Vec2{})
        at.x = p.encodes.back().position.x;
    return at;
}

ldoc::Vec2 below_outputs(const ldoc::Project& p) {
    ldoc::Vec2 at{760.0, 60.0};
    double row = 0;
    for (const auto& o : p.outputs) {
        const double y = o.position == ldoc::Vec2{} ? 60.0 + 170.0 * row : o.position.y;
        at.y = std::max(at.y, y + 170.0);
        ++row;
    }
    if (!p.outputs.empty() && p.outputs.back().position != ldoc::Vec2{})
        at.x = p.outputs.back().position.x;
    return at;
}

/// "60000/1001", as the Preferences window keeps a frame rate.
ldoc::Fps preferred_rate(const char* key) {
    const QString rate = preference(key).toString();
    return {rate.section('/', 0, 0).toInt(), rate.section('/', 1).toInt()};
}

} // namespace

ldoc::Project Document::studioProject(std::string name) {
    auto p = ldoc::make_default_project(std::move(name));
    auto& canvas = p.canvases.front();
    canvas.width = preference("canvasWidth").toInt();
    canvas.height = preference("canvasHeight").toInt();
    canvas.fps = preferred_rate("canvasRate");
    auto encode = Document::defaultEncode(p.canvases.front());
    encode.name = "Main Output";
    ldoc::Output destination;
    destination.id = ldoc::Id::generate();
    destination.name = "Main";
    destination.encode = encode.id;
#ifdef _WIN32
    destination.name = "Recording";
    destination.destination.kind = ldoc::DestinationKind::File;
    ldoc::AudioEncode audio;
    audio.id = ldoc::Id::generate();
    audio.name = "AAC Program";
    audio.bus = p.buses.front().id;
    audio.bitrate_kbps = preference("audioKbps").toInt();
    destination.audio_encode = audio.id;
    p.audio_encodes.push_back(audio);
#endif
    p.encodes.push_back(std::move(encode));
    p.outputs.push_back(std::move(destination));
    return p;
}

void Document::configure(std::filesystem::path project_dir) {
    g_project_dir = std::move(project_dir);
}

Document* Document::create(QQmlEngine*, QJSEngine*) { return new Document; }

Document::Document(QObject* parent) : QObject(parent) {
    connect(this, &Document::changed, this, &Document::problemsChanged);
    connect(this, &Document::outputKeySaveFinished, &connectors_, &Connectors::keySaved);
    connect(&connectors_, &Connectors::authorized, this,
            [this](const QString& id, const QString& service, const QString& project,
                   const QString& url, const QString& key) {
        if (id_str(session_->project().id) != project ||
            outputEncoderSettings(id).value("service").toString() != service) return;
        const auto kind = url.startsWith("rtmps://") ? QStringLiteral("rtmps") : QStringLiteral("rtmp");
        setOutputDestination(id, kind, url);
        saveOutputKey(id, key);
    });
    connect(this, &Document::changed, this, [this] {
        if (!connectors_.busy()) return;
        const auto settings = outputEncoderSettings(connectors_.target());
        if (settings.isEmpty()) connectors_.cancel();
    });
    if (g_project_dir.empty()) {
        session_ = lsession::LocalSession::in_memory(studioProject("Untitled"));
    } else {
        std::error_code ec;
        auto opened = std::filesystem::exists(g_project_dir / "project.json", ec)
                          ? lsession::LocalSession::open(g_project_dir)
                          : lsession::LocalSession::create(
                                studioProject(
                                    g_project_dir.stem().string().empty()
                                        ? "Untitled"
                                        : g_project_dir.stem().string()),
                                g_project_dir);
        if (opened) {
            session_ = std::move(*opened);
        } else {
            // Falling back to an unsaved document rather than refusing to start: the operator
            // can still work, and a shell that will not open because of one project is a shell
            // they cannot use to fix it.
            session_ = lsession::LocalSession::in_memory(studioProject("Untitled"));
            QMetaObject::invokeMethod(
                this,
                [this, why = qstr(opened.error())] {
                    emit notice(QStringLiteral("Could not open the project: %1").arg(why));
                },
                Qt::QueuedConnection);
        }
    }

    session_->set_notice_handler([this](ldoc::Severity, const std::string& text) {
        emit notice(qstr(text));
    });
    session_->subscribe([this](const lsession::Change&) { rebuild(); });

    // Saving is debounced rather than on every command: a rename is one keystroke at a time, and
    // an fsync per keystroke is both slow and pointless when the journal already has it durably.
    autosave_.setSingleShot(true);
    connect(&autosave_, &QTimer::timeout, this, [this] {
        if (session_->dirty() && !session_->path().empty() && !live_)
            saveInBackground();
    });

    countdown_actions_.setInterval(100);
    connect(&countdown_actions_, &QTimer::timeout, this, [this] {
        QStringList ended;
        for (const auto& source : session_->project().sources)
            if (source.type == "source.text" &&
                lcomp::timer_flag(source.settings, "countdown.enabled") &&
                lcomp::timer_flag(source.settings, "countdown.running") &&
                lcomp::countdown(source.settings, QDateTime::currentMSecsSinceEpoch()).ended)
                ended << id_str(source.id);
        for (const auto& id : ended) controlCountdown(id, "finish");
    });
    countdown_actions_.start();

    // Which scene each canvas starts on is settled by rebuild(), which does it per canvas and
    // has to anyway -- a canvas can gain its first scene at any time.
    rebuild();
    loadProfiles();
    initCollections();
}

Document::~Document() = default;

// ---- reading --------------------------------------------------------------------------------

QString Document::projectName() const { return qstr(session_->project().name); }

QString Document::projectDirectory() const {
    return session_->path().empty() ? QString{}
                                    : QString::fromStdString(session_->path().string());
}

QString Document::projectPath() const {
    return session_->path().empty() ? QStringLiteral("(unsaved)")
                                    : qstr(session_->path().string());
}

bool Document::dirty() const { return session_->dirty(); }
int Document::revision() const { return static_cast<int>(session_->revision()); }
bool Document::canUndo() const { return session_->can_undo(); }
bool Document::canRedo() const { return session_->can_redo(); }
QString Document::undoDescription() const { return qstr(session_->undo_description()); }
QString Document::redoDescription() const { return qstr(session_->redo_description()); }

bool Document::mediaPresent(const std::string& path) const {
    const auto known = media_files_.find(path);
    if (known == media_files_.end() || known->second.good.hasExpired()) {
        media_wanted_.insert(path);
        lookForMedia();
    }
    return known == media_files_.end() || known->second.present;
}

void Document::lookForMedia() const {
    if (looking_for_media_ || media_wanted_.empty())
        return;
    looking_for_media_ = true;
    // Queued, so that one look takes every path the caller is about to ask for.
    QTimer::singleShot(0, this, [this] {
        QThreadPool::globalInstance()->start(
            [wanted = std::exchange(media_wanted_, {}), self = QPointer(this)] {
                std::map<std::string, bool> found;
                for (const auto& path : wanted) {
                    std::error_code ec;
                    found[path] = std::filesystem::is_regular_file(path, ec);
                }
                QMetaObject::invokeMethod(
                    qApp,
                    [found, self] {
                        if (!self)
                            return;
                        bool moved = false;
                        for (const auto& [path, present] : found) {
                            const auto known = self->media_files_.find(path);
                            moved |= present !=
                                     (known == self->media_files_.end() || known->second.present);
                            self->media_files_[path] = {present, QDeadlineTimer(2000)};
                            self->media_wanted_.erase(path);
                        }
                        self->looking_for_media_ = false;
                        if (moved)
                            emit const_cast<Document*>(self.data())->problemsChanged();
                        self->lookForMedia();
                    },
                    Qt::QueuedConnection);
            });
    });
}

namespace {
QString encoder_device(const ldoc::Encode& e) {
    const auto it = e.encoder.extra.find("encoder.device");
    const auto* text = it == e.encoder.extra.end() ? nullptr : std::get_if<std::string>(&it->second);
    return text ? qstr(*text) : QString{};
}
} // namespace

std::vector<Document::ProblemLine> Document::problemLines() const {
    // A count in the message is not part of the key, so a scene hidden for having three sources
    // stays hidden with four. What it is about is, so another scene still gets its warning.
    static const QRegularExpression count(QStringLiteral("(?<= )\\d+(?= )"));
    std::vector<ProblemLine> out;
    for (const ldoc::Problem& p :
         session_->problems([this](const std::string& path) { return mediaPresent(path); })) {
        const QString text =
            QStringLiteral("%1: %2").arg(p.severity == ldoc::Severity::Error
                                             ? QStringLiteral("error")
                                             : QStringLiteral("warning"),
                                         qstr(p.message));
        const QString about = qstr(session_->project().id.to_string() + p.subject.to_string());
        const QString key = QString::fromLatin1(
            QCryptographicHash::hash((about + QString(text).remove(count)).toUtf8(),
                                     QCryptographicHash::Sha1)
                .toHex());
        out.push_back({text, key, hidden_for_now_.contains(key) || problem_hidden(key)});
    }
    // A project from another computer may ask for a card that is not in this one.
    for (const auto& e : session_->project().encodes) {
        const QString codec = qstr(e.encoder.codec), kind = qstr(e.encoder.implementation);
#ifdef _WIN32
        const bool usual = kind == "mediafoundation" && encoder_device(e).isEmpty();
#else
        const bool usual = kind == "x264";
#endif
        // Asking wakes every video driver there is, so not for the one that needs none.
        if (usual || !encoderFor(codec, kind, encoder_device(e)).isEmpty() || !encodersKnown())
            continue;
        const QString text =
            tr("error: '%1' encodes with %2, which this computer does not have. Choose another "
               "video encoder on the Encoder Flow page.")
                .arg(qstr(e.name), encoderTitle(codec, kind));
        const QString key = QString::fromLatin1(
            QCryptographicHash::hash((id_str(e.id) + codec + kind).toUtf8(),
                                     QCryptographicHash::Sha1)
                .toHex());
        out.push_back({text, key, hidden_for_now_.contains(key) || problem_hidden(key)});
    }
    // More than the service a destination streams to says it takes. It may well work, so it is only
    // said. Hiding it holds for that service, whatever the bitrate becomes.
    for (const auto& o : session_->project().outputs) {
        if (o.destination.service.empty())
            continue;
        const auto service = Connectors::service(qstr(o.destination.service));
        const auto say = [&](int sent, int most, const char* kind, const QString& what) {
            if (most <= 0 || sent <= most)
                return;
            const QString text = tr("warning: '%1' sends %2 kbps of %3, and %4 recommends %5 at most.")
                                     .arg(qstr(o.name)).arg(sent)
                                     .arg(what, service["title"].toString()).arg(most);
            const QString key = QString::fromLatin1(
                QCryptographicHash::hash((id_str(o.id) + qstr(o.destination.service) + kind).toUtf8(),
                                         QCryptographicHash::Sha1)
                    .toHex());
            out.push_back({text, key, hidden_for_now_.contains(key) || problem_hidden(key)});
        };
        const auto* video = session_->project().encode(o.encode);
        // The other two aim at a quality, and have no bitrate to go by.
        if (video && (video->encoder.rate_control == "cbr" || video->encoder.rate_control == "vbr"))
            say(video->encoder.bitrate_kbps, service["maxVideoKbps"].toInt(), "video", tr("video"));
        if (const auto* audio = o.audio_encode ? session_->project().audio_encode(*o.audio_encode) : nullptr)
            say(audio->bitrate_kbps, service["maxAudioKbps"].toInt(), "audio", tr("audio"));
    }
    return out;
}

QStringList Document::problems() const {
    QStringList out;
    for (const auto& line : problemLines())
        if (!line.hidden)
            out << line.text;
    return out;
}

int Document::hiddenProblems() const {
    return static_cast<int>(std::ranges::count_if(problemLines(), &ProblemLine::hidden));
}

void Document::hideProblem(const QString& text, bool always) {
    QStringList keys;
    for (const auto& line : problemLines())
        if (line.text == text)
            keys << line.key;
    if (!always)
        hidden_for_now_.insert(keys.begin(), keys.end());
    else if (!set_problems_hidden(keys, true))
        emit notice(tr("Could not save the preferences, so the problem stays on the list"));
    emit problemsChanged();
}

void Document::showHiddenProblems() {
    QStringList keys;
    for (const auto& line : problemLines())
        if (line.hidden) {
            keys << line.key;
            hidden_for_now_.erase(line.key);
        }
    if (!set_problems_hidden(keys, false))
        emit notice(tr("Could not save the preferences, so some problems stay hidden"));
    emit problemsChanged();
}

QString Document::monitoringOutput() const {
    const auto& extra = session_->project().settings.extra;
    const auto found = extra.find("audio.monitor.output");
    if (found != extra.end()) {
        if (const auto* value = std::get_if<std::string>(&found->second);
            value && !value->empty() && value->size() <= 1024 &&
            value->find('\0') == std::string::npos &&
            (*value == "none" || *value == "default" ||
             (value->starts_with("sink:") && value->size() > 5)))
            return qstr(*value);
    }
    return QStringLiteral("none");
}

QVariantMap Document::monitoringOutputChoices() const {
    QStringList choices{QStringLiteral("none"), QStringLiteral("default")};
    QVariantMap labels{{"none", tr("None")}, {"default", tr("System default")}};
    std::string error;
    for (const auto& device : munkicast::capture::list_audio_sinks(error)) {
        const auto id = QStringLiteral("sink:") + qstr(device.id);
        choices.append(id);
        labels[id] = qstr(device.name);
    }
    const auto current = monitoringOutput();
    if (!choices.contains(current)) {
        choices.append(current);
        labels[current] = tr("Unavailable (%1)").arg(current);
    }
    return {{"choices", choices}, {"choiceLabels", labels}, {"error", qstr(error)}};
}

void Document::setMonitoringOutput(const QString& output) {
    if (output == monitoringOutput())
        return;
    const auto available = monitoringOutputChoices().value("choices").toStringList();
    if (!available.contains(output) || output.isEmpty() || output.size() > 1024 ||
        output.contains(QChar::Null))
        return;
    auto settings = session_->project().settings;
    settings.extra["audio.monitor.output"] = to_std(output);
    run(ldoc::SetProjectSettings{std::move(settings)});
}

QStringList Document::blendModes() const {
    QStringList out;
    for (const auto i :
         {ldoc::BlendMode::Normal, ldoc::BlendMode::LinearDodge, ldoc::BlendMode::Subtract,
          ldoc::BlendMode::Screen, ldoc::BlendMode::Multiply, ldoc::BlendMode::Lighten,
          ldoc::BlendMode::Darken})
        out << QString::fromUtf8(ldoc::to_string(static_cast<ldoc::BlendMode>(i)).data(),
                                 static_cast<qsizetype>(
                                     ldoc::to_string(static_cast<ldoc::BlendMode>(i)).size()));
    return out;
}

QString Document::canvas_key(const QString& canvasId) const {
    // Empty means the first canvas. The layout's plain "scenes"/"sources" panel ids carry no
    // canvas, and Main is the one canvas guaranteed to exist and to stay at index 0, so it is
    // the one that can be named by omission.
    if (!canvasId.isEmpty())
        return canvasId;
    const auto& canvases = session_->project().canvases;
    return canvases.empty() ? QString{} : id_str(canvases.front().id);
}

QAbstractItemModel* Document::scenesFor(const QString& canvasId) {
    const QString key = canvas_key(canvasId);
    auto it = scenes_by_canvas_.find(key);
    if (it == scenes_by_canvas_.end()) {
        // Parented to this, so the QML engine treats it as C++-owned and a binding that
        // outlives its panel does not take the model with it.
        it = scenes_by_canvas_.emplace(key, new SceneModel(this)).first;
    }
    return it->second;
}

QAbstractItemModel* Document::nodesFor(const QString& canvasId) {
    const QString key = canvas_key(canvasId);
    auto it = nodes_by_canvas_.find(key);
    if (it == nodes_by_canvas_.end())
        it = nodes_by_canvas_.emplace(key, new NodeModel(this)).first;
    return it->second;
}

QString Document::selectedSceneOn(const QString& canvasId) const {
    const auto it = selected_scene_.find(canvas_key(canvasId));
    return it == selected_scene_.end() ? QString{} : it->second;
}

void Document::selectSceneOn(const QString& canvasId, const QString& sceneId) {
    const QString key = canvas_key(canvasId);
    const bool same_canvas = current_canvas_ == key ||
                             (current_canvas_.isEmpty() && key == canvas_key(QString{}));
    if (selectedSceneOn(key) == sceneId && same_canvas)
        return;
    selected_scene_[key] = sceneId;
    selected_node_.clear();
    // The canvas the shell is working on follows the click. Picking a row in "Scenes:
    // Vertical" is how an operator says "Vertical now" -- requiring a second click in the
    // canvas list first would be a step that exists only because of how this is stored.
    if (!same_canvas) {
        current_canvas_ = key;
        emit canvasChanged();
    }
    rebuild();
}

QString Document::canvasNameOf(const QString& canvasId) const {
    const auto parsed = parse_id(canvas_key(canvasId));
    const ldoc::Canvas* c = parsed ? session_->project().canvas(*parsed) : nullptr;
    return c ? qstr(c->name) : QString{};
}

QSize Document::canvasSizeOf(const QString& canvasId) const {
    const auto parsed = parse_id(canvas_key(canvasId));
    const ldoc::Canvas* c = parsed ? session_->project().canvas(*parsed) : nullptr;
    return c ? QSize(c->width, c->height) : QSize{};
}

double Document::canvasFpsOf(const QString& canvasId) const {
    const auto parsed = parse_id(canvas_key(canvasId));
    const ldoc::Canvas* c = parsed ? session_->project().canvas(*parsed) : nullptr;
    if (!c || c->fps.den == 0)
        return 0.0;
    return static_cast<double>(c->fps.num) / static_cast<double>(c->fps.den);
}

namespace {

const ldoc::Scene* program_scene(const ldoc::Project& project, const ldoc::Id& canvas);
std::optional<QVariantMap> placed_map(const ldoc::Project& project, const ldoc::Canvas& canvas,
                                      const ldoc::Node& node, const ldoc::Vec2& space);

/// The surface a group's children are composited into, in pixels. A group's own bounds are a
/// fraction of the space the group sits in (ADR-0070); absent means that space unchanged, which
/// is what the compositor does with it.
ldoc::Vec2 group_surface(const ldoc::Node& group, const ldoc::Vec2& space) {
    const auto& data = std::get<ldoc::GroupData>(group.data);
    return data.size ? ldoc::Vec2{data.size->x * space.x, data.size->y * space.y} : space;
}

QTransform group_space(const ldoc::Node& group, const ldoc::Vec2& space) {
    const auto size = group_surface(group, space);
    lcomp::GapReason why = lcomp::GapReason::NoSize;
    const auto box = lcomp::drawn_frame(group, space.x, space.y, size.x, size.y, true, why);
    const auto width = size.x - group.layout.crop.left - group.layout.crop.right;
    const auto height = size.y - group.layout.crop.top - group.layout.crop.bottom;
    if (!box || width <= 0 || height <= 0)
        return {};
    const auto map = [&](double x, double y) {
        x = (x - group.layout.crop.left) / width;
        y = (y - group.layout.crop.top) / height;
        if (group.transform.scale.x < 0)
            x = 1 - x;
        if (group.transform.scale.y < 0)
            y = 1 - y;
        double u = x, v = y;
        switch (lcomp::quarter_turn(group.transform.rotation_deg).value_or(0)) {
        case 1:
            u = 1 - y;
            v = x;
            break;
        case 2:
            u = 1 - x;
            v = 1 - y;
            break;
        case 3:
            u = y;
            v = 1 - x;
            break;
        }
        return QPointF(box->x + u * box->width, box->y + v * box->height);
    };
    const auto origin = map(0, 0), x = map(1, 0) - origin, y = map(0, 1) - origin;
    return QTransform(x.x(), x.y(), y.x(), y.y(), origin.x(), origin.y());
}

/// The transform into the space `id` is positioned in, and that space's pixel size.
///
/// Both are needed together: a node inside a group is placed against the group's surface, not
/// against the canvas, so a walk that returned only the transform would leave the caller
/// multiplying the node's fractions by the wrong size (ADR-0070).
QTransform parent_space(const ldoc::Scene& scene, const ldoc::Id& id, const ldoc::Canvas& canvas,
                        ldoc::Vec2* space_out = nullptr) {
    QTransform result;
    const ldoc::Vec2 canvas_space{static_cast<double>(canvas.width),
                                  static_cast<double>(canvas.height)};
    ldoc::Vec2 space = canvas_space;
    const auto walk = [&](const auto& self, const std::vector<ldoc::Node>& nodes,
                          const QTransform& parent, const ldoc::Vec2& in) -> bool {
        for (const auto& node : nodes) {
            if (node.id == id) { result = parent; space = in; return true; }
            if (const auto* children = node.children())
                if (self(self, *children, group_space(node, in) * parent,
                         group_surface(node, in)))
                    return true;
        }
        return false;
    };
    walk(walk, scene.roots, {}, canvas_space);
    if (space_out)
        *space_out = space;
    return result;
}

/// The pixel size of the surface `id` is positioned against.
ldoc::Vec2 node_space(const ldoc::Scene& scene, const ldoc::Id& id, const ldoc::Canvas& canvas) {
    ldoc::Vec2 space{static_cast<double>(canvas.width), static_cast<double>(canvas.height)};
    parent_space(scene, id, canvas, &space);
    return space;
}

const ldoc::Canvas* canvas_of(const ldoc::Project& project, const ldoc::Id& id) {
    for (const ldoc::Canvas& canvas : project.canvases) {
        if (canvas.id == id)
            return &canvas;
    }
    return nullptr;
}

} // namespace

QVariantMap Document::nodeSpace(const QString& sceneId, const QString& nodeId) const {
    const ldoc::Project& project = session_->project();
    const auto scene_id = parse_id(sceneId);
    const auto node_id = parse_id(nodeId);
    if (!scene_id || !node_id)
        return {};
    const ldoc::Scene* scene = project.scene(*scene_id);
    const ldoc::Canvas* canvas = scene ? canvas_of(project, scene->canvas) : nullptr;
    if (!scene || !canvas || canvas->width <= 0 || canvas->height <= 0)
        return {};
    if (!ldoc::find_node(scene->roots, *node_id))
        return {};
    const ldoc::Vec2 space = node_space(*scene, *node_id, *canvas);
    if (!(space.x > 0.0) || !(space.y > 0.0))
        return {};
    QVariantMap out;
    out[QStringLiteral("width")] = space.x;
    out[QStringLiteral("height")] = space.y;
    return out;
}

QVariantMap Document::placedRect(const QString& canvasId, const QString& nodeId) const {
    const ldoc::Project& project = session_->project();
    const auto canvas_id = parse_id(canvas_key(canvasId));
    const auto node_id = parse_id(nodeId);
    if (!canvas_id || !node_id)
        return {};
    const ldoc::Canvas* canvas = canvas_of(project, *canvas_id);
    const ldoc::Scene* scene = canvas ? program_scene(project, canvas->id) : nullptr;
    if (!canvas || !scene)
        return {};
    const ldoc::Node* node = ldoc::find_node(scene->roots, *node_id);
    if (!node)
        return {};
    return placed_rect(*scene, *canvas, *node);
}

QVariantMap Document::placed_rect(const ldoc::Scene& scene, const ldoc::Canvas& canvas,
                                 const ldoc::Node& node) const {
    ldoc::Vec2 space{static_cast<double>(canvas.width), static_cast<double>(canvas.height)};
    const QTransform into = parent_space(scene, node.id, canvas, &space);
    auto result = placed_map(session_->project(), canvas, node, space).value_or(QVariantMap{});
    if (!result.isEmpty()) {
        const auto box = into.mapRect(QRectF(
            result["x"].toDouble(), result["y"].toDouble(),
            result["width"].toDouble(), result["height"].toDouble()));
        result["x"] = box.x(); result["y"] = box.y();
        result["width"] = box.width(); result["height"] = box.height();
    }
    return result;
}

QVariantList Document::placedNodes(const QString& canvasId) const {
    QVariantList out;
    const ldoc::Project& project = session_->project();
    const auto canvas_id = parse_id(canvas_key(canvasId));
    if (!canvas_id)
        return out;
    const ldoc::Canvas* canvas = canvas_of(project, *canvas_id);
    const ldoc::Scene* scene = canvas ? program_scene(project, canvas->id) : nullptr;
    if (!canvas || !scene)
        return out;

    const auto walk = [&](const auto& self, const ldoc::Node& node, double parent_opacity) -> void {
        if (!node.visible)
            return;
        const double opacity = parent_opacity * std::clamp(node.blend.opacity, 0.0, 1.0);
        if (opacity <= 0.0)
            return;
        if (const auto* kids = node.children()) {
            const auto before = out.size();
            for (const ldoc::Node& child : *kids)
                self(self, child, opacity);
            // A group goes in *after* its children, so an unlocked child still wins the click.
            // What it catches is the rest: a click that landed on a locked child, which would
            // otherwise fall through to whatever is behind. Locking the contents and leaving the
            // group unlocked is how a set of objects is dragged as one unit.
            if (node.locked || out.size() == before)
                return;
            QRectF hit;
            for (auto i = before; i < out.size(); ++i) {
                const QVariantMap& child = out[static_cast<int>(i)].toMap();
                const QRectF box{child["x"].toDouble(), child["y"].toDouble(),
                                 child["width"].toDouble(), child["height"].toDouble()};
                hit = hit.isNull() ? box : hit.united(box);
            }
            auto map = placedRect(canvasId, id_str(node.id));
            if (map.isEmpty() || hit.isNull())
                return;
            // Hit-tested against where the contents actually are, but dragged by the group's own
            // placed rect: that is the geometry `setDrawnRect` solves against, and handing it the
            // contents' union instead would read as a resize and distort the group.
            map["hitX"] = hit.x();
            map["hitY"] = hit.y();
            map["hitWidth"] = hit.width();
            map["hitHeight"] = hit.height();
            map["isGroup"] = true;
            out.push_back(map);
            return;
        }
        const auto map = placedRect(canvasId, id_str(node.id));
        if (!map.isEmpty()) out.push_back(map);
    };
    for (const ldoc::Node& node : scene->roots)
        walk(walk, node, 1.0);
    return out;
}

void Document::focusPlacedNode(const QString& canvasId, const QString& nodeId) {
    const ldoc::Project& project = session_->project();
    const auto canvas_id = parse_id(canvas_key(canvasId));
    const auto node_id = parse_id(nodeId);
    if (!canvas_id || !node_id)
        return;
    const ldoc::Scene* scene = program_scene(project, *canvas_id);
    if (!scene || !ldoc::find_node(scene->roots, *node_id))
        return;
    const QString scene_id = id_str(scene->id);
    if (selectedSceneOn(canvasId) != scene_id || current_canvas_ != canvas_key(canvasId))
        selectSceneOn(canvasId, scene_id);
    selectNodeOn(canvasId, nodeId);
}

QStringList Document::canvasIds() const {
    QStringList out;
    for (const ldoc::Canvas& c : session_->project().canvases)
        out << id_str(c.id);
    return out;
}

QStringList Document::canvasNames() const {
    QStringList out;
    for (const ldoc::Canvas& c : session_->project().canvases)
        out << qstr(c.name);
    return out;
}

const ldoc::Scene* Document::current_scene() const {
    const auto id = parse_id(selectedSceneOn(current_canvas_));
    return id ? session_->project().scene(*id) : nullptr;
}

const ldoc::Scene* Document::scene_of_canvas(const QString& canvasId) const {
    const auto id = parse_id(selectedSceneOn(canvasId));
    return id ? session_->project().scene(*id) : nullptr;
}

const ldoc::Node* Document::current_node() const {
    const ldoc::Scene* s = current_scene();
    const auto id = parse_id(selected_node_);
    if (!s || !id)
        return nullptr;
    return ldoc::find_node(s->roots, *id);
}

const ldoc::Canvas* Document::current_canvas() const {
    const auto& canvases = session_->project().canvases;
    if (canvases.empty())
        return nullptr;
    // Resolved rather than stored: the selection is an id the operator picked, and the canvas
    // behind it can be removed by an undo or by another panel. Falling back to the first one
    // means the shell is never working on a canvas that is not there.
    if (const auto wanted = parse_id(current_canvas_)) {
        for (const ldoc::Canvas& c : canvases) {
            if (c.id == *wanted)
                return &c;
        }
    }
    return &canvases.front();
}

QString Document::currentCanvasName() const {
    const ldoc::Canvas* c = current_canvas();
    return c ? qstr(c->name) : QString{};
}

bool Document::currentCanvasIsMain() const {
    const auto& canvases = session_->project().canvases;
    const ldoc::Canvas* c = current_canvas();
    return !canvases.empty() && c && c->id == canvases.front().id;
}

int Document::currentCanvasSceneCount() const {
    const ldoc::Canvas* c = current_canvas();
    if (!c)
        return 0;
    int n = 0;
    for (const ldoc::Scene& s : session_->project().scenes) {
        if (s.canvas == c->id)
            ++n;
    }
    return n;
}

void Document::selectCanvas(const QString& raw) {
    // Normalised, so selectCanvas("") -- what a panel bound to the first canvas passes --
    // means that canvas rather than "no canvas".
    const QString id = canvas_key(raw);
    if (current_canvas_ == id)
        return;
    current_canvas_ = id;
    // Nothing to strand: each canvas keeps its own place in its own scene list, so switching
    // canvas and switching back lands where the operator left off. Only the node selection is
    // global, and it belongs to a scene that is no longer being shown.
    selected_node_.clear();
    emit canvasChanged();
    rebuild();
}

namespace {

/// Keep a generated name in step with the settings it describes.
///
/// An encode's name is a description -- "1080p60 8 Mbps" -- so leaving it alone when the
/// bitrate changes leaves a name that lies, and the name is the handle: it is what the outputs
/// rows print when they say two destinations share an encode. But a name the operator typed is
/// theirs and must survive.
///
/// Telling the two apart needs no extra field. If the current name is still exactly what the
/// generator would have produced for the settings as they were, nobody has renamed it.
void retitle_if_auto(const ldoc::Project& p, const ldoc::Encode& before, ldoc::Encode& after) {
    if (before.name == ldoc::default_encode_name(p, before))
        after.name = ldoc::default_encode_name(p, after);
}

std::optional<double> number_setting(const ldoc::ParamMap& settings, const char* key) {
    const auto it = settings.find(key);
    if (it == settings.end())
        return std::nullopt;
    if (const auto* i = std::get_if<std::int64_t>(&it->second))
        return static_cast<double>(*i);
    if (const auto* n = std::get_if<double>(&it->second))
        return *n;
    return std::nullopt;
}

/// Pixel size of an image file, from its header. The compositor decodes the same file to paint;
/// this only needs the dimensions the handles are drawn at.
std::optional<QSize> image_pixels(const std::string& path) {
    if (path.empty())
        return std::nullopt;
    QImageReader reader{QString::fromStdString(path)};
    const QSize size = reader.size();
    if (!size.isValid() || size.width() <= 0 || size.height() <= 0)
        return std::nullopt;
    return size;
}

bool effect_enabled(const ldoc::Node& node) {
    for (const ldoc::Effect& effect : node.effects) {
        if (effect.enabled)
            return true;
    }
    return false;
}

const ldoc::Scene* program_scene(const ldoc::Project& project, const ldoc::Id& canvas) {
    for (const ldoc::Deck& deck : project.decks) {
        if (deck.canvas == canvas && deck.program_scene)
            return project.scene(*deck.program_scene);
    }
    return nullptr;
}

/// Types whose picture changes without the document changing.
///
/// Stated as a list of the live ones rather than of the still ones so an unknown type -- a
/// project from a later build (ADR-0004) -- answers "not live". The cost of being wrong that way
/// is a preview that does not move until something is edited; the other way it is a timer
/// recompositing a still picture for ever.
bool is_live_source(std::string_view type) {
    return type == "source.screen" || type == "source.window" || type == "source.game" || type == "source.v4l2" ||
           type == "source.browser" || type == "source.graphic" || type == "source.media" ||
           type == "source.text" ||
           type == "source.slideshow" || type == "source.playlist" ||
           type == "source.audio-input" || type == "source.audio-output" || type == "source.blackmagic";
}

/// Defined with the other screen helpers, further down beside the settings schema that also
/// needs the monitor list.
bool screen_size(const ldoc::Source& src, double& width, double& height);
bool video_size(const ldoc::Source& src, double& width, double& height);
bool window_size(const ldoc::Source& src, double& width, double& height);

/// Natural size for a kind the compositor actually paints. Anything else has no rectangle.
bool unfiltered_natural_size(const ldoc::Project& project, const ldoc::Canvas& canvas,
                             const ldoc::Node& node, double& width, double& height) {
    if (const auto* group = std::get_if<ldoc::GroupData>(&node.data)) {
        width = group->size ? group->size->x : canvas.width;
        height = group->size ? group->size->y : canvas.height;
        return width > 0 && height > 0;
    }
    if (const auto* source = std::get_if<ldoc::SourceData>(&node.data)) {
        if (!source->source)
            return false;
        const ldoc::Source* src = project.source(*source->source);
        if (!src)
            return false;
        // A clone of a scene has the scene's canvas for its natural size, the same answer the
        // precomp it draws as would give. Asked before `resolve_source`, which reports nothing
        // for this case because a scene is not a source.
        if (const auto cloned = ldoc::clone_scene(project, *src)) {
            const auto* inner = project.scene(cloned->scene);
            const auto* on = inner ? project.canvas(inner->canvas) : nullptr;
            if (!on)
                return false;
            width = on->width;
            height = on->height;
            return width > 0 && height > 0;
        }
        const auto resolved = ldoc::resolve_source(project, *src);
        if (!resolved)
            return false;
        src = &*resolved;
        if (src->type == "source.color") {
            const auto w = number_setting(src->settings, "width");
            const auto h = number_setting(src->settings, "height");
            if (!w || !h || !(*w > 0.0) || !(*h > 0.0))
                return false;
            width = *w;
            height = *h;
            return true;
        }
        if (src->type == "source.image") {
            const auto it = src->settings.find("file");
            const auto* path =
                it == src->settings.end() ? nullptr : std::get_if<std::string>(&it->second);
            if (!path)
                return false;
            const std::optional<QSize> size = image_pixels(*path);
            if (!size)
                return false;
            width = size->width();
            height = size->height();
            return true;
        }
        if (src->type == "source.screen")
            return screen_size(*src, width, height);
        if (src->type == "source.v4l2")
            return video_size(*src, width, height);
        if (src->type == "source.window" || src->type == "source.game")
            return window_size(*src, width, height);
        if (src->type == "source.text") {
            // Measured, not read from settings. The worker sizes its surface to the laid-out
            // text, so a `width`/`height` setting left over from before that -- or the 1920x1080
            // default below -- would put the selection handles somewhere the glyphs are not.
            // `lcomp::text_surface` is the one measurement both sides use.
            const QSize size = lcomp::text_surface(src->settings).bounds.size();
            width = size.width();
            height = size.height();
            return width > 0 && height > 0;
        }
        if (src->type == "source.media" ||
            src->type == "source.slideshow" || src->type == "source.playlist" || src->type == "source.browser" || src->type == "source.graphic" || src->type == "source.blackmagic") {
            width = number_setting(src->settings, "width").value_or(1920);
            height = number_setting(src->settings, "height").value_or(1080);
            return width > 0 && height > 0 && width <= 4096 && height <= 4096;
        }
        return false;
    }
    if (const auto* pre = std::get_if<ldoc::PrecompData>(&node.data)) {
        if (pre->size.x > 0.0 && pre->size.y > 0.0) {
            width = pre->size.x;
            height = pre->size.y;
            return true;
        }
        if (canvas.width > 0 && canvas.height > 0) {
            width = canvas.width;
            height = canvas.height;
            return true;
        }
    }
    return false;
}

bool natural_size(const ldoc::Project& project, const ldoc::Canvas& canvas, const ldoc::Node& node,
                  double& width, double& height) {
    if (!unfiltered_natural_size(project, canvas, node, width, height))
        return false;
    std::vector<ldoc::Effect> effects;
    if (const auto* data = std::get_if<ldoc::SourceData>(&node.data); data && data->source)
        if (const auto* source = project.source(*data->source))
            if (const auto resolved = ldoc::resolve_source(project, *source))
                effects = resolved->effects;
    effects.insert(effects.end(), node.effects.begin(), node.effects.end());
    const auto size = lcomp::filter_size(effects, width, height);
    if (!size)
        return false;
    width = size->x;
    height = size->y;
    return true;
}

bool drawable(const ldoc::Node& node) {
    if (std::holds_alternative<ldoc::GroupData>(node.data)) return true;
    if (std::holds_alternative<ldoc::PrecompData>(node.data))
        return true;
    const auto* source = std::get_if<ldoc::SourceData>(&node.data);
    if (!source || !source->source)
        return false;
    return true; // natural_size refuses kinds the picture does not draw
}

/// Everything in this map is pixels in the node's containing space, including `posX`/`posY`:
/// the document stores fractions (ADR-0070) and the shell shows pixels, and the conversion
/// belongs here rather than in each reader.
QVariantMap frame_map(const lcomp::DrawnFrame& frame, const ldoc::Node& node,
                      const ldoc::Vec2& space) {
    QVariantMap m;
    m.insert(QStringLiteral("id"), id_str(node.id));
    m.insert(QStringLiteral("x"), frame.x);
    m.insert(QStringLiteral("y"), frame.y);
    m.insert(QStringLiteral("width"), frame.width);
    m.insert(QStringLiteral("height"), frame.height);
    m.insert(QStringLiteral("baseWidth"), frame.base_width);
    m.insert(QStringLiteral("baseHeight"), frame.base_height);
    m.insert(QStringLiteral("relCx"), frame.rel_cx);
    m.insert(QStringLiteral("relCy"), frame.rel_cy);
    m.insert(QStringLiteral("relDx"), frame.rel_dx);
    m.insert(QStringLiteral("relDy"), frame.rel_dy);
    m.insert(QStringLiteral("posX"), ldoc::in_pixels(node.transform.position.x, space.x));
    m.insert(QStringLiteral("posY"), ldoc::in_pixels(node.transform.position.y, space.y));
    m.insert(QStringLiteral("scaleX"), node.transform.scale.x);
    m.insert(QStringLiteral("scaleY"), node.transform.scale.y);
    m.insert(QStringLiteral("locked"), node.locked);
    return m;
}

std::optional<QVariantMap> placed_map(const ldoc::Project& project, const ldoc::Canvas& canvas,
                                      const ldoc::Node& node, const ldoc::Vec2& space) {
    if (!node.visible || node.blend.opacity <= 0.0)
        return std::nullopt;
    if (!lcomp::blend_supported(node.blend.mode) || node.blend.clip_to_below ||
        effect_enabled(node) || !drawable(node))
        return std::nullopt;
    double natural_w = 0.0;
    double natural_h = 0.0;
    const bool have = natural_size(project, canvas, node, natural_w, natural_h);
    // An image with no readable file is a gap, even if a box is set. A colour can still be
    // placed from its box alone, which is what the compositor does.
    if (const auto* source = std::get_if<ldoc::SourceData>(&node.data)) {
        const ldoc::Source* src = source->source ? project.source(*source->source) : nullptr;
        // A rectangle on the canvas is a question about size, not about type. Anything with a
        // natural size can be selected, dragged, resized and given the transform menu; a colour
        // is the exception that can be placed from its box alone, which is what the compositor
        // does with it. Listing the drawable types here instead was what kept a screen source
        // from being selectable at all even while its picture was on the canvas -- the overlay
        // and the compositor disagreed about what was on screen.
        if (src && src->type != "source.color" && !have)
            return std::nullopt;
    }
    lcomp::GapReason why = lcomp::GapReason::NoSize;
    const std::optional<lcomp::DrawnFrame> frame =
        lcomp::drawn_frame(node, space.x, space.y, natural_w, natural_h, have, why);
    if (!frame || !(frame->width > 0.0) || !(frame->height > 0.0) || !(frame->base_width > 0.0) ||
        !(frame->base_height > 0.0))
        return std::nullopt;
    return frame_map(*frame, node, space);
}

} // namespace

QVariantMap Document::nodeProperties() const {
    QVariantMap m;
    const ldoc::Node* n = current_node();
    if (!n)
        return m;
    // Position and box are stored as fractions of the containing space (ADR-0070). The panel
    // shows pixels, so they are multiplied out here -- the one place the shell converts.
    const ldoc::Vec2 space = current_node_space();
    m["id"] = id_str(n->id);
    m["name"] = node_display_name(session_->project(), *n);
    m["kind"] = kind_str(n->kind());
    m["visible"] = n->visible;
    m["locked"] = n->locked;
    m["positionX"] = ldoc::in_pixels(n->transform.position.x, space.x);
    m["positionY"] = ldoc::in_pixels(n->transform.position.y, space.y);
    m["scaleX"] = n->transform.scale.x;
    m["scaleY"] = n->transform.scale.y;
    m["rotation"] = n->transform.rotation_deg;
    m["opacity"] = n->blend.opacity;
    m["blendMode"] = QString::fromUtf8(
        ldoc::to_string(n->blend.mode).data(),
        static_cast<qsizetype>(ldoc::to_string(n->blend.mode).size()));
    const auto fit = ldoc::to_string(n->layout.fit);
    m["fit"] = QString::fromUtf8(fit.data(), static_cast<qsizetype>(fit.size()));
    m["boxWidth"] = ldoc::in_pixels(n->layout.size.x, space.x);
    m["boxHeight"] = ldoc::in_pixels(n->layout.size.y, space.y);
    m["cropLeft"] = n->layout.crop.left;
    m["cropTop"] = n->layout.crop.top;
    m["cropRight"] = n->layout.crop.right;
    m["cropBottom"] = n->layout.crop.bottom;
    m["alignX"] = n->layout.alignment.x;
    m["alignY"] = n->layout.alignment.y;
    m["anchorX"] = n->layout.anchor.x;
    m["anchorY"] = n->layout.anchor.y;
    m["effectCount"] = static_cast<int>(n->effects.size());

    // Audio, for the mixer's selected-node strip. A source node with no bus is unrouted, which is a
    // different thing from muted -- so both are reported rather than collapsed into one flag.
    if (const auto* placed = std::get_if<ldoc::SourceData>(&n->data)) {
        // Asked of the source's *type*, not assumed. Said true for everything until now, which
        // is why a colour card offered to be routed to a bus.
        const ldoc::Source* src =
            placed->source ? session_->project().source(*placed->source) : nullptr;
        m["hasAudio"] = src && ldoc::has_audio(*src);
        // What the settings dialog is opened against. Empty when the node is bound to nothing,
        // which is what disables the gear rather than opening an empty panel.
        m["sourceId"] = placed->source ? id_str(*placed->source) : QString{};
        // The type, so a panel can hide a control that means nothing for this kind of node.
        // Text is the case: its surface is exactly the laid-out glyphs, so a fit mode and a box
        // have nothing to act on.
        m["sourceType"] = src ? qstr(src->type) : QString{};
        m["audioBus"] = placed->audio.bus ? id_str(*placed->audio.bus) : QString{};
        m["audioGain"] = placed->audio.gain_db;
        m["audioMute"] = placed->audio.mute;
        m["audioSendCount"] = static_cast<int>(placed->audio.sends.size());
        QString bus_name;
        if (placed->audio.bus) {
            const ldoc::Project& p = session_->project();
            bus_name = QStringLiteral("(missing bus)");
            for (const ldoc::Bus& b : p.buses) {
                if (b.id == *placed->audio.bus)
                    bus_name = qstr(b.name);
            }
        }
        m["audioBusName"] = bus_name;
    } else {
        m["hasAudio"] = false;
        m["sourceId"] = QString{};
        m["sourceType"] = QString{};
    }
    return m;
}

// ---- rebuilding the models -------------------------------------------------------------------

void Document::refreshRows() { rebuild(); }

void Document::rebuild() {
    const ldoc::Project& p = session_->project();

    // The selected canvas can go the same way: undo the one just added and every scene list
    // would be asked about a canvas that is not there.
    if (const auto held = parse_id(current_canvas_);
        held && !p.canvas(*held) && !p.canvases.empty()) {
        current_canvas_ = id_str(p.canvases.front().id);
        selected_node_.clear();
        emit canvasChanged();
    }

    // Repair the selection *before* building anything from it.
    //
    // A selected thing can be deleted by a command or brought back by an undo, so selection is
    // validated on every change rather than trusted. Doing it afterwards left the Sources list
    // built from a scene that had just been removed -- empty, while a different scene was
    // selected -- and nothing triggered another rebuild, so the panel stayed empty until the
    // operator clicked something.
    // Two directions, not one. Losing the selected scene has to move the selection, and so does
    // *gaining* a scene when there is none selected -- which happens when an undo brings back
    // everything that was deleted. Without the second case the panels stay on "no scene
    // selected" with a full scene list beside them, and nothing but a click gets out of it.
    for (const ldoc::Canvas& c : p.canvases) {
        const QString key = id_str(c.id);
        const ldoc::Scene* held = scene_of_canvas(key);
        if (held && held->canvas == c.id)
            continue;
        // On startup and collection changes, selection follows the saved Program, not list
        // order. Keep a valid operator selection during normal edits (including right-click).
        QString first;
        const auto* active = program_scene(p, c.id);
        if (active && active->canvas == c.id) {
            first = id_str(active->id);
        } else {
            for (const ldoc::Scene& sc : p.scenes) {
                if (sc.canvas == c.id) {
                    first = id_str(sc.id);
                    break;
                }
            }
        }
        selected_scene_[key] = first;
        selected_node_.clear();
    }
    if (!selected_node_.isEmpty() && !current_node())
        selected_node_.clear();
    // The rest of the selection has to be pruned the same way, or a node removed by an undo
    // -- or by the command that just ran -- stays named by something that still acts on it.
    if (!also_selected_.isEmpty()) {
        const ldoc::Scene* sel = current_scene();
        QStringList alive;
        for (const QString& id : also_selected_) {
            const auto parsed = parse_id(id);
            if (sel && parsed && ldoc::find_node(sel->roots, *parsed))
                alive << id;
        }
        also_selected_ = alive;
    }

    // Scenes belong to a canvas (ADR-0027), and each canvas has its own pair of panels --
    // "Scenes: Main", "Scenes: Vertical" -- so each gets its own model rather than one model
    // filtered to whichever canvas is current.
    const ldoc::Id main_canvas = p.canvases.empty() ? ldoc::Id{} : p.canvases.front().id;

    const auto scene_row = [&](const ldoc::Scene& s) {
        SceneRow row;
        row.id = id_str(s.id);
        row.name = qstr(s.name);
        int count = 0;
        ldoc::visit(s.roots, [&count](const ldoc::Node&) { ++count; });
        row.nodeCount = count;
        for (const ldoc::Deck& d : p.decks) {
            row.isProgram = row.isProgram || (d.program_scene && *d.program_scene == s.id);
            row.isPreview = row.isPreview || (d.studio_mode && d.canvas == main_canvas &&
                                              d.preview_scene && *d.preview_scene == s.id);
        }
        for (const ldoc::Canvas& c : p.canvases)
            row.isEmergency = row.isEmergency || (c.emergency_scene && *c.emergency_scene == s.id);
        row.isFavourite = s.favourite;
        // How many Main scenes bring this one up. A link always runs from Main, so this is
        // zero on every Main scene by construction, and the panel draws no chain there.
        for (const ldoc::SceneLink& l : p.scene_links) {
            if (l.to == s.id)
                ++row.linkCount;
        }
        row.canLink = !p.canvases.empty() && s.canvas != main_canvas;
        return row;
    };

    std::map<QString, std::vector<SceneRow>> scenes_per_canvas;
    for (const ldoc::Canvas& c : p.canvases)
        scenes_per_canvas[id_str(c.id)]; // every canvas gets a list, including an empty one

    std::vector<SceneRow> favourites;
    for (const ldoc::Scene& s : p.scenes) {
        SceneRow row = scene_row(s);
        // Favourites deliberately span canvases: the panel exists so a live workspace can close
        // the scene list entirely, and the scenes worth reaching in a hurry are not all on one
        // canvas.
        if (row.isFavourite)
            favourites.push_back(row);
        scenes_per_canvas[id_str(s.canvas)].push_back(std::move(row));
    }
    if (const auto order = p.settings.extra.find("ui.favourite-scene-order");
        order != p.settings.extra.end())
        if (const auto* json = std::get_if<std::string>(&order->second)) {
            const auto ids = QJsonDocument::fromJson(QByteArray::fromStdString(*json)).array();
            std::map<QString, int> ranks;
            for (int i = 0; i < ids.size(); ++i) ranks.try_emplace(ids[i].toString(), i);
            const auto rank = [&](const SceneRow& row) {
                const auto it = ranks.find(row.id);
                return it == ranks.end() ? ids.size() : it->second;
            };
            std::stable_sort(favourites.begin(), favourites.end(),
                [&](const auto& a, const auto& b) { return rank(a) < rank(b); });
        }
    favourites_.set_rows(std::move(favourites));
    for (auto& [canvas, rows] : scenes_per_canvas) {
        auto* model = static_cast<SceneModel*>(scenesFor(canvas));
        model->set_rows(std::move(rows));
    }
    // A canvas that has gone keeps its model, emptied. A panel can outlive its canvas by a
    // frame, and an empty list is a better thing for it to be showing than the last canvas's.
    for (auto& [canvas, model] : scenes_by_canvas_) {
        if (!scenes_per_canvas.contains(canvas))
            model->set_rows({});
    }

    // One node list per canvas: the Sources panel of a canvas shows that canvas's selected
    // scene, so two canvases on screen at once show two different trees.
    const auto node_rows = [&](const ldoc::Scene* s) {
    std::vector<NodeRow> rows;
    if (s) {
        // Flattened depth-first, which is what the Sources panel is: the tree with indentation.
        const std::function<void(const std::vector<ldoc::Node>&, int)> walk =
            [&](const std::vector<ldoc::Node>& nodes, int depth) {
                for (const ldoc::Node& n : nodes) {
                    NodeRow row;
                    row.id = id_str(n.id);
                    row.name = node_display_name(p, n);
                    row.kind = kind_str(n.kind());
                    row.depth = depth;
                    row.visible = n.visible;
                    row.locked = n.locked;
                    row.isGroup = n.is_group();
                    row.expanded = !collapsed_groups_.contains(row.id);
                    row.effectCount = static_cast<int>(n.effects.size());
                    if (const auto* placed = std::get_if<ldoc::SourceData>(&n.data)) {
                        if (placed->source) {
                            // The id is carried even when the source has gone: a row that says
                            // "(missing source)" with no id would look identical to an unbound
                            // one, and they want different things done to them.
                            row.sourceId = id_str(*placed->source);
                            if (const ldoc::Source* src = p.source(*placed->source)) {
                                row.sourceName = qstr(src->name);
                                row.sourceType = qstr(src->type);
                                // The indicator's three answers. Asked of AssetCache, which
                                // already holds off-thread stat results, so building a row
                                // costs no stat on the mount these files live on.
                                row.cacheable = source_type_cacheable(src->type);
                                if (row.cacheable) {
                                    row.cacheUsed = source_uses_cache(*src);
                                    const auto* cache = AssetCache::instance();
                                    row.cacheState =
                                        !row.cacheUsed || !cache
                                            ? QStringLiteral("off")
                                            : cache->worstStateOf(source_asset_paths(*src))
                                                  .value(QStringLiteral("state"))
                                                  .toString();
                                }
                                for (const QVariant& type : sourceTypes()) {
                                    const auto entry = type.toMap();
                                    if (entry.value("id").toString() == row.sourceType) {
                                        row.sourceType = entry.value("title").toString();
                                        break;
                                    }
                                }
                            } else
                                row.sourceName = QStringLiteral("(missing source)");
                        }
                    }
                    rows.push_back(std::move(row));
                    if (const auto* kids = n.children(); kids && !collapsed_groups_.contains(id_str(n.id)))
                        walk(*kids, depth + 1);
                }
            };
        walk(s->roots, 0);
    }
    return rows;
    };

    for (const ldoc::Canvas& c : p.canvases) {
        const QString key = id_str(c.id);
        auto* model = static_cast<NodeModel*>(nodesFor(key));
        model->set_rows(node_rows(scene_of_canvas(key)));
    }
    for (auto& [canvas, model] : nodes_by_canvas_) {
        if (!scenes_per_canvas.contains(canvas))
            model->set_rows({});
    }

    std::vector<SourceRow> sources;
    for (const ldoc::Source& src : p.sources) {
        SourceRow row;
        row.id = id_str(src.id);
        row.name = qstr(src.name);
        row.type = qstr(src.type);
        row.selfContained = ldoc::is_self_contained(src.type);
        for (const ldoc::Scene& s : p.scenes) {
            ldoc::visit(s.roots, [&](const ldoc::Node& n) {
                const auto* placed = std::get_if<ldoc::SourceData>(&n.data);
                if (placed && placed->source && *placed->source == src.id)
                    ++row.useCount;
            });
        }
        sources.push_back(std::move(row));
    }
    sources_.set_rows(std::move(sources));

    // What a build should prepare: every path of every cacheable source whose own checkbox is
    // on. Told to the cache from here rather than read by it, so the cache never has to know
    // what a project is -- and so a source switched off stops being built on the next change.
    if (auto* cache = AssetCache::instance()) {
        QStringList wanted;
        for (const ldoc::Source& src : p.sources)
            if (source_type_cacheable(src.type) && source_uses_cache(src))
                wanted += source_asset_paths(src);
        // The largest canvas, not the selected one. A clip prepared for a 1080p canvas is the
        // wrong clip for the 1440p canvas beside it, and preparing for the larger of the two
        // is the choice that never leaves the compositor upscaling.
        QSize largest;
        for (const ldoc::Canvas& c : p.canvases)
            largest = {std::max(largest.width(), c.width), std::max(largest.height(), c.height)};
        cache->setWanted(std::move(wanted), largest);
    }

    std::vector<BusRow> buses;
    for (const ldoc::Bus& b : p.buses) {
        BusRow row;
        row.id = id_str(b.id);
        row.name = qstr(b.name);
        const auto kind = ldoc::to_string(b.kind);
        row.kind = QString::fromUtf8(kind.data(), static_cast<qsizetype>(kind.size()));
        row.gainDb = b.gain_db;
        row.pan = b.pan;
        row.mute = b.mute;
        row.monitor = b.monitor;
        row.hidden = b.hidden;
        row.levelLocked = b.level_locked;
        row.channels = b.channels;
        row.sendCount = static_cast<int>(b.sends.size());
        // Every scene, not just the selected one: a bus is project-level, and the question the
        // strip answers is whether anything in the show feeds it at all.
        for (const ldoc::Scene& sc : p.scenes) {
            ldoc::visit(sc.roots, [&](const ldoc::Node& n) {
                const auto* placed = std::get_if<ldoc::SourceData>(&n.data);
                if (placed && placed->audio.bus && *placed->audio.bus == b.id)
                    ++row.feedCount;
            });
        }
        if (const ldoc::Node* sel = current_node()) {
            const auto* placed = std::get_if<ldoc::SourceData>(&sel->data);
            row.carriesSelection = placed && placed->audio.bus && *placed->audio.bus == b.id;
        }
        buses.push_back(std::move(row));
    }
    buses_.set_rows(std::move(buses));

    // The source strips, from the scene on screen. Rebuilt from the selected scene rather than
    // the program one: this panel is mostly read while building a scene, and faders that
    // belonged to whatever is on air would be the wrong set at exactly the moment they matter.
    std::vector<MixerStripRow> strips;
    std::set<ldoc::Id> visited_scenes;
    const std::function<void(const ldoc::Scene&)> collect_audio = [&](const ldoc::Scene& scene) {
        // Shared precomps get one set of controls; the same guard also bounds cyclic input.
        if (!visited_scenes.insert(scene.id).second)
            return;
        ldoc::visit(scene.roots, [&](const ldoc::Node& n) {
            if (const auto* precomp = std::get_if<ldoc::PrecompData>(&n.data)) {
                if (const auto* nested = p.scene(precomp->scene))
                    collect_audio(*nested);
                return;
            }
            const auto* placed = std::get_if<ldoc::SourceData>(&n.data);
            if (!placed)
                return;
            const ldoc::Source* src = placed->source ? p.source(*placed->source) : nullptr;
            // A node bound to nothing has no type to ask, so it gets no strip. Unbound is a
            // state the Sources panel already reports; a silent fader would say it twice and
            // less clearly.
            if (!src || !ldoc::has_audio(*src))
                return;
            MixerStripRow row;
            row.id = id_str(n.id);
            row.nodeId = row.id;
            row.sceneId = id_str(scene.id);
            row.name = node_display_name(p, n);
            if (placed->audio.bus) {
                row.busId = id_str(*placed->audio.bus);
                const ldoc::Bus* b = p.bus(*placed->audio.bus);
                row.busName = b ? qstr(b->name) : QStringLiteral("(missing bus)");
            }
            row.gainDb = placed->audio.gain_db;
            row.mute = placed->audio.mute;
            row.monitor = placed->audio.monitor;
            row.hidden = placed->audio.hidden;
            row.levelLocked = placed->audio.level_locked;
            row.selected = row.nodeId == selected_node_;
            strips.push_back(std::move(row));
        });
    };
    if (const auto* shown = current_scene())
        collect_audio(*shown);
    mixer_strips_.set_rows(std::move(strips));

    // Scene and canvas names, so the deck and output rows can show what is on air rather than
    // an id. Built once rather than searched per row.
    const auto scene_name = [&p](const std::optional<ldoc::Id>& id) -> QString {
        if (!id)
            return {};
        for (const ldoc::Scene& sc : p.scenes) {
            if (sc.id == *id)
                return qstr(sc.name);
        }
        return QStringLiteral("(missing scene)");
    };
    const auto canvas_name = [&p](const ldoc::Id& id) -> QString {
        for (const ldoc::Canvas& c : p.canvases) {
            if (c.id == id)
                return qstr(c.name);
        }
        return QStringLiteral("(missing canvas)");
    };

    std::vector<CanvasRow> canvas_rows;
    for (const ldoc::Canvas& c : p.canvases) {
        CanvasRow row;
        row.id = id_str(c.id);
        row.name = qstr(c.name);
        row.pixelWidth = c.width;
        row.pixelHeight = c.height;
        row.fps = c.fps.den == 0 ? 0.0
                                 : static_cast<double>(c.fps.num) / static_cast<double>(c.fps.den);
        const auto cs = ldoc::to_string(c.color_space);
        row.colorSpace = QString::fromUtf8(cs.data(), static_cast<qsizetype>(cs.size()));
        row.isMain = c.id == p.canvases.front().id;
        row.hasEmergencyScene = c.emergency_scene.has_value();
        for (const ldoc::Scene& sc : p.scenes) {
            if (sc.canvas == c.id)
                ++row.sceneCount;
        }
        canvas_rows.push_back(std::move(row));
    }
    canvases_.set_rows(std::move(canvas_rows));

    // Where a node that has never been dragged is drawn. The migration places what it
    // converts, but a project made after schema 4 starts with every position at the origin,
    // and a pile at the corner is not a graph. Filled in here rather than written into the
    // document on open: a project that edited itself for being looked at would be dirty
    // before the operator touched anything.
    constexpr double kEncodeColumn = 400.0;
    constexpr double kOutputColumn = 760.0;
    constexpr double kRowHeight = 150.0;
    constexpr double kGraphTop = 60.0;
    const auto placed = [](const ldoc::Vec2& at, double column, std::size_t index) {
        return at == ldoc::Vec2{}
                   ? ldoc::Vec2{column, kGraphTop + kRowHeight * static_cast<double>(index)}
                   : at;
    };

    // The encode list, which is the outputs manager's spine: one row per encode with its
    // destinations hanging off it. This is the inspector's "N concurrent encode(s) asked of the
    // GPU" in a shape the operator can act on (ADR-0029).
    std::vector<EncodeRow> encode_rows;
    for (const ldoc::Encode& e : p.encodes) {
        EncodeRow row;
        row.id = id_str(e.id);
        row.name = qstr(e.name);
        row.canvasId = p.canvas(e.canvas) ? id_str(e.canvas) : QString{};
        row.canvasName = canvas_name(e.canvas);
        const ldoc::Canvas* c = p.canvas(e.canvas);
        const double w = e.rescale ? e.rescale->x : (c ? c->width : 0);
        const double h = e.rescale ? e.rescale->y : (c ? c->height : 0);
        row.resolution = w > 0 ? QStringLiteral("%1x%2")
                                     .arg(static_cast<long long>(w))
                                     .arg(static_cast<long long>(h))
                               : tr("no canvas");
        row.codec = qstr(e.encoder.codec);
        row.implementation = qstr(e.encoder.implementation);
        row.bitrateKbps = e.encoder.bitrate_kbps;
        row.preset = qstr(e.encoder.preset);
        for (const ldoc::Output& o : p.outputs) {
            if (o.encode == e.id)
                row.destinations.push_back(qstr(o.name));
        }
        const auto at = placed(e.position, kEncodeColumn, encode_rows.size());
        row.positionX = at.x;
        row.positionY = at.y;
        encode_rows.push_back(std::move(row));
    }
    encodes_.set_rows(std::move(encode_rows));

    // The audio bitstreams, the same shape as the video ones. Several destinations naming one
    // of these share it, exactly as they share a video encode (ADR-0029).
    std::vector<AudioEncodeRow> audio_encode_rows;
    for (const ldoc::AudioEncode& e : p.audio_encodes) {
        AudioEncodeRow row;
        row.id = id_str(e.id);
        row.name = qstr(e.name);
        row.busId = p.bus(e.bus) ? id_str(e.bus) : QString{};
        const ldoc::Bus* b = p.bus(e.bus);
        row.busName = b ? qstr(b->name) : QString{};
        row.codec = qstr(e.codec);
        row.bitrateKbps = e.bitrate_kbps;
        for (const ldoc::Output& o : p.outputs) {
            if (o.audio_encode && *o.audio_encode == e.id)
                row.destinations.push_back(qstr(o.name));
        }
        // Audio encodes continue the middle column below the video ones.
        const auto at = placed(e.position, kEncodeColumn,
                               p.encodes.size() + audio_encode_rows.size());
        row.positionX = at.x;
        row.positionY = at.y;
        audio_encode_rows.push_back(std::move(row));
    }
    audio_encodes_.set_rows(std::move(audio_encode_rows));

    std::vector<DeckRow> decks;
    for (const ldoc::Deck& d : p.decks) {
        DeckRow row;
        row.id = id_str(d.id);
        row.name = qstr(d.name);
        row.canvasName = canvas_name(d.canvas);
        row.programScene = scene_name(d.program_scene);
        row.previewScene = scene_name(d.preview_scene);
        row.programSceneId = d.program_scene ? id_str(*d.program_scene) : QString{};
        row.previewSceneId = d.preview_scene ? id_str(*d.preview_scene) : QString{};
        row.studioMode = d.studio_mode;
        row.transition = qstr(d.transition);
        row.transitionMs = d.transition_ms;
        for (const ldoc::Canvas& c : p.canvases) {
            if (c.id == d.canvas)
                row.hasEmergencyScene = c.emergency_scene.has_value();
        }
        decks.push_back(std::move(row));
    }
    decks_.set_rows(std::move(decks));

    std::vector<OutputRow> outputs;
    for (const ldoc::Output& o : p.outputs) {
        OutputRow row;
        row.id = id_str(o.id);
        row.encodeId = p.encode(o.encode) ? id_str(o.encode) : QString{};
        row.name = qstr(o.name);
        // An output names an encode and the encode names the canvas, so both are one hop
        // away now (ADR-0029). The row shows the encode's settings because that is what this
        // destination actually receives -- and if another output names the same encode, these
        // are the same numbers on both rows, which is true rather than a display bug.
        const ldoc::Encode* enc = p.encode(o.encode);
        row.canvasName = enc ? canvas_name(enc->canvas) : QStringLiteral("(missing encode)");
        row.encodeName = enc ? qstr(enc->name) : QString{};
        // The canvas name says the wrong resolution whenever the encode rescales, and
        // rescaling is the ordinary case: 1080p to Twitch off a 1440p canvas. Show what
        // actually leaves the encoder.
        if (enc) {
            const ldoc::Canvas* c = p.canvas(enc->canvas);
            const double w = enc->rescale ? enc->rescale->x : (c ? c->width : 0);
            const double h = enc->rescale ? enc->rescale->y : (c ? c->height : 0);
            row.resolution = QStringLiteral("%1x%2")
                                 .arg(static_cast<long long>(w))
                                 .arg(static_cast<long long>(h));
        }
        // An encode feeding more than one destination is the whole point of ADR-0029, and
        // two rows carrying the same numbers do not say it -- two separate encodes
        // configured alike look exactly the same. Name the others.
        if (enc) {
            for (const ldoc::Output& other : p.outputs) {
                if (other.id != o.id && other.encode == o.encode)
                    row.sharedWith.push_back(qstr(other.name));
            }
        }
        row.codec = enc ? qstr(enc->encoder.codec) : QString{};
        row.implementation = enc ? qstr(enc->encoder.implementation) : QString{};
        row.bitrateKbps = enc ? enc->encoder.bitrate_kbps : 0;
        const auto kind = ldoc::to_string(o.destination.kind);
        row.destinationKind = QString::fromUtf8(kind.data(),
                                                static_cast<qsizetype>(kind.size()));
        row.serviceIcon = Connectors::iconFor(
            o.destination.service.empty() ? QStringLiteral("rtmp") : qstr(o.destination.service),
            row.destinationKind);
        row.url = qstr(o.destination.url);
        // The *name* of a credential. The project format has no field for the credential
        // itself, so there is nothing here to leak (ADR-0022).
        row.credentialRef = qstr(o.destination.credential_ref);
        row.enabled = armed(p, o);
        row.misconfigured = o.enabled && o.destination.url.empty() &&
                            o.destination.kind != ldoc::DestinationKind::File &&
                            o.destination.kind != ldoc::DestinationKind::Replay;
        if (o.audio_encode) {
            row.audioEncodeId = id_str(*o.audio_encode);
            const ldoc::AudioEncode* a = p.audio_encode(*o.audio_encode);
            row.audioEncodeName = a ? qstr(a->name) : QString{};
        }
        const auto at = placed(o.position, kOutputColumn, outputs.size());
        row.positionX = at.x;
        row.positionY = at.y;
        outputs.push_back(std::move(row));
    }
    outputs_.set_rows(std::move(outputs));

    emit changed();
    emit selectionChanged();
    // Only real edits make the document dirty -- takes do not -- so a scene change never arms a
    // save. Nothing is saved while recording or streaming; setLive(false) catches up.
    if (!session_->path().empty() && session_->dirty() && !live_)
        autosave_.start(preference("autosaveSeconds").toInt() * 1000);
}

void Document::run(const ldoc::Command& command) {
    const auto r = session_->run(command);
    if (!r)
        emit notice(qstr(r.error()));
    // No rebuild here: the session's notification does it. Updating from the return value is
    // what ADR-0024 forbids, because a remote session may return before the change has landed.
}

// ---- selection --------------------------------------------------------------------------------

void Document::selectScene(const QString& id) {
    // A scene names its canvas, so a bare "select this scene" can route itself. Keeps every
    // existing caller -- and the favourites panel, which deliberately spans canvases --
    // working without each one having to know which canvas it just reached into.
    const auto parsed = parse_id(id);
    const ldoc::Scene* s = parsed ? session_->project().scene(*parsed) : nullptr;
    selectSceneOn(s ? id_str(s->canvas) : current_canvas_, id);
}

void Document::selectNode(const QString& id) {
    // A plain select collapses the selection to one. Every caller that was written before
    // multi-select means "this node and nothing else", and that is still what it does.
    if (selected_node_ == id && also_selected_.isEmpty())
        return;
    selected_node_ = id;
    also_selected_.clear();
    selection_anchor_ = id;
    emit selectionChanged();
}

QStringList Document::selectedNodes() const {
    QStringList out;
    if (selected_node_.isEmpty() && also_selected_.isEmpty())
        return out;
    // In scene order rather than click order: what acts on this -- grouping especially --
    // cares which is topmost, and the operator reads the list top to bottom.
    const ldoc::Scene* s = current_scene();
    if (!s) {
        if (!selected_node_.isEmpty())
            out << selected_node_;
        return out << also_selected_;
    }
    ldoc::visit(s->roots, [&](const ldoc::Node& n) {
        const QString id = id_str(n.id);
        if (id == selected_node_ || also_selected_.contains(id))
            out << id;
    });
    return out;
}

void Document::selectNodeExtended(const QString& canvasId, const QString& nodeId, bool ctrl,
                                  bool shift) {
    const QString key = canvas_key(canvasId);
    if (current_canvas_ != key) {
        current_canvas_ = key;
        emit canvasChanged();
        // A selection does not survive moving to another canvas's panel: the nodes it names
        // are not in the scene being shown.
        selected_node_.clear();
        also_selected_.clear();
        selection_anchor_.clear();
    }

    if (!ctrl && !shift) {
        selectNode(nodeId);
        return;
    }

    if (ctrl) {
        // Toggle. Taking away the node panels are following moves them to whatever is left,
        // rather than leaving them pointed at something no longer selected.
        if (nodeId == selected_node_) {
            selected_node_ = also_selected_.isEmpty() ? QString{} : also_selected_.takeLast();
        } else if (also_selected_.removeAll(nodeId) == 0) {
            if (!selected_node_.isEmpty())
                also_selected_ << selected_node_;
            selected_node_ = nodeId;
        }
        selection_anchor_ = selected_node_;
        emit selectionChanged();
        return;
    }

    // Shift: everything between the anchor and here, in scene order. A flat run through the
    // tree, so a range that starts outside a group and ends inside one takes the nodes in
    // between -- which is what the list on screen shows and therefore what was meant.
    const ldoc::Scene* s = current_scene();
    if (!s || selection_anchor_.isEmpty()) {
        selectNode(nodeId);
        return;
    }
    QStringList order;
    const auto* model = static_cast<NodeModel*>(nodesFor(key));
    for (const auto& row : model->rows())
        order << row.id;
    const qsizetype from = order.indexOf(selection_anchor_);
    const qsizetype to = order.indexOf(nodeId);
    if (from < 0 || to < 0) {
        selectNode(nodeId);
        return;
    }
    also_selected_.clear();
    for (qsizetype i = std::min(from, to); i <= std::max(from, to); ++i) {
        if (order[i] != nodeId)
            also_selected_ << order[i];
    }
    // The clicked node leads, so the panels follow where the pointer last was. The anchor
    // stays put, so dragging the range back and forth keeps measuring from the same end.
    selected_node_ = nodeId;
    emit selectionChanged();
}

// ---- canvases ---------------------------------------------------------------------------------

ldoc::Encode Document::defaultEncode(const ldoc::Canvas& canvas) {
    ldoc::Encode e;
    e.id = ldoc::Id::generate();
    e.canvas = canvas.id;
    e.name = canvas.name + " Output";
    const std::int64_t kbps = preference("videoKbps").toInt();
    e.encoder.bitrate_kbps = static_cast<std::int32_t>(kbps);
    e.encoder.keyframe_interval_ms =
        static_cast<std::int32_t>(std::lround(preference("keyframeSeconds").toDouble() * 1000));
#ifdef _WIN32
    e.encoder.implementation = "mediafoundation";
#endif
    // "hevc/nvenc" or "hevc/vaapi/<card>", or nothing for the one every machine has.
    if (const QString chosen = preference("encoder").toString(); chosen.contains('/')) {
        e.encoder.codec = to_std(chosen.section('/', 0, 0));
        e.encoder.implementation = to_std(chosen.section('/', 1, 1));
        if (const QString card = chosen.section('/', 2); !card.isEmpty())
            e.encoder.extra["encoder.device"] = to_std(card);
    }
#ifndef _WIN32
    const auto card = e.encoder.extra;
    const bool nvenc = e.encoder.implementation == "nvenc";
    e.encoder.preset = e.encoder.implementation == "x264" ? "medium" : nvenc ? "p5" : "";
    e.encoder.extra = {{"x264.custom_buffer", false}, {"x264.buffer_kbps", kbps},
        {"x264.profile", std::string{"main"}}, {"x264.tune", std::string{"film"}},
        {"audio.codec", std::string{"aac"}}, {"audio.bitrate_kbps", std::int64_t{preference("audioKbps").toInt()}},
        {"audio.track", std::int64_t{1}}, {"audio.vod_track", std::int64_t{0}}};
    e.encoder.extra.insert(card.begin(), card.end());
    if (nvenc)
        e.encoder.extra["nvenc.profile"] = std::string{e.encoder.codec == "h264" ? "high" : "main"};
    const bool vertical = canvas.height > canvas.width;
    const double scale = std::min({1.0, (vertical ? 1080.0 : 1920.0) / canvas.width,
                                  (vertical ? 1920.0 : 1080.0) / canvas.height});
    e.rescale = ldoc::Vec2{std::max(2.0, std::floor(canvas.width * scale / 2) * 2),
                          std::max(2.0, std::floor(canvas.height * scale / 2) * 2)};
#endif
    return e;
}

void Document::addCanvas(const QString& name, bool vertical) {
    const int across = preference("canvasWidth").toInt();
    const int down = preference("canvasHeight").toInt();
    addCanvas(name, vertical ? std::min(across, down) : std::max(across, down),
              vertical ? std::max(across, down) : std::min(across, down),
              preferred_rate("canvasRate").hz(), true);
}

void Document::addCanvas(const QString& name, int width, int height, double fps, bool connected) {
    if (!(fps >= 1 && fps <= 240)) {
        emit notice(tr("A canvas runs at 1 to 240 frames per second."));
        return;
    }
    const auto& p = session_->project();
    ldoc::Canvas c;
    c.id = ldoc::Id::generate();
    c.name = name.isEmpty() ? std::string{"Canvas"} : to_std(name);
    c.width = width & ~1; // 4:2:0 video has no odd sizes.
    c.height = height & ~1;
    // 29.97 stands for 30000/1001, and any other rate is what was typed, to a thousandth.
    if (const double whole = std::round(fps * 1.001); std::abs(fps * 1.001 - whole) < 0.002)
        c.fps = ldoc::Fps::ntsc(static_cast<int>(whole));
    else {
        const int num = static_cast<int>(std::lround(fps * 1000)), shared = std::gcd(num, 1000);
        c.fps = {num / shared, 1000 / shared};
    }
    const auto id = id_str(c.id);
    if (!connected) {
        run(ldoc::AddCanvas{c, p.canvases.size()});
        selectCanvas(id);
        return;
    }
    auto e = defaultEncode(c);
    ldoc::Output o;
    o.id = ldoc::Id::generate();
    o.name = c.name;
    o.encode = e.id;
    e.position = below_encoders(p);
    o.position = below_outputs(p);
    run(ldoc::make_batch({ldoc::AddCanvas{c, p.canvases.size()},
        ldoc::AddEncode{e, p.encodes.size()}, ldoc::AddOutput{o, p.outputs.size()}}, "Add canvas"));
    selectCanvas(id);
}

void Document::removeCanvas(const QString& id) {
    const auto parsed = parse_id(id);
    if (!parsed) return;
    const auto& p = session_->project();
    std::vector<ldoc::Command> steps;
    for (const auto& deck : p.decks)
        if (deck.canvas == *parsed) steps.push_back(ldoc::RemoveDeck{deck.id});
    for (const auto& e : p.encodes) {
        if (e.canvas != *parsed) continue;
        for (const auto& o : p.outputs)
            if (o.encode == e.id) steps.push_back(ldoc::RemoveOutput{o.id});
        steps.push_back(ldoc::RemoveEncode{e.id});
    }
    steps.push_back(ldoc::RemoveCanvas{*parsed});
    run(ldoc::make_batch(std::move(steps), "Remove canvas"));
    if (current_canvas_ == id && !session_->project().canvas(*parsed)) {
        const auto* fallback = current_canvas();
        selectCanvas(fallback ? id_str(fallback->id) : QString{});
    }
}

void Document::edit_canvas(const QString& id, const std::function<void(ldoc::Canvas&)>& change) {
    const auto parsed = parse_id(id);
    if (!parsed)
        return;
    const ldoc::Canvas* existing = session_->project().canvas(*parsed);
    if (!existing)
        return;
    ldoc::Canvas next = *existing;
    change(next);
    if (next == *existing)
        return;
    run(ldoc::SetCanvas{std::move(next)});
}

void Document::renameCanvas(const QString& id, const QString& name) {
    if (name.isEmpty())
        return;
    edit_canvas(id, [&](ldoc::Canvas& c) { c.name = to_std(name); });
}

void Document::setCanvasSize(const QString& id, int width, int height) {
    if (width <= 0 || height <= 0)
        return;
    edit_canvas(id, [&](ldoc::Canvas& c) {
        c.width = width;
        c.height = height;
    });
}

void Document::setCanvasFps(const QString& id, int num, int den) {
    if (num <= 0 || den <= 0)
        return;
    edit_canvas(id, [&](ldoc::Canvas& c) {
        c.fps.num = num;
        c.fps.den = den;
    });
}

// ---- scene links ------------------------------------------------------------------------------

QVariantList Document::sceneLinkCanvases() const {
    QVariantList out;
    const auto& canvases = session_->project().canvases;
    for (std::size_t i = 1; i < canvases.size(); ++i)
        out.push_back(QVariantMap{{QStringLiteral("id"), id_str(canvases[i].id)},
                                  {QStringLiteral("name"), qstr(canvases[i].name)}});
    return out;
}

int Document::sceneLinkCount(const QString& sceneId) const {
    const auto parsed = parse_id(sceneId);
    if (!parsed)
        return 0;
    int n = 0;
    for (const ldoc::SceneLink& l : session_->project().scene_links) {
        if (l.to == *parsed)
            ++n;
    }
    return n;
}

QVariantList Document::mainScenesForLink(const QString& sceneId) const {
    QVariantList out;
    const ldoc::Project& p = session_->project();
    const auto parsed = parse_id(sceneId);
    if (!parsed || p.canvases.empty())
        return out;
    const ldoc::Scene* target = p.scene(*parsed);
    if (!target || target->canvas == p.canvases.front().id)
        return out; // Main has no link control at all.

    for (const ldoc::Scene& s : p.scenes) {
        if (s.canvas != p.canvases.front().id)
            continue;
        QVariantMap row;
        row[QStringLiteral("id")] = id_str(s.id);
        row[QStringLiteral("name")] = qstr(s.name);
        bool ticked = false;
        QString taken_by;
        for (const ldoc::SceneLink& l : p.scene_links) {
            if (l.from != s.id)
                continue;
            if (l.to == target->id) {
                ticked = true;
                continue;
            }
            // Already cueing something else on *this* canvas. Ticking it here moves the link,
            // and the popup says so before the operator presses Link (ADR-0027 amendment).
            const ldoc::Scene* other = p.scene(l.to);
            if (other && other->canvas == target->canvas)
                taken_by = qstr(other->name);
        }
        row[QStringLiteral("ticked")] = ticked;
        row[QStringLiteral("takenBy")] = taken_by;
        out.push_back(row);
    }
    return out;
}

void Document::commitSceneLinks(const QString& sceneId, const QStringList& mainSceneIds) {
    const ldoc::Project& p = session_->project();
    const auto parsed = parse_id(sceneId);
    if (!parsed || p.canvases.empty())
        return;
    const ldoc::Scene* target = p.scene(*parsed);
    if (!target || target->canvas == p.canvases.front().id)
        return;

    std::vector<ldoc::Id> wanted;
    for (const QString& s : mainSceneIds) {
        const auto id = parse_id(s);
        const auto* source = id ? p.scene(*id) : nullptr;
        if (!source || source->canvas != p.canvases.front().id)
            return;
        if (std::find(wanted.begin(), wanted.end(), *id) == wanted.end())
            wanted.push_back(*id);
    }
    const auto is_wanted = [&](const ldoc::Id& id) {
        return std::find(wanted.begin(), wanted.end(), id) != wanted.end();
    };

    std::vector<ldoc::Command> steps;
    QStringList moved;

    // Removals first, and that ordering is the whole trick. A tick that moves a link needs the
    // old one gone before the new one is added, or the one-cue-per-canvas rule refuses it --
    // and a batch that is refused half way through is a batch that did nothing.
    for (const ldoc::SceneLink& l : p.scene_links) {
        const ldoc::Scene* from = p.scene(l.from);
        const ldoc::Scene* to = p.scene(l.to);
        if (!from || !to)
            continue;
        if (l.to == target->id && !is_wanted(l.from)) {
            steps.push_back(ldoc::RemoveSceneLink{l.id}); // unticked
            continue;
        }
        if (l.to != target->id && to->canvas == target->canvas && is_wanted(l.from)) {
            steps.push_back(ldoc::RemoveSceneLink{l.id}); // moved here from another scene
            moved.push_back(QStringLiteral("%1 (was bringing up %2)")
                                .arg(qstr(from->name), qstr(to->name)));
        }
    }

    std::size_t at = p.scene_links.size() - steps.size();
    for (const ldoc::Id& from : wanted) {
        bool already = false;
        for (const ldoc::SceneLink& l : p.scene_links)
            already = already || (l.from == from && l.to == target->id);
        if (already)
            continue;
        steps.push_back(ldoc::AddSceneLink{ldoc::SceneLink{ldoc::Id::generate(), from, target->id},
                                           at});
        ++at;
    }

    if (steps.empty())
        return;
    // Each link, unlink, or move is one undo step, including all affected relationships.
    const QString target_name = qstr(target->name);
    run(ldoc::make_batch(std::move(steps), "Link scenes"));
    if (!moved.isEmpty())
        emit notice(QStringLiteral("Moved to \"%1\": %2")
                        .arg(target_name, moved.join(QStringLiteral("; "))));
}

// ---- scenes -----------------------------------------------------------------------------------

void Document::activateScene(const QString& id) {
    const auto parsed = parse_id(id);
    const auto& project = session_->project();
    const auto* scene = parsed ? project.scene(*parsed) : nullptr;
    if (!scene) return;
    const auto canvas = scene->canvas;
    const auto* surface = project.canvas(canvas);
    if (!surface) {
        emit notice(QStringLiteral("This scene's canvas is missing."));
        return;
    }
    // Re-clicking Main also reasserts its cues after a target was changed independently.
    const bool needs_cue = std::any_of(project.scene_links.begin(), project.scene_links.end(),
        [&](const auto& link) {
            const auto* target = link.from == *parsed ? project.scene(link.to) : nullptr;
            if (!target) return false;
            const auto deck = std::find_if(project.decks.begin(), project.decks.end(),
                [&](const auto& d) { return d.canvas == target->canvas; });
            return deck == project.decks.end() || deck->program_scene != link.to;
        });
    std::optional<ldoc::Command> command;
    for (const auto& deck : project.decks) {
        if (deck.canvas != canvas) continue;
        if (deck.studio_mode && !project.canvases.empty() &&
            canvas == project.canvases.front().id) {
            if (deck.preview_scene != parsed)
                command = ldoc::SetDeckPreview{deck.id, *parsed};
        } else if (deck.program_scene != parsed || needs_cue)
            command = ldoc::SetDeckProgram{deck.id, *parsed};
        selectSceneOn(id_str(canvas), id);
        if (command) run(*command);
        return;
    }
    ldoc::Deck deck;
    deck.id = ldoc::Id::generate();
    deck.name = surface->name;
    deck.canvas = canvas;
    deck.program_scene = *parsed;
    const auto index = project.decks.size();
    selectSceneOn(id_str(canvas), id);
    run(ldoc::AddDeck{std::move(deck), index});
}

void Document::addScene(const QString& name) {
    addSceneOn(current_canvas_, name);
}

void Document::selectNodeOn(const QString& canvasId, const QString& nodeId) {
    const QString key = canvas_key(canvasId);
    if (current_canvas_ != key) {
        current_canvas_ = key;
        emit canvasChanged();
    }
    selectNode(nodeId);
}

void Document::addSceneOn(const QString& canvasId, const QString& name) {
    const auto parsed = parse_id(canvas_key(canvasId));
    const ldoc::Canvas* canvas = parsed ? session_->project().canvas(*parsed) : nullptr;
    if (!canvas)
        return;
    ldoc::Scene s;
    s.id = ldoc::Id::generate();
    s.name = name.isEmpty() ? std::string{"Scene"} : to_std(name);
    // The canvas whose list the + was pressed in. Every canvas has its own scenes panel, so
    // there is no guessing left to do here (ADR-0027).
    s.canvas = canvas->id;
    const QString id = id_str(s.id);
    run(ldoc::AddScene{std::move(s), session_->project().scenes.size()});
    selectScene(id);
}

void Document::removeScene(const QString& id) {
    const auto parsed = parse_id(id);
    if (parsed)
        run(ldoc::RemoveScene{*parsed});
}

void Document::renameScene(const QString& id, const QString& name) {
    const auto parsed = parse_id(id);
    if (parsed)
        run(ldoc::RenameScene{*parsed, to_std(name)});
}

void Document::duplicateScene(const QString& id) {
    const auto parsed = parse_id(id);
    const ldoc::Scene* s = parsed ? session_->project().scene(*parsed) : nullptr;
    if (!s)
        return;
    ldoc::Scene copy = ldoc::duplicate_scene(*s, s->name + " copy");
    const QString new_id = id_str(copy.id);
    run(ldoc::AddScene{std::move(copy), session_->project().scenes.size()});
    selectScene(new_id);
}

void Document::setSceneFavourite(const QString& id, bool favourite) {
    const auto parsed = parse_id(id);
    if (parsed)
        run(ldoc::SetSceneFavourite{*parsed, favourite});
}

void Document::reorderScene(const QString& id, const QString& target, bool after, bool favourites) {
    const auto source_id = parse_id(id), target_id = parse_id(target);
    const auto& project = session_->project();
    const auto* source = source_id ? project.scene(*source_id) : nullptr;
    const auto* destination = target_id ? project.scene(*target_id) : nullptr;
    if (!source || !destination || id == target ||
        (favourites ? !source->favourite || !destination->favourite
                    : source->canvas != destination->canvas)) return;
    QStringList order;
    if (favourites) {
        for (const auto& row : favourites_.rows()) order.append(row.id);
    } else {
        for (const auto& scene : project.scenes) order.append(id_str(scene.id));
    }
    const auto from = order.indexOf(id);
    auto to = order.indexOf(target) + (after ? 1 : 0);
    if (from < 0 || order.indexOf(target) < 0) return;
    if (from < to) --to;
    if (from == to) return;
    order.move(from, to);
    if (!favourites) {
        QStringList saved_favourites;
        for (const auto& row : favourites_.rows()) saved_favourites.append(row.id);
        auto settings = project.settings;
        settings.extra["ui.favourite-scene-order"] = QJsonDocument(QJsonArray::fromStringList(saved_favourites))
            .toJson(QJsonDocument::Compact).toStdString();
        if (saved_favourites.isEmpty() || settings == project.settings)
            run(ldoc::MoveScene{*source_id, static_cast<std::size_t>(to)});
        else
            run(ldoc::make_batch({ldoc::MoveScene{*source_id, static_cast<std::size_t>(to)},
                                 ldoc::SetProjectSettings{std::move(settings)}}, "Reorder scenes"));
        return;
    }
    auto settings = project.settings;
    settings.extra["ui.favourite-scene-order"] =
        QJsonDocument(QJsonArray::fromStringList(order)).toJson(QJsonDocument::Compact).toStdString();
    run(ldoc::SetProjectSettings{std::move(settings)});
}

void Document::moveSceneInList(const QString& id, int delta, bool favourites) {
    const auto parsed = parse_id(id);
    const auto& project = session_->project();
    const auto* source = parsed ? project.scene(*parsed) : nullptr;
    if (!source || (delta != -1 && delta != 1)) return;
    QStringList order;
    if (favourites) {
        for (const auto& row : favourites_.rows()) order.append(row.id);
    } else {
        for (const auto& scene : project.scenes)
            if (scene.canvas == source->canvas) order.append(id_str(scene.id));
    }
    const auto from = order.indexOf(id), to = from + delta;
    if (from >= 0 && to >= 0 && to < order.size())
        reorderScene(id, order[to], delta > 0, favourites);
}

void Document::moveScene(const QString& id, int delta) {
    const auto parsed = parse_id(id);
    if (!parsed || delta == 0)
        return;
    const auto& scenes = session_->project().scenes;
    const auto it = std::find_if(scenes.begin(), scenes.end(),
                                 [&parsed](const ldoc::Scene& s) { return s.id == *parsed; });
    if (it == scenes.end())
        return;
    const auto from = static_cast<std::ptrdiff_t>(it - scenes.begin());
    const auto to = from + delta;
    if (to < 0 || to >= static_cast<std::ptrdiff_t>(scenes.size()))
        return; // already at the end, which is not an error
    run(ldoc::MoveScene{*parsed, static_cast<std::size_t>(to)});
}

QStringList Document::emergencySceneProblems(const QString& id) const {
    QStringList out;
    const auto parsed = parse_id(id);
    if (!parsed)
        return out;
    for (const ldoc::Problem& p : ldoc::check_emergency_scene(session_->project(), *parsed))
        out << qstr(p.message);
    return out;
}

void Document::setEmergencyScene(const QString& id) {
    const auto parsed = parse_id(id);
    // The canvas comes from the scene, not from whichever canvas happens to be current. A
    // scene belongs to exactly one canvas, so "which canvas is this the safety net for" has
    // one answer and it is not a question the operator should be able to get wrong by having
    // the wrong panel focused (ADR-0025, ADR-0027).
    const ldoc::Scene* s = parsed ? session_->project().scene(*parsed) : nullptr;
    const ldoc::Canvas* canvas = s ? session_->project().canvas(s->canvas) : nullptr;
    if (!parsed || !canvas)
        return;
    // The command would accept this regardless -- ADR-0023 -- so the check belongs here, in the
    // designation flow, where there is a human to tell.
    for (const ldoc::Problem& p : ldoc::check_emergency_scene(session_->project(), *parsed))
        emit notice(qstr(p.message));
    run(ldoc::SetCanvasEmergencyScene{canvas->id, *parsed});
}

// ---- inputs -------------------------------------------------------------------------------

namespace {

/// sRGB hex, which is what a human types and reads. The conversion to scene-linear happens in
/// `Rgba` and nowhere else (ldoc/types.hpp), so this stays a pure spelling change.
QString hex_of(const ldoc::Rgba& rgba) {
    const auto c = rgba.to_srgb8();
    return QStringLiteral("#%1%2%3")
        .arg(c[0], 2, 16, QLatin1Char('0'))
        .arg(c[1], 2, 16, QLatin1Char('0'))
        .arg(c[2], 2, 16, QLatin1Char('0'));
}

/// The other direction. Returns nothing for anything it cannot read, rather than black: a typo
/// in a hex field silently turning a card black is the kind of thing nobody notices until the
/// show.
std::optional<ldoc::Rgba> hex_to_rgba(const QString& text) {
    QString hex = text.trimmed();
    if (hex.startsWith(QLatin1Char('#')))
        hex = hex.mid(1);
    if (hex.size() != 6 && hex.size() != 8)
        return std::nullopt;
    bool ok = false;
    const uint packed = hex.toUInt(&ok, 16);
    if (!ok)
        return std::nullopt;
    if (hex.size() == 6) {
        return ldoc::Rgba::from_srgb8(static_cast<std::uint8_t>((packed >> 16) & 0xFFu),
                                      static_cast<std::uint8_t>((packed >> 8) & 0xFFu),
                                      static_cast<std::uint8_t>(packed & 0xFFu));
    }
    return ldoc::Rgba::from_srgb8(static_cast<std::uint8_t>((packed >> 24) & 0xFFu),
                                  static_cast<std::uint8_t>((packed >> 16) & 0xFFu),
                                  static_cast<std::uint8_t>((packed >> 8) & 0xFFu),
                                  static_cast<std::uint8_t>(packed & 0xFFu));
}

QString swatch_of(const ldoc::Source& src) {
    // Only a colour source, where the colour *is* the picture. A text source also carries a
    // `color` -- the colour of its glyphs -- and reading that as a swatch painted the whole tile
    // in the font colour, which said nothing about the text and hid the real thumbnail behind it.
    if (src.type != "source.color")
        return {};
    const auto it = src.settings.find("color");
    if (it == src.settings.end())
        return {};
    const auto* rgba = std::get_if<ldoc::Rgba>(&it->second);
    return rgba ? hex_of(*rgba) : QString{};
}

/// One row of a source type's settings panel.
///
/// A table rather than a class per type. Ten of these are a description of what a source *is*,
/// and a description is easier to read, review and extend as data than as code -- the render
/// process will eventually be handed exactly these keys, and a table is what can be compared
/// against what it accepts.
struct FieldSpec {
    /// The key in `Source::settings`. Empty for a note.
    const char* key;
    /// What the field is called -- or, for a note, the whole line of prose.
    const char* label;
    /// "text", "path", "bool", "int", "choice", "colour", or "note".
    const char* kind;
    /// The default for text, path, choice and colour.
    const char* text = "";
    bool flag = false;
    std::int64_t number = 0;
    /// A "choice" field's options, separated by '|'.
    const char* choices = "";
    /// Printed after an "int" field: a unit, not a value.
    const char* suffix = "";
};

// A note is honest about what this build cannot do, placed above the field it is about rather
// than collected at the top where nobody reads it.

constexpr FieldSpec kMedia[] = {
    {"localFile", "File", "path", "", false, 0, "", ""},
    {"ignoreAudio", "Ignore Audio", "bool", "", false},
    {"useCache", "Use caching", "bool", "", true},
    // Looping by default is not a preference. `check_emergency_scene` reads this key by name
    // and warns when it is off, and a clip that plays once is a safety net that expires.
    {"loop", "Loop", "bool", "", true},
    {"",
     "A media source in an emergency scene has to loop, or the safety net runs out part "
     "way through the emergency (ADR-0025).",
     "note"},
    {"clearOnEnd", "Show nothing when playback ends", "bool", "", true},
    {"hardwareDecode", "Use hardware decoding when available", "bool", "", true},
    {"restartOnActivate", "Restart playback when source becomes active", "bool", "", true},
    {"closeWhenInactive", "Close file when inactive (slower scene switches)", "bool", "", false},
#ifdef _WIN32
    {"",
     "Windows Qt playback supports installed codecs. Transparent WebM alpha is not supported by "
     "this decoder.",
     "note"},
#else
    {"", "Transparent VP8/VP9 WebM uses software decoding to preserve alpha.", "note"},
#endif
    {"speedPercent", "Speed", "int", "", false, 100, "", "%"},
    {"width", "Output width", "int", "", false, 1920, "", "px"},
    {"height", "Output height", "int", "", false, 1080, "", "px"},
    {"",
     "Inactive media stays loaded by default. Video keeps its aspect ratio inside the output box.",
     "note"},
};

constexpr FieldSpec kSlideshow[] = {
    {"files", "Image paths (one per line)", "multiline"},
    {"useCache", "Use caching", "bool", "", true},
    {"intervalMs", "Slide duration", "int", "", false, 5000, "", "ms"},
    {"loop", "Loop", "bool", "", true},
    {"width", "Output width", "int", "", false, 1920, "", "px"},
    {"height", "Output height", "int", "", false, 1080, "", "px"},
};

constexpr FieldSpec kPlaylist[] = {
    {"files", "Media paths (one per line)", "multiline"},
    {"ignoreAudio", "Ignore Audio", "bool", "", false},
    {"useCache", "Use caching", "bool", "", true},
    {"loop", "Loop", "bool", "", true},
    {"clearOnEnd", "Show nothing when playback ends", "bool", "", true},
    {"hardwareDecode", "Use hardware decoding when available", "bool", "", true},
    {"restartOnActivate", "Restart playback when source becomes active", "bool", "", true},
    {"closeWhenInactive", "Close file when inactive (slower scene switches)", "bool", "", false},
#ifdef _WIN32
    {"",
     "Windows Qt playback supports installed codecs. Transparent WebM alpha is not supported by "
     "this decoder.",
     "note"},
#else
    {"", "Transparent VP8/VP9 WebM uses software decoding to preserve alpha.", "note"},
#endif
    {"speedPercent", "Speed", "int", "", false, 100, "", "%"},
    {"width", "Output width", "int", "", false, 1920, "", "px"},
    {"height", "Output height", "int", "", false, 1080, "", "px"},
};

constexpr FieldSpec kImage[] = {
    {"file", "Image file", "path"},
    {"useCache", "Use caching", "bool", "", true},
    {"unloadWhenHidden", "Unload the image when it is not showing", "bool", "", false},
    {"alphaLinear", "Apply alpha in linear space", "bool", "", false},
};

constexpr FieldSpec kText[] = {
    {"text", "Text", "multiline"},
    // "font" draws family, style and a preview as one row. The style is written to `fontStyle`,
    // which has no spec of its own: it is not separately settable, because the styles a family
    // has depend on the family and a fixed list would offer faces that do not exist.
    {"font", "Font", "font", "Sans"},
    {"size", "Size", "int", "", false, 48, "", "px"},
    {"color", "Colour", "colour", "#ffffff"},
    // No width/height: the surface is whatever the laid-out text measures, so the type size is
    // the only thing that sets scale. A fixed surface meant a text layer drawn larger than it
    // was scaled up, measured at 3.1x softer glyph edges on a 4K canvas.
    {"wrap", "Wrap long lines", "bool", "", false},
    {"wrapAt", "Wrap at", "int", "", false, 0, "", "px"},
    {"",
     "Off, the text is one line however long it gets. On, a wrap width of 0 wraps at nothing, "
     "so set the width you want the lines to break at.",
     "note"},
    {"alignment", "Line alignment", "choice", "Left", false, 0, "Left|Centre|Right"},
    {"",
     "Which edge the lines line up on, once wrapping has made more than one of them.",
     "note"},
};

constexpr FieldSpec kColour[] = {
    {"color", "Colour", "colour", "#3b82f6"},
    {"width", "Width", "int", "", false, 1920, "", "px"},
    {"height", "Height", "int", "", false, 1080, "", "px"},
};

// Which screen, and which window, are chosen by the portal picker at capture time and cannot be
// chosen here: a Wayland client is not told what is on the machine and may not pick for itself
// (ADR-0003). That is a property of the platform, not a gap in this build, so it is stated as
// such rather than left as an empty dropdown.
#ifdef _WIN32
constexpr FieldSpec kScreen[] = {
    {"",
     "Windows Desktop Duplication: select an SDR display. Rotation and cursor composition are "
     "supported. Capture stops while this source is hidden.",
     "note"},
    {"output", "Screen", "choice"},
    {"captureConsent", "Allow this project to capture the selected screen", "bool", "", false},
    {"showCursor", "Show the cursor", "bool", "", true},
};
#else
constexpr FieldSpec kScreen[] = {
    // The note this replaces said a Wayland client cannot choose a screen for itself. That was
    // true when the portal was the only backend; ADR-0011 then measured both and made
    // ext-image-copy-capture-v1 primary, and it names an output directly with no picker.
    {"", "Which monitor to capture. The list is what the compositor says is connected right "
         "now, so unplugging one changes it; a project naming a screen that has gone keeps the "
         "name and reports the source as not drawn rather than quietly capturing another "
         "(ADR-0041).", "note"},
    // Filled at runtime by screen_choices(): the options are monitors, which no compile-time
    // table can know. The stored value stays the bare connector ("DP-1") rather than the label
    // shown here, because that is what the capture path resolves and what survives a restart.
    {"output", "Screen", "choice"},
    {"showCursor", "Show the cursor", "bool", "", true},
    {"pauseWhenHidden", "Stop capturing while the source is not on screen", "bool", "", true},
};

#endif

#ifdef _WIN32
constexpr FieldSpec kWindow[] = {
    {"",
     "Windows Graphics Capture selects one window. Game Capture uses the same path; exclusive "
     "fullscreen hooking is unavailable. Duplicate window titles must be made unique. Reselect a "
     "closed window.",
     "note"},
    {"window", "Window", "choice"},
    {"captureConsent", "Allow this project to capture the selected window", "bool", "", false},
};
#else
constexpr FieldSpec kWindow[] = {
#ifdef __APPLE__
    {"", "Capture one window, or a game, through ScreenCaptureKit, including while it is covered "
         "or on another Space. Resizing the window follows it. Allow "
         "MunkiCast under Screen & System Audio Recording in Privacy & Security. Choose the "
         "window again after the application closes and reopens.", "note"},
#else
    {"", "Capture a window through the Wayland compositor. Game Capture uses this same path. "
         "Choose it again after the application closes and reopens.", "note"},
#endif
    {"window", "Window", "choice"},
    {"showCursor", "Show the cursor", "bool", "", true},
};

#endif

#ifdef _WIN32
constexpr FieldSpec kCamera[] = {
    {"",
     "Windows camera/capture-card driver. Select the exact device and audio input. Auto uses the "
     "driver mode; explicit modes must be supported. Audio never falls back to the microphone.",
     "note"},
    {"device", "Video device", "choice"},
    {"audioDevice", "Audio input", "choice", "default"},
    {"videoFormat", "Video format", "choice", "Auto", false, 0, "Auto"},
    {"resolution", "Resolution", "choice", "Auto", false, 0,
     "Auto|3840x2160|2560x1440|1920x1080|1280x720|960x540|640x480"},
    {"frameRate", "Frame rate", "choice", "Auto", false, 0, "Auto|120|60|59.94|50|30|29.97|25|24"},
    {"deactivateWhenHidden", "Deactivate when hidden", "bool", "", false},
};
#else
constexpr FieldSpec kCamera[] = {
#ifdef __APPLE__
    {"", "Capture video from a camera or HDMI capture device. Allow Camera and Microphone "
         "access in macOS Privacy & Security, then restart MunkiCast if access was denied.", "note"},
#else
    {"", "V4L2 video capture. Video reconnect after unplugging is not available yet.", "note"},
#endif
    {"deactivateWhenHidden", "Deactivate when not showing", "bool", "", false},
    {"device", "Video device", "choice", ""},
    {"audioDevice", "Audio input", "choice", "default"},
    {"",
     "Default matches this capture card's audio, never the system microphone. None disables audio. "
     "Remove any separate audio source using the same input to avoid doubling the mix.",
     "note"},
    {"videoFormat", "Video format", "choice", "Auto", false, 0, "Auto"},
    {"resolution", "Resolution", "choice", "Match incoming signal", false, 0,
     "Match incoming signal|Leave unchanged|3840x2160|2560x1440|1920x1080|1280x720|960x540|640x480"},
    {"frameRate", "Frame rate", "choice", "Match incoming signal", false, 0,
     "Match incoming signal|Leave unchanged|120|60|59.94|50|30|29.97|25|24"},
    {"", "Match incoming signal detects input timing and follows changes. The capture rate must "
         "be within 0.5% of the input rate. If the device cannot report its input timing, select "
         "an explicit mode. Use current device mode keeps its existing USB capture settings.", "note"},
    {"colourRange", "Colour range", "choice", "Default", false, 0, "Default|Partial|Full"},
    {"tenBit", "Signal", "choice", "Standard", false, 0, "Standard|10-bit|HDR"},
    {"", "What the device is being sent; most cards cannot say. HDR is for a console or PC with "
         "HDR switched on, and turns it into a normal picture: on an ordinary signal it comes "
         "out too dark. 10-bit and HDR cost far more processor time, and a card that cannot do "
         "10-bit ignores them.",
     "note"},
    {"buffering", "Use buffering", "bool", "", true},
    {"",
     "Buffering smooths capture delivery with a two-frame delay (about 33 ms at 60 fps) "
     "without waiting during rendering. Capture audio receives matching delay. Turn it off "
     "to use the newest available frame; uneven arrivals can then repeat or skip pictures.",
     "note"},
    {"autoReset", "Autoreset on timeout", "bool", "", false},
    {"timeoutFrames", "Frames until timeout", "int", "", false, 5, "", "frames"},
#ifdef __APPLE__
    {"useCoreMediaIO", "Capture with CoreMediaIO", "bool", "", true},
    {"",
     "CoreMediaIO reads the device directly and skips the macOS video effects (face and gesture "
     "detection) that AVFoundation applies to every frame, using less CPU. On by default for "
     "capture cards and other external devices; off for Apple's built-in cameras, whose Center "
     "Stage and Portrait features need AVFoundation.",
     "note"},
#endif
};

#endif

constexpr FieldSpec kBrowser[] = {
    {"url", "URL", "text", "https://"},
    {"ignoreAudio", "Ignore Audio", "bool", "", false},
    {"",
     "A browser engine runs as a worker process of its own and is never loaded into ours "
     "(ADR-0004), so a page that wedges costs this source and nothing else.",
     "note"},
    {"width", "Width", "int", "", false, 1920, "", "px"},
    {"height", "Height", "int", "", false, 1080, "", "px"},
    {"fps", "Frame rate", "int", "", false, 30, "", "fps"},
    {"css", "Custom CSS", "multiline"},
    {"transparentBackground", "Transparent background", "bool", "", true},
    {"shutdownWhenHidden", "Shut down source when not visible", "bool", "", false},
    {"",
     "The page stays loaded while hidden unless shutdown is enabled. Unless Ignore Audio is "
#ifdef _WIN32
     "enabled, its process audio enters the mixer (Windows build 20348+). Browser playback also "
     "uses the system output; avoid monitoring it twice."
#else
     "enabled, its audio uses a private sound-server output and enters the mixer."
#endif
     ,
     "note"},
};

constexpr FieldSpec kGraphic[] = {
    {"graphic", "Graphic", "choice"},
    {"", "Made on the Graphics tab. It is off air until it is played from the Graphics Live panel, "
         "a shortcut, or by the setting below.", "note"},
    {"autoPlay", "Play whenever the scene is shown", "bool", "", false},
    {"width", "Width", "int", "", false, 1920, "", "px"},
    {"height", "Height", "int", "", false, 1080, "", "px"},
    {"fps", "Frame rate", "int", "", false, 60, "", "fps"},
};

constexpr FieldSpec kClone[] = {
    {"target", "Clone source", "choice"},
    {"audio", "Audio", "bool", "", false},
    {"noFilters", "Bypass input video filters", "bool", "", false},
    {"", "Shares the input capture. Clone filters, transform and audio routing are independent. "
         "Missing inputs render transparently. Audio defaults off to avoid doubling the mix.", "note"},
};

constexpr FieldSpec kAudioInput[] = {
    {"device", "Input device", "choice", "default"},
    {"", "Captures stereo PCM at 48 kHz. Input meters show the signal before fader changes. "
         "Use Monitor to hear it locally; bus gain, mute and sends control the mix.", "note"},
};

#ifndef _WIN32
constexpr FieldSpec kBlackmagic[] = {
    {"deviceIndex", "Device index", "int", "", false, 0},
    {"mode", "Display mode name", "text", "HD 1080p60"},
    {"width", "Output width", "int", "", false, 1920, "", "px"},
    {"height", "Output height", "int", "", false, 1080, "", "px"},
    {"", "Requires Blackmagic Desktop Video and a capture device. Mode name must match the "
         "device's supported progressive mode. SDR video and stereo audio; hardware validation pending.", "note"},
};

#endif

constexpr FieldSpec kAudioOutput[] = {
#ifdef __APPLE__
    {"", "Captures what macOS plays, except MunkiCast itself. System default captures every "
         "output. Allow MunkiCast under Screen & System Audio Recording in Privacy & Security.",
     "note"},
#endif
    {"device", "Output monitor", "choice", "default"},
    {"", "Captures the selected output's monitor at 48 kHz. Input meters show the signal "
         "before fader changes. Monitor plays locally; avoid monitoring the output being captured.", "note"},
};

/// Connector names for every monitor the compositor currently advertises, in its own order.
///
/// The bare connector ("DP-1") rather than a decorated label, because this is both what the
/// dropdown shows and what gets stored: a label with a resolution in it would become wrong the
/// moment the mode changed, and would not resolve on the capture side (ADR-0041).
/// The monitor list, re-read at most every half second.
///
/// `natural_size` below needs a screen's resolution to give the node a rectangle, and it runs for
/// every node every time the overlay is laid out. Opening a Wayland connection at that rate would
/// be absurd, and caching for ever would miss a monitor being plugged in. Half a second is slower
/// than any repaint and faster than anyone can plug a cable and reach for the mouse.
const std::vector<munkicast::capture::WlOutputInfo>& screens_now() {
    static std::vector<munkicast::capture::WlOutputInfo> cached;
    static QElapsedTimer age;
    if (age.isValid() && age.elapsed() < 500)
        return cached;
    std::string error;
    cached = munkicast::capture::list_screens(error);
    if (cached.empty() && !error.empty())
        lc::warn("cannot list screens: {}", error);
    age.start();
    return cached;
}

QStringList screen_connectors() {
    QStringList out;
    for (const munkicast::capture::WlOutputInfo& o : screens_now())
        out.append(QString::fromStdString(o.name));
    return out;
}

/// The size of the screen a source names, or of the first one when it names none (ADR-0041).
///
/// Nothing when that connector is not connected: the source then has no rectangle, which is the
/// same answer an image with no readable file gives, and the picture reports it as not drawn
/// rather than inventing a size for a monitor that is gone.
bool screen_size(const ldoc::Source& src, double& width, double& height) {
    const auto it = src.settings.find("output");
    const auto* wanted = it == src.settings.end() ? nullptr : std::get_if<std::string>(&it->second);
    const std::vector<munkicast::capture::WlOutputInfo>& all = screens_now();
    if (all.empty())
        return false;
    const munkicast::capture::WlOutputInfo* chosen = nullptr;
    if (wanted == nullptr || wanted->empty()) {
        chosen = &all.front();
    } else {
        for (const munkicast::capture::WlOutputInfo& o : all)
            if (o.name == *wanted)
                chosen = &o;
    }
    if (chosen == nullptr || chosen->width <= 0 || chosen->height <= 0)
        return false;
    width = chosen->width;
    height = chosen->height;
    return true;
}

const std::vector<munkicast::capture::VideoDevice>& videos_now() {
    static std::vector<munkicast::capture::VideoDevice> cached;
    static QElapsedTimer age;
    if (!age.isValid() || age.elapsed() >= 500) {
        cached = munkicast::capture::list_video_devices();
        age.start();
    }
    return cached;
}

const std::vector<munkicast::capture::WlWindowInfo>& windows_now() {
    static std::vector<munkicast::capture::WlWindowInfo> cached;
    static QElapsedTimer age;
    if (!age.isValid() || age.elapsed() >= 500) {
        std::string error;
        cached = munkicast::capture::list_windows(error);
        age.start();
    }
    return cached;
}

bool window_size(const ldoc::Source& source, double& width, double& height) {
    const auto it = source.settings.find("window");
    const auto* id = it == source.settings.end() ? nullptr : std::get_if<std::string>(&it->second);
    if (!id || id->empty()) return false;
    struct Size { QElapsedTimer age; int width = 0, height = 0; };
    static std::map<std::string, Size> sizes;
    if (sizes.size() > 128) sizes.clear();
    auto& size = sizes[*id];
    if (!size.age.isValid() || size.age.elapsed() >= 500) {
        std::string error;
        (void)munkicast::capture::window_size(*id, size.width, size.height, error);
        size.age.start();
    }
    width = size.width; height = size.height;
    return width > 0 && height > 0;
}

bool video_size(const ldoc::Source& src, double& width, double& height) {
    const auto size = src.settings.find("resolution");
    if (size != src.settings.end()) {
        if (const auto* text = std::get_if<std::string>(&size->second)) {
            const auto parts = QString::fromStdString(*text).split('x');
            if (parts.size() == 2) {
                bool ok_w = false, ok_h = false;
                const int w = parts[0].toInt(&ok_w), h = parts[1].toInt(&ok_h);
                if (ok_w && ok_h && w > 0 && h > 0 && w <= 8192 && h <= 8192) {
                    width = w; height = h; return true;
                }
            }
        }
    }
    const auto it = src.settings.find("device");
    const auto* path = it == src.settings.end() ? nullptr : std::get_if<std::string>(&it->second);
    if (path) {
        for (const auto& device : videos_now()) {
            std::error_code ec;
            if (device.path == *path || std::filesystem::equivalent(device.path, *path, ec)) {
                width = device.width; height = device.height;
                return width > 0 && height > 0;
            }
        }
    }
    return false;
}

std::span<const FieldSpec> schema_for(std::string_view type) {
    if (type == "source.clone")        return kClone;
    if (type == "source.media")        return kMedia;
    if (type == "source.slideshow")    return kSlideshow;
    if (type == "source.playlist")     return kPlaylist;
    if (type == "source.image")        return kImage;
    if (type == "source.text")         return kText;
    if (type == "source.color")        return kColour;
    if (type == "source.screen")       return kScreen;
    if (type == "source.window" || type == "source.game") return kWindow;
    if (type == "source.v4l2")         return kCamera;
#ifdef _WIN32
    if (type == "source.blackmagic")
        return kCamera;
#else
    if (type == "source.blackmagic")   return kBlackmagic;
#endif
    if (type == "source.browser")      return kBrowser;
    if (type == "source.graphic")      return kGraphic;
    if (type == "source.audio-input")  return kAudioInput;
    if (type == "source.audio-output") return kAudioOutput;
    // A type this build does not know -- a project from a later one. No fields rather than a
    // guess at them, and the dialog says so on its face instead of offering an empty grid.
    return {};
}

bool is_note(const FieldSpec& f) { return std::string_view{f.kind} == "note"; }

QVariant default_of(const FieldSpec& f) {
    const std::string_view kind{f.kind};
    if (kind == "bool")
        return f.flag;
    if (kind == "int")
        return QVariant::fromValue(static_cast<qlonglong>(f.number));
    return QString::fromUtf8(f.text);
}

/// A stored value read back as the kind the schema declares, or invalid when it is stored as
/// something else entirely -- a hand-edited project, or a key a later build meant differently.
QVariant stored_as(const ldoc::ParamValue& v, std::string_view kind) {
    if (kind == "bool") {
        const auto* b = std::get_if<bool>(&v);
        return b ? QVariant{*b} : QVariant{};
    }
    if (kind == "int") {
        if (const auto* i = std::get_if<std::int64_t>(&v))
            return QVariant::fromValue(static_cast<qlonglong>(*i));
        if (const auto* d = std::get_if<double>(&v))
            return QVariant::fromValue(static_cast<qlonglong>(std::llround(*d)));
        return {};
    }
    if (kind == "colour") {
        const auto* c = std::get_if<ldoc::Rgba>(&v);
        return c ? QVariant{hex_of(*c)} : QVariant{};
    }
    const auto* s = std::get_if<std::string>(&v);
    return s ? QVariant{qstr(*s)} : QVariant{};
}

/// What a brand-new source of this type is: every field the schema names, written out.
///
/// Not left sparse. The project format stores defaults rather than omitting them (ldoc's
/// `ParamValue`), precisely so that a later build changing its mind about a default cannot
/// silently change what an existing project means. A source created with an empty settings map
/// is the sparse case arriving by the back door.
ldoc::ParamMap default_settings(std::string_view type) {
    ldoc::ParamMap out;
    for (const FieldSpec& f : schema_for(type)) {
        if (is_note(f))
            continue;
        const std::string_view kind{f.kind};
        if (kind == "bool")
            out.emplace(f.key, f.flag);
        else if (kind == "int")
            out.emplace(f.key, f.number);
        else if (kind == "colour")
            out.emplace(f.key, hex_to_rgba(QString::fromLatin1(f.text)).value_or(ldoc::Rgba{}));
        else
            out.emplace(f.key, std::string{f.text});
    }
    if (type == "source.v4l2") {
        if (!videos_now().empty()) out["device"] = videos_now().front().path;
#ifdef __APPLE__
        out["resolution"] = std::string{"Leave unchanged"};
        out["frameRate"] = std::string{"Leave unchanged"};
        // CoreMediaIO by default for external devices; Apple cameras keep AVFoundation.
        if (const auto device = out.find("device"); device != out.end())
            if (const auto* path = std::get_if<std::string>(&device->second))
                out["useCoreMediaIO"] = munkicast::capture::cmio_by_default(*path);
#endif
    }
#ifdef _WIN32
    if (type == "source.blackmagic")
        for (const auto& device : videos_now())
            if (qstr(device.name).contains("Blackmagic", Qt::CaseInsensitive) ||
                qstr(device.name).contains("DeckLink", Qt::CaseInsensitive)) {
                out["device"] = device.path;
                break;
            }
#endif
    return out;
}

} // namespace


bool Document::coreMediaIODefault(const QString& device) const {
#ifdef __APPLE__
    return munkicast::capture::cmio_by_default(to_std(device));
#else
    (void)device;
    return false;
#endif
}

QVariantList Document::addableKinds() const {
    QVariantList out = sourceTypes();
    // Last, after the source types, because it is the odd one: picking it adds a Precomp node
    // rather than a source (ADR-0034). Listed here at all because this dialog answers "what
    // goes in a scene", and another scene is one of the answers -- where OBS puts it too.
    QVariantMap scene;
    scene["id"] = QStringLiteral("scene");
    scene["title"] = QStringLiteral("Scene");
    scene["icon"] = QString::fromUtf8("\u25F0");
    scene["selfContained"] = false;
    out.append(scene);
    return out;
}

QVariantList Document::sourceTypes() const {
    struct Entry {
        const char* id;
        const char* title;
        /// One glyph, drawn where OBS draws an icon. Chosen from what DejaVu and Noto both
        /// carry, so a missing font does not leave a row of empty boxes.
        const char* icon;
    };
    // Ordered so the ones that are safe in an emergency scene come first, since that is the
    // list an operator is reading when it matters most (ADR-0025).
    static constexpr Entry kTypes[] = {
        {"source.media", "Media File", "\u25B6"},
        {"source.slideshow", "Image Slide Show", "\u25A8"},
        {"source.playlist", "Media Playlist (VLC equivalent)", "\u25B6"},
        {"source.image", "Image", "\u25A8"},
        {"source.clone", "Source Clone", "\u29C9"},
        {"source.text", "Text", "T"},
        {"source.color", "Colour", "\u25A0"},
        {"source.screen", "Screen", "\u25AD"},
        {"source.window", "Window", "\u2750"},
        {"source.game", "Game Capture (Wayland window)", "\u2750"},
        {"source.v4l2", "Video Capture", "\u25C9"},
        {"source.blackmagic", "Blackmagic Device", "\u25C9"},
        {"source.browser", "Browser", "\u25CD"},
        {"source.graphic", "Graphic", "\u25C8"},
        {"source.audio-input", "Audio Input", "\u266A"},
        {"source.audio-output", "Audio Output", "\u266B"},
    };
    QVariantList out;
    for (const Entry& e : kTypes) {
#ifdef __APPLE__
        const std::string_view type{e.id};
        // Window Capture already captures games through ScreenCaptureKit; existing Game
        // Capture sources keep working, they are just not offered twice.
        if (type == "source.blackmagic" || type == "source.game")
            continue;
#endif
        QVariantMap m;
        m["id"] = QString::fromLatin1(e.id);
        m["title"] = QString::fromLatin1(e.title);
        m["icon"] = QString::fromUtf8(e.icon);
        m["selfContained"] = ldoc::is_self_contained(e.id);
#ifdef _WIN32
        m["available"] = true;
        if (std::string_view(e.id) == "source.game")
            m["title"] = QStringLiteral("Game Capture (Windows window)");
        if (std::string_view(e.id) == "source.blackmagic")
            m["title"] = QStringLiteral("Blackmagic Device (Windows driver)");
#endif
        out.append(m);
    }
    return out;
}

namespace {

/// Where a new source node goes: inside the selected group if one is selected, otherwise at the
/// top.
struct Placement {
    std::optional<ldoc::Id> parent;
    std::size_t index = 0;
};

// ponytail: placements carry the shared route; use a source field if unplaced sources need one.
const ldoc::AudioRouting* source_audio(const ldoc::Project& project, const ldoc::Id& source) {
    const ldoc::AudioRouting* result = nullptr;
    for (const auto& scene : project.scenes)
        ldoc::visit(scene.roots, [&](const ldoc::Node& node) {
            const auto* placed = std::get_if<ldoc::SourceData>(&node.data);
            if (!result && placed && placed->source == source)
                result = &placed->audio;
        });
    return result;
}

} // namespace

void Document::addNewSourceToScene(const QString& name, const QString& type, bool visible) {

    const ldoc::Scene* scene = current_scene();
    if (!scene) {
        emit notice(QStringLiteral("There is no scene to add a source to."));
        return;
    }
    if (type.isEmpty())
        return;

    const ldoc::Project& p = session_->project();

    ldoc::Source src;
    src.id = ldoc::Id::generate();
    src.name = name.isEmpty() ? std::string{"Source"} : to_std(name);
    src.type = to_std(type);
    // Fully configured from the moment it exists, from the same table the gear's panel draws
    // from. That is what gives a colour its real swatch for the add dialog to show, and what
    // makes a media source loop -- which the emergency scene needs (ADR-0025) and which the
    // check for one looks for by name.
    src.settings = default_settings(src.type);
    const ldoc::Id source_id = src.id;

    ldoc::Node node = ldoc::make_node(ldoc::NodeKind::Source, src.name);
    node.visible = visible;
    if (src.type == "source.v4l2" && ldoc::has_audio(src))
        for (const auto& bus : p.buses)
            if (bus.kind == ldoc::BusKind::Program) {
                std::get<ldoc::SourceData>(node.data).audio.bus = bus.id;
                break;
            }
    const ldoc::Id node_id = node.id;

    Placement where;
    if (const ldoc::Node* sel = current_node(); sel && sel->is_group())
        where.parent = sel->id;

    run(ldoc::make_batch({ldoc::AddSource{std::move(src), p.sources.size()},
                          ldoc::AddNode{scene->id, where.parent, where.index, std::move(node)},
                          ldoc::SetNodeSource{scene->id, node_id, source_id}},
                         std::format("Add {}", name.isEmpty() ? std::string{"source"}
                                                              : to_std(name))));
    selectNode(id_str(node_id));
}

void Document::addExistingSourceToScene(const QString& sourceId, bool visible) {
    const ldoc::Scene* scene = current_scene();
    const auto parsed = parse_id(sourceId);
    if (!scene || !parsed)
        return;
    const ldoc::Source* existing = session_->project().source(*parsed);
    if (!existing) {
        emit notice(QStringLiteral("That source is no longer in the project."));
        return;
    }

    ldoc::Node node = ldoc::make_node(ldoc::NodeKind::Source, existing->name);
    node.visible = visible;
    if (const auto* audio = source_audio(session_->project(), existing->id))
        std::get<ldoc::SourceData>(node.data).audio.bus = audio->bus;
    else if (existing->type == "source.v4l2" && ldoc::has_audio(*existing))
        for (const auto& bus : session_->project().buses)
            if (bus.kind == ldoc::BusKind::Program) {
                std::get<ldoc::SourceData>(node.data).audio.bus = bus.id;
                break;
            }
    const ldoc::Id node_id = node.id;

    Placement where;
    if (const ldoc::Node* sel = current_node(); sel && sel->is_group())
        where.parent = sel->id;

    run(ldoc::make_batch({ldoc::AddNode{scene->id, where.parent, where.index, std::move(node)},
                          ldoc::SetNodeSource{scene->id, node_id, *parsed}},
                         std::format("Add {}", existing->name)));
    selectNode(id_str(node_id));
}


QVariantMap Document::source_tile(const ldoc::Source& src) const {
    const ldoc::Project& p = session_->project();
    QVariantMap m;
    m["id"] = id_str(src.id);
    m["name"] = qstr(src.name);
    m["type"] = qstr(src.type);
    m["selfContained"] = ldoc::is_self_contained(src.type);
    m["swatch"] = swatch_of(src);

    QString icon;
    QString type_title = qstr(src.type);
    for (const QVariant& v : sourceTypes()) {
        const QVariantMap entry = v.toMap();
        if (entry.value("id").toString() == qstr(src.type)) {
            icon = entry.value("icon").toString();
            type_title = entry.value("title").toString();
        }
    }
    m["icon"] = icon;
    m["typeTitle"] = type_title;

    // An image is a file on disk, so its tile can draw it with no renderer at all -- which is
    // just as well, because the preview path deliberately skips images and would never produce
    // a still for one. Empty for every other type, which goes through the renderer.
    QString file;
    if (src.type == "source.image") {
        const auto it = src.settings.find("file");
        const auto* path =
            it == src.settings.end() ? nullptr : std::get_if<std::string>(&it->second);
        if (path != nullptr && !path->empty() && path->front() == '/')
            file = QString::fromStdString(*path);
    }
    m["file"] = file;

    int uses = 0;
    for (const ldoc::Scene& sc : p.scenes) {
        ldoc::visit(sc.roots, [&](const ldoc::Node& n) {
            const auto* placed = std::get_if<ldoc::SourceData>(&n.data);
            if (placed && placed->source && *placed->source == src.id)
                ++uses;
        });
    }
    m["useCount"] = uses;
    return m;
}

QVariantList Document::sourcesOfType(const QString& type) const {
    QVariantList out;
    for (const ldoc::Source& src : session_->project().sources) {
        if (qstr(src.type) == type)
            out.append(source_tile(src));
    }
    return out;
}

QVariantList Document::recentSources(int limit) const {
    const auto& sources = session_->project().sources;
    QVariantList out;
    // Newest first. Sources are appended, so the tail reversed is the real creation order
    // rather than a guess at one.
    for (auto it = sources.rbegin(); it != sources.rend(); ++it) {
        if (limit > 0 && out.size() >= limit)
            break;
        out.append(source_tile(*it));
    }
    return out;
}

// ---- a source's own settings ------------------------------------------------------------


QVariantMap Document::screenDetails(const QString& connector) const {
    QVariantMap out;
    const std::string wanted = to_std(connector);
    const std::vector<munkicast::capture::WlOutputInfo>& all = screens_now();
    if (all.empty())
        return out;
    const munkicast::capture::WlOutputInfo* chosen = nullptr;
    // Empty means the first screen, the same rule the capture path follows (ADR-0041), so the
    // dialog shows what would actually be captured rather than a blank.
    if (wanted.empty()) {
        chosen = &all.front();
    } else {
        for (const munkicast::capture::WlOutputInfo& o : all)
            if (o.name == wanted)
                chosen = &o;
    }
    if (chosen == nullptr)
        return out;
    out["name"] = QString::fromStdString(chosen->name);
    out["description"] = QString::fromStdString(chosen->description);
    out["width"] = chosen->width;
    out["height"] = chosen->height;
    out["hz"] = chosen->refresh_mhz / 1000.0;
    return out;
}

bool Document::hasLiveSource() const {
    const ldoc::Project& project = session_->project();
    std::vector<const ldoc::Scene*> watched;
    for (const auto& deck : project.decks) {
        if (deck.program_scene)
            if (const auto* scene = project.scene(*deck.program_scene)) watched.push_back(scene);
        if (deck.studio_mode && !project.canvases.empty() &&
            deck.canvas == project.canvases.front().id && deck.preview_scene)
            if (const auto* scene = project.scene(*deck.preview_scene)) watched.push_back(scene);
    }
    for (const ldoc::Scene* scene : watched) {
        bool live = false;
        std::unordered_set<ldoc::Id> visited{scene->id};
        const auto walk = [&](const auto& self, const ldoc::Node& node) -> void {
            if (live || !node.visible)
                return;
            if (const auto* kids = node.children()) {
                for (const ldoc::Node& child : *kids)
                    self(self, child);
                return;
            }
            if (const auto* pre = std::get_if<ldoc::PrecompData>(&node.data)) {
                if (visited.insert(pre->scene).second)
                    if (const auto* nested = project.scene(pre->scene))
                        for (const auto& child : nested->roots)
                            self(self, child);
                return;
            }
            const auto* source = std::get_if<ldoc::SourceData>(&node.data);
            const ldoc::Source* src =
                source && source->source ? project.source(*source->source) : nullptr;
            const auto resolved = src ? ldoc::resolve_source(project, *src) : std::nullopt;
            if (resolved)
                src = &*resolved;
            if (src && (is_live_source(src->type) ||
                        lcomp::timer_flag(src->settings, "countdown.enabled")))
                live = true;
        };
        for (const ldoc::Node& root : scene->roots)
            walk(walk, root);
        if (live)
            return true;
    }
    return false;
}

QVariantMap Document::videoFormatChoices(const QString& device) const {
    QStringList choices{QStringLiteral("Auto")};
    QVariantMap labels{{QStringLiteral("Auto"), QStringLiteral("Auto")}};
    for (const auto& format : munkicast::capture::list_video_formats(to_std(device))) {
        const auto code = QString::fromStdString(format.code);
        choices.append(code);
        labels[code] = QString::fromStdString(format.name) + QStringLiteral(" (%1)").arg(code);
    }
    return {{"choices", choices}, {"choiceLabels", labels}};
}

QVariantList Document::sourceSettingsSchema(const QString& type) const {
    QVariantList out;
    for (const FieldSpec& f : schema_for(to_std(type))) {
        QVariantMap m;
        m["kind"] = QString::fromLatin1(f.kind);
        m["key"] = QString::fromLatin1(f.key);
        m["label"] = QString::fromUtf8(f.label);
        m["value"] = is_note(f) ? QVariant{QString{}} : default_of(f);
        m["suffix"] = QString::fromLatin1(f.suffix);
        if ((type == QLatin1String("source.v4l2")
#ifdef _WIN32
             || type == QLatin1String("source.blackmagic")
#endif
                 ) &&
            std::string_view{f.key} == "timeoutFrames") {
            m["minimum"] = 2;
            m["maximum"] = 120;
        }
        const QString choices = QString::fromLatin1(f.choices);
        QStringList options = choices.isEmpty() ? QStringList{} : choices.split(QLatin1Char('|'));
#ifdef __APPLE__
        if (type == QLatin1String("source.v4l2")) {
            const std::string_view key{f.key};
            if (key == "resolution" || key == "frameRate") {
                options.removeAll(QStringLiteral("Match incoming signal"));
                m["value"] = QStringLiteral("Leave unchanged");
            }
            if (key == "colourRange") options = {QStringLiteral("Default")};
            if (is_note(f) && std::string_view{f.label}.starts_with("Match incoming signal"))
                m["label"] = QStringLiteral("macOS does not report HDMI input timing. Select a supported "
                    "resolution and frame rate, or keep the current device mode. Colour conversion "
                    "uses the device's range metadata.");
        }
#endif
        if ((type == QLatin1String("source.v4l2")
#ifdef _WIN32
             || type == QLatin1String("source.blackmagic")
#endif
                 ) &&
            (std::string_view{f.key} == "resolution" || std::string_view{f.key} == "frameRate"))
            m["choiceLabels"] = QVariantMap{{"Leave unchanged", QStringLiteral("Use current device mode")}};
        if (type == QLatin1String("source.clone") && std::string_view{f.key} == "target") {
            QVariantMap labels;
            options.append(QString{});
            labels[QString{}] = QStringLiteral("None");
            for (const auto& source : session_->project().sources) {
                options.append(id_str(source.id));
                labels[id_str(source.id)] = qstr(source.name);
            }
            // Scenes too, because nesting a scene inside a scene is the whole point of a clone
            // and OBS lists both in one place. A clone naming a scene draws as the precomp it
            // describes (`ldoc::clone_scene`). Suffixed so two things of the same name in the
            // one dropdown can be told apart.
            for (const auto& scene : session_->project().scenes) {
                options.append(id_str(scene.id));
                labels[id_str(scene.id)] = qstr(scene.name) + QStringLiteral(" (scene)");
            }
            m["choiceLabels"] = labels;
        }
        if (type == QLatin1String("source.graphic") && std::string_view{f.key} == "graphic") {
            QVariantMap labels{{QString{}, QStringLiteral("None")}};
            options.append(QString{});
            for (const ldoc::SubdocRef& graphic : session_->project().graphics) {
                options.append(id_str(graphic.id));
                labels[id_str(graphic.id)] = qstr(graphic.name);
            }
            m["choiceLabels"] = labels;
        }
        if (type == QLatin1String("source.text") && std::string_view{f.key} == "font") {
            options = QFontDatabase::families();
            if (!options.contains(QStringLiteral("Sans")))
                options.prepend(QStringLiteral("Sans"));
        }
        // The screen field's options are monitors, which no compile-time table can know. Asked
        // when the dialog is opened rather than cached, because a monitor can be plugged in
        // between one opening and the next and a stale list would offer a screen that is gone.
        if (std::string_view{f.key} == "output" && type == QLatin1String("source.screen")) {
            options.clear();
            for (const QString& name : screen_connectors())
                options.append(name);
            // Nothing connected, or a compositor with no capture protocol. An empty dropdown
            // with the note above it reads as "none to choose", which is the truth; inventing a
            // placeholder row would offer a screen that cannot be captured.
            m["value"] = options.isEmpty() ? QString{} : options.front();
        }
        if (std::string_view{f.key} == "device" && (type == QLatin1String("source.v4l2")
#ifdef _WIN32
                                                    || type == QLatin1String("source.blackmagic")
#endif
                                                        )) {
            options.clear();
            QVariantMap labels;
            for (const auto& device : videos_now()) {
#ifdef _WIN32
                if (type == QLatin1String("source.blackmagic") &&
                    !qstr(device.name).contains("Blackmagic", Qt::CaseInsensitive) &&
                    !qstr(device.name).contains("DeckLink", Qt::CaseInsensitive))
                    continue;
#endif
                const auto key = QString::fromStdString(device.path);
                options.append(key);
                labels[key] = QString::fromStdString(device.name);
            }
            m["choiceLabels"] = labels;
            m["value"] = options.isEmpty() ? QString{} : options.front();
        }
        if (std::string_view{f.key} == "window") {
            QVariantMap labels;
            for (const auto& window : windows_now()) {
                const auto id = QString::fromStdString(window.id);
                options.append(id);
                labels[id] = QString::fromStdString(window.title + " [" + window.app_id + "]");
            }
            m["choiceLabels"] = labels;
        }
        if ((std::string_view{f.key} == "device" &&
             (type == QLatin1String("source.audio-input") ||
              type == QLatin1String("source.audio-output"))) ||
            ((type == QLatin1String("source.v4l2")
#ifdef _WIN32
              || type == QLatin1String("source.blackmagic")
#endif
                  ) &&
             std::string_view{f.key} == "audioDevice")) {
            options = {QStringLiteral("default")};
            QVariantMap labels;
            labels["default"] = QStringLiteral("System default");
            if ((type == QLatin1String("source.v4l2")
#ifdef _WIN32
                 || type == QLatin1String("source.blackmagic")
#endif
                     )) {
                options.prepend(QStringLiteral("none"));
                labels["none"] = QStringLiteral("None");
                labels["default"] = QStringLiteral("Default (matching capture device)");
            }
            std::string error;
#ifdef __APPLE__
            // Core Audio lists outputs separately; Linux monitors come with the inputs.
            const auto devices = type == QLatin1String("source.audio-output")
                                     ? munkicast::capture::list_audio_sinks(error)
                                     : munkicast::capture::list_audio_devices(error);
#else
            const auto devices = munkicast::capture::list_audio_devices(error);
#endif
            for (const auto& device : devices) {
                if (device.monitor != (type == QLatin1String("source.audio-output"))) continue;
                const auto id = QString::fromStdString(device.id);
                options.append(id);
                labels[id] = QString::fromStdString(device.name);
            }
            m["choiceLabels"] = labels;
        }
        m["choices"] = options;
        out.append(m);
    }
    return out;
}

QVariantMap Document::sourceDetails(const QString& id) const {
    const auto parsed = parse_id(id);
    const ldoc::Source* src = parsed ? session_->project().source(*parsed) : nullptr;
    if (!src)
        return {};

    QVariantMap m = source_tile(*src);
    QVariantMap settings;
    for (const FieldSpec& f : schema_for(src->type)) {
        if (is_note(f))
            continue;
        QVariant v;
        if (const auto it = src->settings.find(f.key); it != src->settings.end())
            v = stored_as(it->second, f.kind);
        // A switch until 2026-12-29, and on meant HDR.
        if (!v.isValid() && std::string_view{f.key} == "tenBit")
            if (const auto it = src->settings.find(f.key); it != src->settings.end())
                if (const auto* on = std::get_if<bool>(&it->second); on && *on)
                    v = QStringLiteral("HDR");
        // Absent, or stored as something this field cannot be: either way the default shows,
        // so every field is always editable rather than blank and unexplained.
        settings[QString::fromLatin1(f.key)] =
            v.isValid() ? v
                        : (src->type == "source.v4l2" && std::string_view{f.key} == "audioDevice"
                               ? QVariant{QStringLiteral("none")}
                               : default_of(f));
    }
    m["settings"] = settings;
    m["fieldCount"] = static_cast<int>(settings.size());
    // The anchor of the nodes drawing this source, so the settings page can show it. It lives on
    // the node, not the source, and the page edits all of them at once -- so the value shown is
    // the first node's, and "mixed" is reported when they disagree rather than one node's
    // setting being presented as everyone's.
    const ldoc::Project& p = session_->project();
    std::optional<ldoc::Vec2> common;
    bool mixed = false;
    for (const ldoc::Scene& scene : p.scenes)
        ldoc::visit(scene.roots, [&](const ldoc::Node& node) {
            const auto* placed = std::get_if<ldoc::SourceData>(&node.data);
            if (!placed || !placed->source || *placed->source != src->id)
                return;
            if (!common)
                common = node.layout.anchor;
            else if (!(*common == node.layout.anchor))
                mixed = true;
        });
    m["anchorX"] = common ? common->x : 0.0;
    m["anchorY"] = common ? common->y : 0.0;
    m["anchorMixed"] = mixed;
    return m;
}

QStringList Document::sourceAssetPaths(const QString& id) const {
    const auto parsed = parse_id(id);
    const ldoc::Source* src = parsed ? session_->project().source(*parsed) : nullptr;
    return src ? source_asset_paths(*src) : QStringList{};
}

void Document::applySourceSettings(const QString& id, const QString& name,
                                   const QVariantMap& values) {
    const auto parsed = parse_id(id);
    const ldoc::Source* src = parsed ? session_->project().source(*parsed) : nullptr;
    if (!src) {
        emit notice(QStringLiteral("That source is no longer in the project."));
        return;
    }

    ldoc::Source copy = *src;
    if (copy.type == "source.v4l2" && values.contains(QStringLiteral("audioDevice"))) {
        const auto device = values.value(QStringLiteral("audioDevice")).toString();
        if (device.isEmpty() || device.size() > 1024 || device.contains(QChar::Null)) {
            emit notice(QStringLiteral("Invalid capture audio input identity."));
            return;
        }
    }
    if (copy.type == "source.v4l2" && values.contains(QStringLiteral("timeoutFrames"))) {
        bool valid = false;
        const auto text = values.value(QStringLiteral("timeoutFrames")).toString();
        const auto frames = text.toLongLong(&valid);
        if (!valid || frames < 2 || frames > 120) {
            emit notice(QStringLiteral("Frames until timeout must be an integer from 2 to 120."));
            return;
        }
    }
    if (!name.trimmed().isEmpty())
        copy.name = to_std(name.trimmed());

    for (const FieldSpec& f : schema_for(copy.type)) {
        if (is_note(f))
            continue;
        const auto it = values.constFind(QString::fromLatin1(f.key));
        if (it == values.constEnd())
            continue;
        const std::string_view kind{f.kind};
        if (kind == "bool") {
            copy.settings.insert_or_assign(std::string{f.key}, it->toBool());
        } else if (kind == "int") {
            copy.settings.insert_or_assign(std::string{f.key},
                                           static_cast<std::int64_t>(it->toLongLong()));
        } else if (kind == "colour") {
            // Refused rather than rounded to something: see `hex_to_rgba`.
            if (const auto rgba = hex_to_rgba(it->toString()))
                copy.settings.insert_or_assign(std::string{f.key}, *rgba);
            else
                emit notice(QStringLiteral("'%1' is not a colour, so %2 was left as it was.")
                                .arg(it->toString(), QString::fromUtf8(f.label)));
        } else {
            copy.settings.insert_or_assign(std::string{f.key}, to_std(it->toString()));
        }
    }

#ifdef _WIN32
    if (copy.type == "source.screen") {
        copy.settings.insert_or_assign("pauseWhenHidden", true);
    }
#endif

    if (copy.type == "source.clone") {
        auto candidate = session_->project();
        for (auto& source : candidate.sources)
            if (source.id == copy.id)
                source = copy;
        const auto it = copy.settings.find("target");
        const auto* target = it == copy.settings.end() ? nullptr : std::get_if<std::string>(&it->second);
        if (target && !target->empty() && !ldoc::resolve_source(candidate, copy) &&
            !ldoc::clone_scene(candidate, copy)) {
            emit notice(QStringLiteral("Choose an existing source or scene without a clone cycle."));
            return;
        }
    }

    // Nothing was actually changed -- the dialog was opened and accepted. An undo step for that
    // is a step the operator has to press Ctrl+Z through later to reach a real one.
    if (copy == *src)
        return;
    if ((copy.type == "source.v4l2" || copy.type == "source.clone") &&
        !ldoc::has_audio(*src) && ldoc::has_audio(copy)) {
        std::vector<ldoc::Command> steps;
        for (const auto& bus : session_->project().buses) {
            if (bus.kind != ldoc::BusKind::Program)
                continue;
            for (const auto& scene : session_->project().scenes)
                ldoc::visit(scene.roots, [&](const ldoc::Node& node) {
                    const auto* placed = std::get_if<ldoc::SourceData>(&node.data);
                    if (!placed || placed->source != copy.id || placed->audio.bus)
                        return;
                    auto routing = placed->audio;
                    routing.bus = bus.id;
                    steps.push_back(ldoc::SetNodeAudio{scene.id, node.id, std::move(routing)});
                });
            break;
        }
        steps.push_back(ldoc::SetSource{std::move(copy)});
        run(ldoc::make_batch(std::move(steps), "Enable capture audio"));
        return;
    }
    run(ldoc::SetSource{std::move(copy)});
}

void Document::addSource(const QString& name, const QString& type) {

    if (type.isEmpty())
        return;
    ldoc::Source src;
    src.id = ldoc::Id::generate();
    src.name = name.isEmpty() ? std::string{"Input"} : to_std(name);
    src.type = to_std(type);
    src.settings = default_settings(src.type);
    run(ldoc::AddSource{std::move(src), session_->project().sources.size()});
}

void Document::removeSource(const QString& id) {
    const auto parsed = parse_id(id);
    if (parsed)
        run(ldoc::RemoveSource{*parsed});
}

QStringList Document::scenesUsing(const QString& sourceId) const {
    const auto parsed = parse_id(sourceId);
    if (!parsed)
        return {};
    QStringList out;
    for (const ldoc::Scene& s : session_->project().scenes) {
        bool used = false;
        ldoc::visit(s.roots, [&](const ldoc::Node& n) {
            const auto* placed = std::get_if<ldoc::SourceData>(&n.data);
            if (placed && placed->source && *placed->source == *parsed)
                used = true;
        });
        // Once per scene, not once per placement: the question the dialog is asking is which
        // scenes change, and "Live, Live, Live" answers it worse than "Live".
        if (used)
            out << qstr(s.name);
    }
    return out;
}

QVariantList Document::scenesUsingDetail(const QString& sourceId) const {
    const auto parsed = parse_id(sourceId);
    if (!parsed)
        return {};
    QVariantList out;
    const ldoc::Project& p = session_->project();
    for (const ldoc::Scene& s : p.scenes) {
        int placements = 0;
        ldoc::visit(s.roots, [&](const ldoc::Node& n) {
            const auto* placed = std::get_if<ldoc::SourceData>(&n.data);
            if (placed && placed->source && *placed->source == *parsed)
                ++placements;
        });
        if (placements == 0)
            continue;
        QVariantMap entry;
        entry["id"] = id_str(s.id);
        entry["name"] = qstr(s.name);
        entry["placements"] = placements;
        // Which canvas, because two canvases can hold scenes of the same name and selecting one
        // means selecting its canvas first.
        if (const ldoc::Canvas* on = p.canvas(s.canvas)) {
            entry["canvasId"] = id_str(on->id);
            entry["canvasName"] = qstr(on->name);
        } else {
            entry["canvasId"] = QString{};
            entry["canvasName"] = QString{};
        }
        out.append(entry);
    }
    return out;
}

void Document::showSceneInBackground(const QString& sceneId) {
    const auto parsed = parse_id(sceneId);
    const ldoc::Scene* scene = parsed ? session_->project().scene(*parsed) : nullptr;
    if (!scene) {
        emit notice(QStringLiteral("That scene is no longer in the project."));
        return;
    }
    // The canvas first: selecting a scene is relative to the canvas being worked on, so a scene
    // on another canvas would otherwise select nothing. Neither is an edit -- this moves what is
    // being looked at, not what the document says, so there is no undo step for it.
    selectCanvas(id_str(scene->canvas));
    selectScene(id_str(scene->id));
}

void Document::removeSourceAndUses(const QString& id) {
    const auto parsed = parse_id(id);
    const ldoc::Project& p = session_->project();
    const ldoc::Source* src = parsed ? p.source(*parsed) : nullptr;
    if (!src)
        return;

    std::vector<ldoc::Command> steps;
    const auto transition = "transition.stinger:" + parsed->to_string();
    for (const auto& deck : p.decks) {
        if (deck.transition != transition) continue;
        auto next = deck;
        next.transition = "transition.cut";
        steps.push_back(ldoc::SetDeck{std::move(next)});
    }
    for (const ldoc::Scene& s : p.scenes) {
        std::vector<ldoc::Id> doomed;
        ldoc::visit(s.roots, [&](const ldoc::Node& n) {
            const auto* placed = std::get_if<ldoc::SourceData>(&n.data);
            if (placed && placed->source && *placed->source == *parsed)
                doomed.push_back(n.id);
        });
        for (const ldoc::Id& node : doomed)
            steps.push_back(ldoc::RemoveNode{s.id, node});
    }
    steps.push_back(ldoc::RemoveSource{*parsed});
    run(ldoc::make_batch(std::move(steps),
                         std::format("Delete source {}", src->name)));
}

QVariantList Document::scenesForPrecomp() const {
    const ldoc::Scene* into = current_scene();
    if (!into)
        return {};
    const ldoc::Project& p = session_->project();

    // Would showing `candidate` here eventually come back to the scene being added to? The
    // command refuses a loop; this asks the same question early, so a scene that cannot be
    // added is never offered and then rejected.
    std::unordered_set<ldoc::Id> seen;
    const std::function<bool(const ldoc::Id&)> reaches_into = [&](const ldoc::Id& at) {
        if (at == into->id)
            return true;
        if (!seen.insert(at).second)
            return false;
        const ldoc::Scene* s = p.scene(at);
        if (!s)
            return false;
        bool found = false;
        ldoc::visit(s->roots, [&](const ldoc::Node& n) {
            if (found)
                return;
            if (const auto* pre = std::get_if<ldoc::PrecompData>(&n.data))
                found = reaches_into(pre->scene);
        });
        return found;
    };

    QVariantList out;
    for (const ldoc::Scene& s : p.scenes) {
        if (s.id == into->id)
            continue;
        seen.clear();
        if (reaches_into(s.id))
            continue;
        // Shaped like a source tile, because it is drawn by the same delegate. The fields it
        // would otherwise lack are filled rather than left absent: an undeclared field renders
        // as the literal word "undefined", which the shell has shipped once already.
        QVariantMap m;
        m["id"] = id_str(s.id);
        m["name"] = qstr(s.name);
        const ldoc::Canvas* c = p.canvas(s.canvas);
        m["canvasName"] = c ? qstr(c->name) : QString{};
        m["type"] = QStringLiteral("scene");
        m["typeTitle"] = c ? qstr(c->name) : QStringLiteral("Scene");
        m["icon"] = QString::fromUtf8("\u25F0");
        m["swatch"] = QString{};
        m["selfContained"] = false;
        // How many *other* scenes already show this one, so an overlay in use reads as one.
        int shown_by = 0;
        for (const ldoc::Scene& other : p.scenes) {
            bool uses = false;
            ldoc::visit(other.roots, [&](const ldoc::Node& n) {
                if (const auto* pre = std::get_if<ldoc::PrecompData>(&n.data))
                    uses = uses || pre->scene == s.id;
            });
            if (uses)
                ++shown_by;
        }
        m["useCount"] = shown_by;
        out.append(m);
    }
    return out;
}

void Document::addSceneToScene(const QString& sceneId, bool visible) {
    const ldoc::Scene* into = current_scene();
    const auto parsed = parse_id(sceneId);
    if (!into || !parsed)
        return;
    const ldoc::Scene* shown = session_->project().scene(*parsed);
    if (!shown) {
        emit notice(QStringLiteral("That scene is no longer in the project."));
        return;
    }

    ldoc::Node node = ldoc::make_node(ldoc::NodeKind::Precomp, shown->name);
    node.visible = visible;
    ldoc::PrecompData data;
    data.scene = shown->id;
    // size stays (0,0): "the size of the canvas this is composited into", which is what lets
    // an overlay scene authored at one size sit correctly on a canvas of another.
    if (const ldoc::Canvas* c = session_->project().canvas(shown->canvas))
        data.color_space = c->color_space;
    node.data = std::move(data);
    const ldoc::Id node_id = node.id;

    Placement where;
    if (const ldoc::Node* sel = current_node(); sel && sel->is_group())
        where.parent = sel->id;

    run(ldoc::AddNode{into->id, where.parent, where.index, std::move(node)});
    selectNode(id_str(node_id));
}

namespace {

/// Whether `id` sits inside one of `chosen` other than itself.
///
/// Group, copy and delete all need it: a node already travelling inside a selected parent must
/// not be acted on twice. Dropping it is right rather than refusing the gesture -- selecting a
/// group and something in it plainly means "all of this" (ADR-0037).
bool inside_any(const ldoc::Scene& scene, const QStringList& chosen, const ldoc::Id& id) {
    for (const QString& other : chosen) {
        const auto other_id = ldoc::Id::parse(other.toStdString());
        if (!other_id || *other_id == id)
            continue;
        const ldoc::Node* o = ldoc::find_node(scene.roots, *other_id);
        if (!o)
            continue;
        bool found = false;
        ldoc::visit(*o, [&](const ldoc::Node& n) {
            if (n.id == id && o->id != id)
                found = true;
        });
        if (found)
            return true;
    }
    return false;
}

} // namespace

// ---- the clipboard ---------------------------------------------------------------------------

void Document::copySelectedNode() { copySelectedNodes(); }

void Document::copySelectedNodes() {
    const ldoc::Scene* s = current_scene();
    const QStringList chosen = selectedNodes();
    if (!s || chosen.isEmpty()) {
        emit notice(QStringLiteral("Select a source to copy."));
        return;
    }
    // Descendants of another selected node come along inside their parent, so taking them
    // again would paste them twice -- the same rule grouping uses.
    std::vector<ldoc::Node> taken;
    for (const QString& id : chosen) {
        const auto parsed = parse_id(id);
        const ldoc::Node* n = parsed ? ldoc::find_node(s->roots, *parsed) : nullptr;
        if (!n || inside_any(*s, chosen, *parsed))
            continue;
        taken.push_back(*n);
    }
    if (taken.empty())
        return;
    copied_scene_.reset();
    copied_nodes_ = std::move(taken);
    emit notice(copied_nodes_.size() == 1
                    ? QStringLiteral("Copied %1.").arg(qstr(copied_nodes_.front().name))
                    : QStringLiteral("Copied %1 sources.").arg(copied_nodes_.size()));
}

void Document::copyScene(const QString& sceneId) {
    const auto parsed = parse_id(sceneId);
    const ldoc::Scene* s = parsed ? session_->project().scene(*parsed) : nullptr;
    if (!s) {
        emit notice(QStringLiteral("Select a scene to copy."));
        return;
    }
    copied_nodes_.clear();
    copied_scene_ = *s;
    emit notice(QStringLiteral("Copied scene %1.").arg(qstr(s->name)));
}

QString Document::pasteDescription() const {
    if (copied_nodes_.size() == 1)
        return QStringLiteral("Paste %1").arg(qstr(copied_nodes_.front().name));
    if (!copied_nodes_.empty())
        return QStringLiteral("Paste %1 sources").arg(copied_nodes_.size());
    if (copied_scene_)
        return QStringLiteral("Paste scene %1").arg(qstr(copied_scene_->name));
    return {};
}

int Document::pasteWouldMissCanvas() const {
    const ldoc::Canvas* c = current_canvas();
    if (!c)
        return 0;
    // A node sitting entirely past the right or bottom edge, or before the left or top one.
    // Counted rather than listed: the operator asked to be told that something is off, not
    // which things (ADR-0036).
    // Fractions of the canvas (ADR-0070), so the canvas's own edges are 0 and 1 and the test
    // needs no pixel sizes at all. `c` is still required: a paste onto no canvas misses nothing.
    const auto misses = [](const ldoc::Node& n) {
        const double w = n.layout.size.x > 0 ? n.layout.size.x : 0.0;
        const double h = n.layout.size.y > 0 ? n.layout.size.y : 0.0;
        return n.transform.position.x >= 1.0 || n.transform.position.y >= 1.0 ||
               n.transform.position.x + w <= 0.0 || n.transform.position.y + h <= 0.0;
    };
    int off = 0;
    if (!copied_nodes_.empty()) {
        for (const ldoc::Node& root : copied_nodes_) {
            ldoc::visit(root, [&](const ldoc::Node& n) {
                if (misses(n))
                    ++off;
            });
        }
    } else if (copied_scene_) {
        ldoc::visit(copied_scene_->roots, [&](const ldoc::Node& n) {
            if (misses(n))
                ++off;
        });
    }
    return off;
}

void Document::paste() {
    if (!copied_nodes_.empty()) {
        const ldoc::Scene* into = current_scene();
        if (!into) {
            emit notice(QStringLiteral("There is no scene to paste into."));
            return;
        }
        Placement where;
        if (const ldoc::Node* sel = current_node(); sel && sel->is_group())
            where.parent = sel->id;

        // One batch, so pasting six is one undo. Fresh ids on each, or the paste would
        // collide with what it was copied from -- which AddNode refuses, and rightly.
        std::vector<ldoc::Command> steps;
        QStringList pasted;
        std::size_t at = where.index;
        for (const ldoc::Node& original : copied_nodes_) {
            ldoc::Node node = ldoc::duplicate(original);
            pasted << id_str(node.id);
            steps.push_back(ldoc::AddNode{into->id, where.parent, at, std::move(node)});
            ++at;
        }
        run(steps.size() == 1
                ? steps.front()
                : ldoc::make_batch(std::move(steps),
                                   std::format("Paste {} sources", pasted.size())));
        // Everything pasted is selected, which is what makes "paste then drag" work.
        selected_node_ = pasted.takeLast();
        also_selected_ = pasted;
        selection_anchor_ = selected_node_;
        emit selectionChanged();
        return;
    }

    if (!copied_scene_) {
        emit notice(QStringLiteral("There is nothing to paste."));
        return;
    }

    const ldoc::Canvas* c = current_canvas();
    if (!c) {
        emit notice(QStringLiteral("There is no canvas to paste onto."));
        return;
    }
    // The name travels. Scene names only have to be unique within a canvas, and matching names
    // across canvases are what make a scene link readable: Main's "Live" cues Vertical's
    // "Live" (ADR-0036).
    ldoc::Scene copy = ldoc::duplicate_scene(*copied_scene_, copied_scene_->name);
    copy.canvas = c->id;
    const ldoc::Id scene_id = copy.id;
    run(ldoc::AddScene{std::move(copy), session_->project().scenes.size()});
    selectScene(id_str(scene_id));
}

void Document::renameSource(const QString& id, const QString& name) {
    const auto parsed = parse_id(id);
    const ldoc::Source* src = parsed ? session_->project().source(*parsed) : nullptr;
    if (!src)
        return;
    ldoc::Source copy = *src;
    copy.name = to_std(name);
    run(ldoc::SetSource{std::move(copy)});
}

void Document::bindSelectedNode(const QString& sourceId) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    if (!s || !n)
        return;
    if (!std::holds_alternative<ldoc::SourceData>(n->data)) {
        emit notice(QStringLiteral("That is not a source, so nothing can be bound to it."));
        return;
    }
    const auto source = sourceId.isEmpty() ? std::nullopt : parse_id(sourceId);
    std::vector<ldoc::Command> steps{ldoc::SetNodeSource{s->id, n->id, source}};
    if (const auto* audio = source ? source_audio(session_->project(), *source) : nullptr) {
        auto routing = std::get<ldoc::SourceData>(n->data).audio;
        if (routing.bus != audio->bus) {
            routing.bus = audio->bus;
            steps.push_back(ldoc::SetNodeAudio{s->id, n->id, std::move(routing)});
        }
    }
    run(ldoc::make_batch(std::move(steps), "Bind source"));
}

// ---- buses ------------------------------------------------------------------------------------

QVariantList Document::busKinds() const {
    struct Entry {
        ldoc::BusKind kind;
        const char* title;
        const char* note;
    };
    static constexpr Entry kKinds[] = {
        {ldoc::BusKind::Submix, "Submix", "A group of inputs with one fader"},
        {ldoc::BusKind::Program, "Program", "What goes to the live outputs"},
        {ldoc::BusKind::Vod, "VOD", "The recording track with the music left off"},
        {ldoc::BusKind::Track, "Track", "A numbered track in the recording file"},
        {ldoc::BusKind::Monitor, "Monitor", "What you hear, which nobody else does"},
        {ldoc::BusKind::Input, "Input", "One device, before anything is done to it"},
    };
    QVariantList out;
    for (const Entry& e : kKinds) {
        const auto id = ldoc::to_string(e.kind);
        QVariantMap m;
        m["id"] = QString::fromUtf8(id.data(), static_cast<qsizetype>(id.size()));
        m["title"] = QString::fromLatin1(e.title);
        m["note"] = QString::fromLatin1(e.note);
        out.append(m);
    }
    return out;
}

void Document::addBus(const QString& name, const QString& kind) {
    const auto parsed = ldoc::bus_kind_from_string(to_std(kind));
    if (!parsed) {
        emit notice(QStringLiteral("'%1' is not a kind of bus this build knows.").arg(kind));
        return;
    }
    ldoc::Bus b;
    b.id = ldoc::Id::generate();
    b.name = name.isEmpty() ? std::string{"Bus"} : to_std(name);
    b.kind = *parsed;
    run(ldoc::AddBus{std::move(b), session_->project().buses.size()});
}

void Document::removeBus(const QString& id) {
    const auto parsed = parse_id(id);
    const auto* bus = parsed ? session_->project().bus(*parsed) : nullptr;
    if (bus && bus->kind == ldoc::BusKind::Program) {
        emit notice(QStringLiteral("The Program channel cannot be deleted."));
        return;
    }
    if (parsed)
        run(ldoc::RemoveBus{*parsed});
}

/// Read-modify-write on one bus. The command carries the whole bus rather than a delta, so each
/// of these has to start from the current one -- and there is exactly one place that does it,
/// because a copy of this that forgot a field would silently reset it.
void Document::edit_bus(const QString& id, const std::function<void(ldoc::Bus&)>& change,
                        std::string_view gesture) {
    const auto parsed = parse_id(id);
    if (!parsed)
        return;
    const ldoc::Bus* existing = nullptr;
    for (const ldoc::Bus& b : session_->project().buses) {
        if (b.id == *parsed)
            existing = &b;
    }
    if (!existing)
        return;
    ldoc::Bus next = *existing;
    change(next);
    if (next == *existing)
        return; // nothing to put on the undo stack
    if (gesture.empty()) {
        run(ldoc::SetBus{std::move(next)});
        return;
    }
    const auto r = session_->run(ldoc::SetBus{std::move(next)}, gesture);
    if (!r)
        emit notice(qstr(r.error()));
}

void Document::renameBus(const QString& id, const QString& name) {
    if (name.isEmpty())
        return;
    edit_bus(id, [&](ldoc::Bus& b) { b.name = to_std(name); });
}

void Document::setBusGain(const QString& id, double gainDb, bool dragging) {
    // One gesture per fader, named by the bus, so dragging two of them in turn is two undo
    // steps even if the operator never lets go in between.
    const std::string gesture =
        dragging ? std::format("bus.gain:{}", to_std(id)) : std::string{};
    edit_bus(id, [gainDb](ldoc::Bus& b) { b.gain_db = gainDb; }, gesture);
}

void Document::endGesture() {
    session_->end_gesture();
}

void Document::setBusPan(const QString& id, double pan) {
    edit_bus(id, [pan](ldoc::Bus& b) { b.pan = std::clamp(pan, -1.0, 1.0); });
}

void Document::setBusMute(const QString& id, bool mute) {
    edit_bus(id, [mute](ldoc::Bus& b) { b.mute = mute; });
}

void Document::setBusMonitor(const QString& id, bool monitor) {
    edit_bus(id, [monitor](ldoc::Bus& b) { b.monitor = monitor; });
}

int Document::hiddenStripCount() const {
    int n = 0;
    for (const BusRow& b : buses_.rows()) {
        if (b.hidden)
            ++n;
    }
    for (const MixerStripRow& r : mixer_strips_.rows()) {
        if (r.hidden)
            ++n;
    }
    return n;
}

void Document::setBusHidden(const QString& id, bool hidden) {
    edit_bus(id, [hidden](ldoc::Bus& b) { b.hidden = hidden; });
}

void Document::setBusLevelLocked(const QString& id, bool locked) {
    edit_bus(id, [locked](ldoc::Bus& b) { b.level_locked = locked; });
}

/// Same shape for the selected source node's own routing, for the same reason.
void Document::edit_node_audio(const QString& sceneId, const QString& nodeId,
                               const std::function<void(ldoc::AudioRouting&)>& change,
                               std::string_view gesture) {
    const auto scene_parsed = parse_id(sceneId);
    const auto node_parsed = parse_id(nodeId);
    if (!scene_parsed || !node_parsed)
        return;
    const ldoc::Scene* s = session_->project().scene(*scene_parsed);
    if (!s)
        return;
    const ldoc::Node* n = ldoc::find_node(s->roots, *node_parsed);
    if (!n)
        return;
    const auto* placed = std::get_if<ldoc::SourceData>(&n->data);
    if (!placed) {
        emit notice(QStringLiteral("Only a source has audio of its own."));
        return;
    }
    ldoc::AudioRouting next = placed->audio;
    change(next);
    if (next == placed->audio)
        return;
    if (gesture.empty()) {
        run(ldoc::SetNodeAudio{s->id, n->id, std::move(next)});
        return;
    }
    const auto r = session_->run(ldoc::SetNodeAudio{s->id, n->id, std::move(next)}, gesture);
    if (!r)
        emit notice(qstr(r.error()));
}

void Document::edit_selected_audio(const std::function<void(ldoc::AudioRouting&)>& change) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    if (!s || !n)
        return;
    edit_node_audio(id_str(s->id), id_str(n->id), change);
}

void Document::setNodeGain(const QString& sceneId, const QString& nodeId, double gainDb,
                           bool dragging) {
    // One gesture per strip, as the bus faders do, so dragging two in turn is two undo steps
    // even if the operator never lets go in between. Closed by endGesture().
    const std::string gesture =
        dragging ? std::format("node.gain:{}", to_std(nodeId)) : std::string{};
    edit_node_audio(
        sceneId, nodeId, [gainDb](ldoc::AudioRouting& a) { a.gain_db = gainDb; }, gesture);
}

void Document::setNodeMute(const QString& sceneId, const QString& nodeId, bool mute) {
    edit_node_audio(sceneId, nodeId, [mute](ldoc::AudioRouting& a) { a.mute = mute; });
}

void Document::setNodeMonitor(const QString& sceneId, const QString& nodeId, bool monitor) {
    edit_node_audio(sceneId, nodeId, [monitor](ldoc::AudioRouting& a) { a.monitor = monitor; });
}

void Document::setNodeHidden(const QString& sceneId, const QString& nodeId, bool hidden) {
    edit_node_audio(sceneId, nodeId, [hidden](ldoc::AudioRouting& a) { a.hidden = hidden; });
}

void Document::setNodeLevelLocked(const QString& sceneId, const QString& nodeId, bool locked) {
    edit_node_audio(sceneId, nodeId,
                    [locked](ldoc::AudioRouting& a) { a.level_locked = locked; });
}

void Document::routeNode(const QString& sceneId, const QString& nodeId, const QString& busId) {
    const auto scene_id = parse_id(sceneId);
    const auto node_id = parse_id(nodeId);
    const auto bus = busId.isEmpty() ? std::nullopt : parse_id(busId);
    const auto& project = session_->project();
    if (!busId.isEmpty() && (!bus || !project.bus(*bus))) {
        emit notice(QStringLiteral("Choose an existing audio bus."));
        return;
    }
    const auto* scene = scene_id ? project.scene(*scene_id) : nullptr;
    const auto* node = scene && node_id ? ldoc::find_node(scene->roots, *node_id) : nullptr;
    if (!node)
        return;
    const auto* selected = std::get_if<ldoc::SourceData>(&node->data);
    if (!selected) {
        emit notice(QStringLiteral("Only a source has audio of its own."));
        return;
    }
    std::vector<ldoc::Command> steps;
    for (const auto& owner : project.scenes)
        ldoc::visit(owner.roots, [&](const ldoc::Node& placed_node) {
            const auto* placed = std::get_if<ldoc::SourceData>(&placed_node.data);
            if (!placed || (selected->source ? placed->source != selected->source
                                             : placed_node.id != node->id) ||
                placed->audio.bus == bus)
                return;
            auto routing = placed->audio;
            routing.bus = bus;
            steps.push_back(ldoc::SetNodeAudio{owner.id, placed_node.id, std::move(routing)});
        });
    if (!steps.empty())
        run(ldoc::make_batch(std::move(steps), "Route source in all scenes"));
}

void Document::routeSelectedNode(const QString& busId) {
    const auto* scene = current_scene();
    const auto* node = current_node();
    if (scene && node)
        routeNode(id_str(scene->id), id_str(node->id), busId);
}

void Document::setSelectedNodeGain(double gainDb) {
    edit_selected_audio([gainDb](ldoc::AudioRouting& a) { a.gain_db = gainDb; });
}

void Document::setSelectedNodeMute(bool mute) {
    edit_selected_audio([mute](ldoc::AudioRouting& a) { a.mute = mute; });
}

// ---- decks and outputs ------------------------------------------------------------------------

QVariantList Document::transitions() const {
    struct Entry {
        const char* id;
        const char* title;
    };
    static constexpr Entry kTransitions[] = {
        {"transition.cut", "Cut"},
        {"transition.fade", "Fade"},
        {"transition.fade-to-black", "Fade to Black"},
        {"transition.slide", "Slide"},
    };
    QVariantList out;
    for (const Entry& e : kTransitions) {
        QVariantMap m;
        m["id"] = QString::fromLatin1(e.id);
        m["title"] = QString::fromLatin1(e.title);
        // A cut needs nothing from a renderer; the rest do, and the panel marks them so an
        // operator is not told a fade works when nothing can draw one yet.
        m["implemented"] = std::string_view{e.id} != "transition.slide";
        out.append(m);
    }
    for (const auto& source : session_->project().sources) {
        if (!lcomp::timer_flag(source.settings, "transitionStinger")) continue;
        out.push_back(QVariantMap{{"id", QStringLiteral("transition.stinger:") + id_str(source.id)},
                                  {"title", qstr(source.name)}, {"implemented", true}});
    }
    return out;
}

QVariantList Document::destinationKinds() const {
    return Connectors::catalog();
}

QVariantList Document::codecs() const {
    // What a document may say, not what this machine can do: that is `encoders`.
    struct Entry {
        const char* codec;
        const char* impl;
        const char* title;
    };

    static constexpr Entry kCodecs[] = {
#ifdef _WIN32
        {"h264", "mediafoundation", "H.264 (Windows)"},
        {"hevc", "mediafoundation", "HEVC (Windows)"},
#else
#ifdef __APPLE__
        {"h264", "videotoolbox", "H.264 (Apple Hardware)"},
        {"hevc", "videotoolbox", "HEVC (Apple Hardware)"},
#endif
#endif
        {"h264", "nvenc", "H.264 (NVENC)"}, {"h264", "qsv", "H.264 (QuickSync)"},
        {"h264", "vaapi", "H.264 (VAAPI)"}, {"h264", "x264", "H.264 (x264)"},
        {"hevc", "nvenc", "HEVC (NVENC)"},  {"hevc", "qsv", "HEVC (QuickSync)"},
        {"av1", "nvenc", "AV1 (NVENC)"},    {"av1", "qsv", "AV1 (QuickSync)"},
        {"hevc", "vaapi", "HEVC (VAAPI)"},  {"av1", "vaapi", "AV1 (VAAPI)"},
        {"av1", "svt-av1", "AV1 (SVT)"},
    };
    QVariantList out;
    for (const Entry& e : kCodecs) {
        QVariantMap m;
        m["codec"] = QString::fromLatin1(e.codec);
        m["implementation"] = QString::fromLatin1(e.impl);
        m["title"] = QString::fromLatin1(e.title);
        out.append(m);
    }
    return out;
}

namespace {
QString encoder_id(const QString& codec, const QString& implementation, const QString& device) {
    return codec + '/' + implementation + (device.isEmpty() ? QString{} : '/' + device);
}

QVariantMap encoder_entry(const encode::AvailableEncoder& e) {
    const QString codec = qstr(e.codec), implementation = qstr(e.implementation);
    const QString name = codec == "h264" ? QStringLiteral("H.264") : codec.toUpper();
    const QString runs_on = !e.gpu.empty()                      ? qstr(e.gpu)
                            : implementation == "mediafoundation" ? Document::tr("chosen by Windows")
                                                                  : Document::tr("processor (%1)")
                                                                        .arg(implementation);
    return {{"id", encoder_id(codec, implementation, qstr(e.device))},
            {"codec", codec},
            {"implementation", implementation},
            {"device", qstr(e.device)},
            {"title", QStringLiteral("%1: %2").arg(name, runs_on)}};
}

QVariantList g_encoders;
/// Windows only: what the ffmpeg that exports finds, which is not the library that records.
QVariantList g_export_encoders;
bool g_encoders_known = false;
} // namespace

QVariantList Document::encoders() const {
    static bool asked = false;
    if (asked)
        return g_encoders;
    asked = true;
    // Opening each takes a moment, and longer the first time a driver is loaded, so the page
    // starts with the one that needs no hardware and the rest arrive.
#ifdef _WIN32
    g_encoders.append(encoder_entry({"h264", "mediafoundation", {}, {}}));
#else
    g_encoders.append(encoder_entry({"h264", "x264", {}, {}}));
#endif
    QThreadPool::globalInstance()->start([self = QPointer(this)] {
        QVariantList found;
        for (const auto& e : encode::available_encoders())
            found.append(encoder_entry(e));
        QVariantList exports;
#ifdef _WIN32
        const auto cards = encode::gpus();
        for (const auto& [kind, vendor] : {std::pair{"nvenc", 0x10deu}, {"qsv", 0x8086u}, {"amf", 0x1002u}})
            if (const auto card = std::ranges::find(cards, vendor, &encode::Gpu::vendor); card != cards.end())
                for (const char* codec : {"h264", "hevc"})
                    if (gpu_encodes(QStringLiteral("%1_%2").arg(codec, kind)))
                        exports.append(encoder_entry({codec, kind, {}, card->name}));
#endif
        QMetaObject::invokeMethod(
            qApp,
            [found, exports, self] {
                g_encoders = found;
                g_export_encoders = exports;
                g_encoders_known = true;
                if (self) {
                    emit const_cast<Document*>(self.data())->encodersChanged();
                    emit const_cast<Document*>(self.data())->problemsChanged();
                }
            },
            Qt::QueuedConnection);
    });
    return g_encoders;
}

bool Document::encodersKnown() const { return g_encoders_known; }

QString Document::encoderFor(const QString& codec, const QString& implementation,
                             const QString& device) const {
    QString wanted = implementation;
#ifdef __linux__
    if (wanted == "qsv") // The same hardware, by the driver used for it here.
        wanted = QStringLiteral("vaapi");
#endif
    for (const QVariant& entry : encoders()) {
        const auto e = entry.toMap();
        if (e["codec"] == codec && e["implementation"] == wanted &&
            (device.isEmpty() || e["device"] == device))
            return e["id"].toString();
    }
    return {};
}

QVariantList Document::exportEncoders(const QString& format) const {
    if (format != "h264" && format != "h265")
        return {};
    const QString codec = format == "h264" ? QStringLiteral("h264") : QStringLiteral("hevc");
    QVariantList out{QVariantMap{{"id", QString{}}, {"title", tr("Automatic")}}};
    (void)encoders(); // Asks the cards, the first time.
#ifdef _WIN32
    const QVariantList& all = g_export_encoders;
#else
    const QVariantList& all = g_encoders;
#endif
    for (const QVariant& entry : all) {
        const auto e = entry.toMap();
        // The ones that exist to be streamed with have no place in an export.
        if (const auto kind = e["implementation"].toString();
            e["codec"] == codec && kind != "x264" && kind != "mediafoundation")
            out.append(QVariantMap{{"id", e["id"].toString().section('/', 1)},
                                   {"title", e["title"].toString().section(": ", 1)}});
    }
    out.append(QVariantMap{{"id", "software"}, {"title", tr("Processor (slowest, smallest)")}});
    return out;
}

QVariantMap Document::encoderInstead(const QString& codec) const {
    // The list has the graphics cards first. Another codec only when nothing makes this one, and
    // H.264 then, which everything plays and streaming needs.
    for (const QString& wanted : {codec, QStringLiteral("h264")})
        for (const QVariant& entry : encoders())
            if (entry.toMap()["codec"] == wanted)
                return entry.toMap();
    return {};
}

QString Document::encoderTitle(const QString& codec, const QString& implementation) const {
    for (const QVariant& entry : codecs())
        if (const auto e = entry.toMap();
            e.value("codec") == codec && e.value("implementation") == implementation)
            return e.value("title").toString();
    return codec + '/' + implementation;
}

QVariantMap Document::stingerSettings(const QString& deckId) const {
    const auto id = parse_id(deckId);
    for (const auto& deck : session_->project().decks) {
        if (!id || deck.id != *id || !deck.transition.starts_with("transition.stinger:")) continue;
        const auto source_id = ldoc::Id::parse(deck.transition.substr(19));
        const auto* source = source_id ? session_->project().source(*source_id) : nullptr;
        if (!source) return {};
        return {{"sourceId", id_str(source->id)}, {"name", qstr(source->name)},
                {"file", qstr(lcomp::timer_text(source->settings, "localFile"))},
                {"cutMs", QVariant::fromValue(lcomp::timer_number(source->settings, "stingerCutMs", 500))},
                {"durationMs", QVariant::fromValue(lcomp::timer_number(source->settings, "stingerDurationMs", 1000))}};
    }
    return {};
}

void Document::setStingerTiming(const QString& deckId, int cutMs, int durationMs) {
    const auto details = stingerSettings(deckId);
    const auto id = parse_id(details.value("sourceId").toString());
    const auto* source = id ? session_->project().source(*id) : nullptr;
    if (!source) return;
    if (cutMs < 0 || durationMs < 1 || durationMs > 600000 || cutMs > durationMs) {
        emit notice(QStringLiteral("Stinger cut point must be within its duration.")); return;
    }
    auto copy = *source;
    copy.settings["stingerCutMs"] = static_cast<std::int64_t>(cutMs);
    copy.settings["stingerDurationMs"] = static_cast<std::int64_t>(durationMs);
    run(ldoc::SetSource{std::move(copy)});
}

bool Document::saveStinger(const QString& deckId, const QString& name, const QString& path,
                            int cutMs, int durationMs, const QString& sourceId) {

    const auto id = parse_id(deckId);
    const auto& project = session_->project();
    const auto deck = std::ranges::find(project.decks, id.value_or(ldoc::Id{}), &ldoc::Deck::id);
    const QFileInfo file(path);
    if (!id || deck == project.decks.end() || name.trimmed().isEmpty() || name.size() > 128 ||
        !file.isAbsolute() || !file.isFile() || !file.isReadable() ||
        durationMs <= 0 || durationMs > 600000 || cutMs < 0 || cutMs > durationMs) {
        emit notice(QStringLiteral("Choose a readable media file and a cut point within its duration."));
        return false;
    }
    const auto parsed_source = parse_id(sourceId);
    const auto* existing = parsed_source ? project.source(*parsed_source) : nullptr;
    if (!sourceId.isEmpty() && (!existing || existing->type != "source.media" ||
                               !lcomp::timer_flag(existing->settings, "transitionStinger"))) {
        emit notice(QStringLiteral("The stinger to edit no longer exists."));
        return false;
    }
    if (existing) {
        auto source = *existing;
        source.name = to_std(name.trimmed());
        source.settings["localFile"] = file.absoluteFilePath().toStdString();
        source.settings["stingerCutMs"] = static_cast<std::int64_t>(cutMs);
        source.settings["stingerDurationMs"] = static_cast<std::int64_t>(durationMs);
        run(ldoc::SetSource{std::move(source)});
        return true;
    }
    ldoc::Source source;
    source.id = ldoc::Id::generate();
    source.name = to_std(name.trimmed());
    source.type = "source.media";
    source.settings["localFile"] = file.absoluteFilePath().toStdString();
    source.settings["loop"] = false;
    source.settings["clearOnEnd"] = true;
    source.settings["restartOnActivate"] = true;
    source.settings["closeWhenInactive"] = false;
    source.settings["transitionStinger"] = true;
    source.settings["stingerCutMs"] = static_cast<std::int64_t>(cutMs);
    source.settings["stingerDurationMs"] = static_cast<std::int64_t>(durationMs);
    if (const auto* canvas = project.canvas(deck->canvas)) {
        source.settings["width"] = static_cast<std::int64_t>(canvas->width);
        source.settings["height"] = static_cast<std::int64_t>(canvas->height);
    }
    auto next = *deck;
    next.transition = "transition.stinger:" + source.id.to_string();
    next.transition_ms = durationMs;
    run(ldoc::make_batch({ldoc::AddSource{source, project.sources.size()}, ldoc::SetDeck{next}},
                         "Add stinger transition"));
    return true;
}

void Document::edit_deck(const QString& id, const std::function<void(ldoc::Deck&)>& change) {
    const auto parsed = parse_id(id);
    if (!parsed)
        return;
    const ldoc::Deck* existing = nullptr;
    for (const ldoc::Deck& d : session_->project().decks) {
        if (d.id == *parsed)
            existing = &d;
    }
    if (!existing)
        return;
    ldoc::Deck next = *existing;
    change(next);
    if (next == *existing)
        return;
    run(ldoc::SetDeck{std::move(next)});
}

void Document::setDeckProgram(const QString& deckId, const QString& sceneId) {
    const auto deck = parse_id(deckId);
    if (!deck)
        return;
    run(ldoc::SetDeckProgram{*deck, sceneId.isEmpty() ? std::nullopt : parse_id(sceneId)});
}

void Document::setDeckPreview(const QString& deckId, const QString& sceneId) {
    const auto deck = parse_id(deckId);
    if (!deck)
        return;
    run(ldoc::SetDeckPreview{*deck, sceneId.isEmpty() ? std::nullopt : parse_id(sceneId)});
}

QVariantMap Document::mainDeck() const {
    const auto& project = session_->project();
    if (project.canvases.empty()) return {};
    for (const auto& deck : project.decks) {
        if (deck.canvas != project.canvases.front().id) continue;
        return {{"id", id_str(deck.id)}, {"studio", deck.studio_mode},
                {"program", deck.program_scene ? id_str(*deck.program_scene) : QString{}},
                {"preview", deck.preview_scene ? id_str(*deck.preview_scene) : QString{}},
                {"transition", qstr(deck.transition)}, {"durationMs", deck.transition_ms},
                {"canTake", deck.preview_scene && deck.preview_scene != deck.program_scene}};
    }
    return {};
}

QVariantList Document::quickTransitions() const {
    const auto& extra = session_->project().settings.extra;
    if (const auto it = extra.find("studio.quick-transitions"); it != extra.end())
        if (const auto* json = std::get_if<std::string>(&it->second))
            return QJsonDocument::fromJson(QByteArray::fromStdString(*json)).array().toVariantList();
    return {QVariantMap{{"transition", "transition.cut"}, {"durationMs", 0}},
            QVariantMap{{"transition", "transition.fade"}, {"durationMs", 300}},
            QVariantMap{{"transition", "transition.fade-to-black"}, {"durationMs", 300}}};
}

void Document::setQuickTransition(int index, const QString& transition, int durationMs) {
    auto quick = quickTransitions();
    if (index < 0 || index > quick.size() || (index == quick.size() && quick.size() >= 32) ||
        durationMs < 0 || durationMs > 600000) return;
    const auto available = transitions();
    if (std::ranges::none_of(available, [&](const auto& value) {
            const auto entry = value.toMap();
            return entry.value("id") == transition && entry.value("implemented").toBool();
        })) return;
    const QVariantMap entry{{"transition", transition}, {"durationMs", durationMs}};
    if (index == quick.size()) quick.append(entry);
    else quick[index] = entry;
    auto settings = session_->project().settings;
    settings.extra["studio.quick-transitions"] = QJsonDocument(QJsonArray::fromVariantList(quick))
        .toJson(QJsonDocument::Compact).toStdString();
    run(ldoc::SetProjectSettings{std::move(settings)});
}

void Document::removeQuickTransition(int index) {
    auto quick = quickTransitions();
    if (index < 0 || index >= quick.size()) return;
    quick.removeAt(index);
    auto settings = session_->project().settings;
    settings.extra["studio.quick-transitions"] = QJsonDocument(QJsonArray::fromVariantList(quick))
        .toJson(QJsonDocument::Compact).toStdString();
    run(ldoc::SetProjectSettings{std::move(settings)});
}

void Document::triggerQuickTransition(int index) {
    const auto quick = quickTransitions();
    const auto deck = mainDeck();
    if (index < 0 || index >= quick.size() || !deck.value("studio").toBool() ||
        !deck.value("canTake").toBool()) return;
    const auto entry = quick[index].toMap();
    const auto available = transitions();
    if (entry.value("durationMs").toInt() < 0 || entry.value("durationMs").toInt() > 600000 ||
        std::ranges::none_of(available, [&](const auto& value) {
            const auto option = value.toMap();
            return option.value("id") == entry.value("transition") &&
                   option.value("implemented").toBool();
        })) return;
    setDeckTransition(deck.value("id").toString(), entry.value("transition").toString(),
                      entry.value("durationMs").toInt());
    takeDeck(deck.value("id").toString());
}

void Document::takeDeck(const QString& deckId) {
    const auto parsed = parse_id(deckId);
    if (!parsed)
        return;
    for (const ldoc::Deck& d : session_->project().decks) {
        if (d.id != *parsed)
            continue;
        if (!d.preview_scene) {
            emit notice(QStringLiteral("Nothing is staged on preview."));
            return;
        }
        if (d.program_scene && *d.program_scene == *d.preview_scene)
            return; // already on air; a take would be a no-op on the undo stack
        if (d.studio_mode)
            run(ldoc::make_batch({ldoc::SetDeckProgram{d.id, d.preview_scene},
                                 ldoc::SetDeckPreview{d.id, d.program_scene}}, "Take preview"));
        else
            run(ldoc::SetDeckProgram{d.id, d.preview_scene});
        return;
    }
}

void Document::setDeckStudioMode(const QString& deckId, bool studio) {
    if (mainDeck().value("id").toString() != deckId) return;
    edit_deck(deckId, [studio](ldoc::Deck& d) {
        d.studio_mode = studio;
        if (studio && !d.preview_scene) d.preview_scene = d.program_scene;
    });
}

void Document::setDeckTransition(const QString& deckId, const QString& transition,
                                 int durationMs) {
    edit_deck(deckId, [&](ldoc::Deck& d) {
        if (!transition.isEmpty())
            d.transition = to_std(transition);
        if (durationMs >= 0)
            d.transition_ms = durationMs;
    });
}

int Document::encodeCount() const {
    return static_cast<int>(session_->project().encodes.size());
}

void Document::addOutput(const QString& name) {
    const ldoc::Project& p = session_->project();
    if (p.canvases.empty()) {
        emit notice(QStringLiteral("An output needs a canvas to encode."));
        return;
    }
    // Its own encode, not a share of an existing one. Sharing is the point of ADR-0029, but it
    // has to be asked for: a new output that silently joined another's bitstream would make
    // changing its bitrate change someone else's stream, which is the surprise this model
    // exists to make visible rather than to hide.
    auto e = defaultEncode(*current_canvas());
    e.name = name.isEmpty() ? "Output" : to_std(name);

    ldoc::Output o;
    o.id = ldoc::Id::generate();
    o.name = name.isEmpty() ? std::string{"Output"} : to_std(name);
    o.encode = e.id;
    e.position = below_encoders(p);
    o.position = below_outputs(p);
    // Disabled, with nowhere to send to. An output that arrived enabled and pointed at a URL
    // would be one keystroke from going somewhere the operator did not choose.
    o.enabled = false;

    // One undo step: nobody who presses Ctrl+Z after adding an output wants the encode left
    // behind.
    run(ldoc::make_batch({ldoc::AddEncode{std::move(e), p.encodes.size()},
                          ldoc::AddOutput{std::move(o), p.outputs.size()}},
                         "Add output"));
}

namespace {
/// "Recording", then "Recording 2": the first that nothing in `named` is called.
std::string numbered(const std::string& word, const auto& named) {
    for (int n = 1;; ++n)
        if (const auto name = n == 1 ? word : std::format("{} {}", word, n);
            std::ranges::none_of(named, [&](const auto& it) { return it.name == name; }))
            return name;
}

/// Whether a destination is an armed recorder with everything it needs connected.
bool records(const ldoc::Project& p, const ldoc::Output& o) {
    const auto* video = p.encode(o.encode);
    if (o.destination.kind != ldoc::DestinationKind::File || !armed(p, o) || !video ||
        !p.canvas(video->canvas))
        return false;
    const auto* audio = o.audio_encode ? p.audio_encode(*o.audio_encode) : nullptr;
#ifdef _WIN32
    return !o.audio_encode || (audio && audio->codec == "aac" && p.bus(audio->bus));
#else
    return audio && p.bus(audio->bus);
#endif
}
} // namespace

void Document::removeOutput(const QString& id) {
    const auto parsed = parse_id(id);
    if (!parsed) return;
    if (canRemoveOutput(id))
        run(ldoc::RemoveOutput{*parsed});
}

bool Document::canRemoveOutput(const QString& id) const {
    const auto parsed = parse_id(id);
    const auto& outputs = session_->project().outputs;
    const auto it = std::ranges::find_if(outputs, [&](const auto& o) { return parsed && o.id == *parsed; });
    if (it == outputs.end() || it->destination.kind == ldoc::DestinationKind::Replay)
        return false;
    // One recorder always stays: it is what the Record button is for.
    return it->destination.kind != ldoc::DestinationKind::File ||
           std::ranges::count_if(outputs, [](const auto& o) {
               return o.destination.kind == ldoc::DestinationKind::File;
           }) > 1;
}

void Document::addRecorder() {
    const auto& p = session_->project();
    auto steps = arming_said(p);
    ldoc::Output o;
    o.id = ldoc::Id::generate();
    o.name = numbered("Recording", p.outputs);
    o.destination.kind = ldoc::DestinationKind::File;
    o.position = below_outputs(p);
    steps.push_back(ldoc::AddOutput{std::move(o), p.outputs.size()});
    run(ldoc::make_batch(std::move(steps), "Add recorder"));
}

void Document::addDestination() {
    const auto& p = session_->project();
    ldoc::Output o;
    o.id = ldoc::Id::generate();
    o.name = numbered("Destination", p.outputs);
    o.position = below_outputs(p);
    run(ldoc::AddOutput{std::move(o), p.outputs.size()});
}

QVariantList Document::recordingTargets() {
    const auto& p = session_->project();
    QVariantList all;
    QStringList loose;
    for (const auto& o : p.outputs)
        if (!records(p, o)) {
            if (o.destination.kind == ldoc::DestinationKind::File && armed(p, o))
                loose << qstr(o.name);
        } else
            all.append(QVariantMap{{"output", id_str(o.id)},
                                   {"encode", id_str(o.encode)},
                                   {"path", recordingPathFor(id_str(o.encode), id_str(o.id))}});
    if (!loose.isEmpty())
        emit notice(tr("Not recording %1: connect a video and an audio encoder to it first.")
                        .arg(loose.join(QStringLiteral(", "))));
    return all;
}

void Document::initializeEncodeGraph() {
    const auto& p = session_->project();
    const bool initialized = p.settings.extra.contains("encode.graph.initialized");

    std::vector<ldoc::Command> steps;
    // Arrange once; always repair missing permanent outputs from older versions.
    const auto place = [](auto nodes, double x, double top) {
        for (std::size_t i = 0; i < nodes.size(); ++i)
            if (nodes[i].position == ldoc::Vec2{})
                nodes[i].position = {x, top + 170.0 * static_cast<double>(i)};
        return nodes;
    };
    const auto encodes = initialized ? p.encodes : place(p.encodes, 400.0, 60.0);
    const auto origin = encodes.empty() ? ldoc::Vec2{400.0, 60.0} : encodes.front().position;
    for (const auto& e : encodes)
        if (e != *p.encode(e.id))
            steps.push_back(ldoc::SetEncode{e});
    auto audio = initialized ? p.audio_encodes : place(p.audio_encodes, 400.0,
                       60.0 + 170.0 * static_cast<double>(encodes.size()));
    for (std::size_t i = 0; i < audio.size(); ++i)
        if (audio[i] != p.audio_encodes[i])
            steps.push_back(ldoc::SetAudioEncode{audio[i]});
    if (!initialized && audio.empty()) {
        const auto bus = std::find_if(p.buses.begin(), p.buses.end(), [](const auto& b) {
            return b.kind == ldoc::BusKind::Program;
        });
        if (bus != p.buses.end()) {
            ldoc::AudioEncode a;
            a.id = ldoc::Id::generate();
            a.name = "Program AAC";
            a.bitrate_kbps = preference("audioKbps").toInt();
            a.bus = bus->id;
            a.position = {400.0, 60.0 + 170.0 * static_cast<double>(encodes.size())};
            audio.push_back(a);
            steps.push_back(ldoc::AddAudioEncode{a, p.audio_encodes.size()});
        }
    }
    auto outputs = initialized ? p.outputs : place(p.outputs, origin.x + 360.0, 60.0);
    for (std::size_t i = 0; i < outputs.size(); ++i)
        if (outputs[i] != p.outputs[i])
            steps.push_back(ldoc::SetOutput{outputs[i]});
    double next_y = origin.y;
    for (const auto& o : outputs)
        next_y = std::max(next_y, o.position.y + 170.0);
    for (const auto kind : {ldoc::DestinationKind::File, ldoc::DestinationKind::Replay}) {
        if (std::ranges::any_of(outputs, [kind](const auto& o) {
                return o.destination.kind == kind;
            }))
            continue;
        ldoc::Output o;
        o.id = ldoc::Id::generate();
        o.name = kind == ldoc::DestinationKind::File ? "Recording" : "Backtrack";
        o.enabled = kind == ldoc::DestinationKind::File; // Record works from the start.
        if (!encodes.empty())
            o.encode = encodes.front().id;
        if (!audio.empty())
            o.audio_encode = audio.front().id;
        o.destination.kind = kind;
        // A recording goes into the project's own Recordings folder unless the operator says
        // otherwise, which is what puts it in front of them on the Media tab afterwards. Only
        // for an output being created here: an existing one keeps wherever it was pointed.
        const auto folder = preference("recordingFolder").toString();
        if (kind == ldoc::DestinationKind::File && !folder.isEmpty())
            o.destination.url = to_std(folder);
        else if (kind == ldoc::DestinationKind::File && !session_->path().empty())
            o.destination.url = hasProject() ? to_std(project_dir_ + "/Recordings")
                                             : (session_->path() / "Recordings").string();
        o.destination.replay_seconds = preference("replaySeconds").toUInt();
        o.destination.replay_memory_mb = preference("replayMegabytes").toUInt();
        o.position = {origin.x + 360.0, next_y};
        next_y += 170.0;
        steps.push_back(ldoc::AddOutput{o, outputs.size()});
        outputs.push_back(o);
    }
    if (!initialized) {
        auto settings = p.settings;
        settings.extra["encode.graph.initialized"] = true;
        steps.push_back(ldoc::SetProjectSettings{std::move(settings)});
    }
    if (!steps.empty())
        run(ldoc::make_batch(std::move(steps), "Initialize Encode graph"));
}

QVariantMap Document::streamingTarget() const {
    const auto& p = session_->project();
    const ldoc::Output* selected = nullptr;
    for (const auto& o : p.outputs) {
        if (!o.enabled || o.destination.kind == ldoc::DestinationKind::File ||
            o.destination.kind == ldoc::DestinationKind::Replay)
            continue;
        if (selected)
            return {{"reason", tr("Arm exactly one streaming destination for basic RTMP.")}};
        selected = &o;
    }
    if (!selected)
        return {{"reason", tr("Configure and arm an RTMP destination in Encode.")}};
    const auto& d = selected->destination;
    const QUrl url(qstr(d.url), QUrl::StrictMode);
    if ((d.kind != ldoc::DestinationKind::Rtmp && d.kind != ldoc::DestinationKind::Rtmps) ||
        !url.isValid() || url.scheme() != qstr(std::string(ldoc::to_string(d.kind))) ||
        url.host().isEmpty() || url.path().isEmpty() || url.hasFragment() ||
        !url.userInfo().isEmpty() || qstr(d.url).contains(QRegularExpression("[\\x00-\\x20]")))
        return {{"reason", tr("Enter a valid RTMP or RTMPS server URL with an application path.")}};
    const auto* video = p.encode(selected->encode);
    const auto* audio = selected->audio_encode ? p.audio_encode(*selected->audio_encode) : nullptr;
    if (!video || !p.canvas(video->canvas) || video->encoder.codec != "h264" || !audio ||
        audio->codec != "aac" || !p.bus(audio->bus))
        return {{"reason", tr("Connect H.264 video and AAC audio to the streaming destination.")}};
    return {{"outputId", id_str(selected->id)}, {"reason", tr("Start the armed RTMP destination")}};
}

QString Document::recordingEncodeId() const {
    const auto& p = session_->project();
    for (const auto& o : p.outputs)
        if (records(p, o))
            return id_str(o.encode);
    return {};
}

void Document::disconnectGraphPort(const QString& kind, const QString& id, const QString& port) {
    const auto parsed = parse_id(id);
    if (!parsed)
        return;
    const auto& p = session_->project();
    std::vector<ldoc::Command> steps;
    const bool outgoing = port == QLatin1String("output");
    for (auto e : p.encodes) {
        if ((kind == "encode" && port == "input" && e.id == *parsed) ||
            (kind == "canvas" && outgoing && e.canvas == *parsed)) {
            if (!e.canvas.is_nil()) {
                e.canvas = ldoc::Id::nil();
                steps.push_back(ldoc::SetEncode{std::move(e)});
            }
        }
    }
    for (auto e : p.audio_encodes) {
        if ((kind == "audio-encode" && port == "input" && e.id == *parsed) ||
            (kind == "bus" && outgoing && e.bus == *parsed)) {
            if (!e.bus.is_nil()) {
                e.bus = ldoc::Id::nil();
                steps.push_back(ldoc::SetAudioEncode{std::move(e)});
            }
        }
    }
    for (auto o : p.outputs) {
        bool changed = false;
        if ((kind == "output" && port == "video" && o.id == *parsed) ||
            (kind == "encode" && outgoing && o.encode == *parsed)) {
            changed = !o.encode.is_nil();
            o.encode = ldoc::Id::nil();
        }
        if ((kind == "output" && port == "audio" && o.id == *parsed) ||
            (kind == "audio-encode" && outgoing && o.audio_encode == *parsed)) {
            changed = o.audio_encode.has_value();
            o.audio_encode.reset();
        }
        if (changed)
            steps.push_back(ldoc::SetOutput{std::move(o)});
    }
    if (!steps.empty())
        run(ldoc::make_batch(std::move(steps), "Disconnect graph port"));
}

bool Document::connectGraphPorts(const QString& sourceKind, const QString& sourceId,
                                 const QString& targetKind, const QString& targetId,
                                 const QString& targetPort) {
    const auto source = parse_id(sourceId);
    const auto target = parse_id(targetId);
    if (!source || !target)
        return false;
    const auto& p = session_->project();
    std::optional<ldoc::Command> command;
    if (sourceKind == "canvas" && targetKind == "encode" && targetPort == "input") {
        const auto* existing = p.encode(*target);
        if (!existing || !p.canvas(*source)) return false;
        if (existing->canvas == *source) return true;
        auto next = *existing;
        next.canvas = *source;
        retitle_if_auto(p, *existing, next);
        command = ldoc::SetEncode{std::move(next)};
    } else if (sourceKind == "bus" && targetKind == "audio-encode" && targetPort == "input") {
        const auto* existing = p.audio_encode(*target);
        const auto* bus = p.bus(*source);
        if (!existing || !bus ||
            (bus->kind != ldoc::BusKind::Program && bus->kind != ldoc::BusKind::Vod &&
             bus->kind != ldoc::BusKind::Track && bus->kind != ldoc::BusKind::Submix))
            return false;
        if (existing->bus == *source) return true;
        auto next = *existing;
        next.bus = *source;
        command = ldoc::SetAudioEncode{std::move(next)};
    } else if (targetKind == "output") {
        const auto existing = std::ranges::find(p.outputs, *target, &ldoc::Output::id);
        if (existing == p.outputs.end()) return false;
        auto next = *existing;
        if (sourceKind == "encode" && targetPort == "video" && p.encode(*source))
            next.encode = *source;
        else if (sourceKind == "audio-encode" && targetPort == "audio" && p.audio_encode(*source))
            next.audio_encode = *source;
        else
            return false;
        if (next == *existing) return true;
        // Replacing a wire keeps both encoders; this edits only the destination's input.
        command = ldoc::SetOutput{std::move(next)};
    }
    if (!command)
        return false;
    const auto result = session_->run(*command);
    if (!result)
        emit notice(qstr(result.error()));
    return result.has_value();
}

void Document::removeEncode(const QString& id) {
    const auto parsed = parse_id(id);
    if (!parsed || !session_->project().encode(*parsed)) return;
    std::vector<ldoc::Command> steps;
    for (auto o : session_->project().outputs)
        if (o.encode == *parsed) {
            o.encode = {};
            steps.push_back(ldoc::SetOutput{std::move(o)});
        }
    steps.push_back(ldoc::RemoveEncode{*parsed});
    run(ldoc::make_batch(std::move(steps), "Remove video encode"));
}

void Document::edit_output(const QString& id, const std::function<void(ldoc::Output&)>& change) {
    const auto parsed = parse_id(id);
    if (!parsed)
        return;
    const ldoc::Output* existing = nullptr;
    for (const ldoc::Output& o : session_->project().outputs) {
        if (o.id == *parsed)
            existing = &o;
    }
    if (!existing)
        return;
    ldoc::Output next = *existing;
    change(next);
    if (next == *existing)
        return;
    run(ldoc::SetOutput{std::move(next)});
}

void Document::renameOutput(const QString& id, const QString& name) {
    if (name.isEmpty())
        return;
    edit_output(id, [&](ldoc::Output& o) { o.name = to_std(name); });
}

void Document::setOutputEnabled(const QString& id, bool enabled) {
    const auto parsed = parse_id(id);
    const auto& p = session_->project();
    const auto it = std::ranges::find_if(p.outputs, [&](const auto& o) { return parsed && o.id == *parsed; });
    if (it == p.outputs.end() || armed(p, *it) == enabled)
        return;
    std::vector<ldoc::Command> steps;
    if (it->destination.kind == ldoc::DestinationKind::File)
        steps = arming_said(p);
    auto next = *it;
    next.enabled = enabled;
    steps.push_back(ldoc::SetOutput{std::move(next)});
    run(ldoc::make_batch(std::move(steps), enabled ? "Arm output" : "Disarm output"));
}

void Document::setAllOutputsEnabled(bool enabled) {
    std::vector<ldoc::Command> steps;
    for (ldoc::Output o : session_->project().outputs) {
        // Recording and Backtrack are driven by Record/Replay; disarming Backtrack would also
        // stop the replay buffer, so they are not part of "all destinations".
        const bool streaming = o.destination.kind != ldoc::DestinationKind::File &&
                               o.destination.kind != ldoc::DestinationKind::Replay;
        const bool armable = !enabled || !o.destination.url.empty();
        if (!streaming || o.enabled == enabled || !armable)
            continue;
        o.enabled = enabled;
        steps.push_back(ldoc::SetOutput{std::move(o)});
    }
    if (!steps.empty())
        run(ldoc::make_batch(std::move(steps), enabled ? "Enable all outputs" : "Disable all outputs"));
}

void Document::addEncode() {
    const ldoc::Project& p = session_->project();
    // Not connected to anything, so at whatever size the canvas it is given turns out to have.
    auto e = defaultEncode(p.canvases.empty() ? ldoc::Canvas{} : p.canvases.front());
    e.canvas = ldoc::Id::nil();
    e.rescale.reset();
    e.name = numbered("Encoder", p.encodes);
    e.position = below_encoders(p);
    run(ldoc::AddEncode{std::move(e), p.encodes.size()});
}

void Document::setEncodeCanvas(const QString& id, const QString& canvasId) {
    const auto parsed = parse_id(id);
    const auto canvas = parse_id(canvas_key(canvasId));
    if (!parsed || !canvas)
        return;
    const ldoc::Encode* existing = session_->project().encode(*parsed);
    if (!existing)
        return;
    if (!session_->project().canvas(*canvas)) {
        emit notice(QStringLiteral("That canvas is no longer in the project."));
        return;
    }
    ldoc::Encode next = *existing;
    next.canvas = *canvas;
    // The generated name carries the resolution and the canvas decides it, so a name nobody
    // typed has to follow the move -- the same rule setEncodeRescale works by.
    retitle_if_auto(session_->project(), *existing, next);
    if (next == *existing)
        return;
    run(ldoc::SetEncode{std::move(next)});
}

void Document::renameEncode(const QString& id, const QString& name) {
    if (name.isEmpty())
        return;
    const auto parsed = parse_id(id);
    if (!parsed)
        return;
    const ldoc::Encode* existing = session_->project().encode(*parsed);
    if (!existing)
        return;
    ldoc::Encode next = *existing;
    next.name = to_std(name);
    if (next == *existing)
        return;
    run(ldoc::SetEncode{std::move(next)});
}

void Document::setEncodeRescale(const QString& id, int width, int height, const QString& filter) {
    if (!filter.isEmpty() && !QStringList{"bilinear", "bicubic", "lanczos"}.contains(filter)) {
        emit notice(QStringLiteral("Unknown rescale filter."));
        return;
    }
    if ((width != 0 || height != 0) &&
        (width < 2 || height < 2 || width > 16384 || height > 16384 || width % 2 || height % 2)) {
        emit notice(QStringLiteral("Output dimensions must be even numbers from 2 to 16384."));
        return;
    }
    const auto parsed = parse_id(id);
    if (!parsed)
        return;
    const ldoc::Encode* existing = session_->project().encode(*parsed);
    if (!existing)
        return;
    ldoc::Encode next = *existing;
    if (!filter.isEmpty())
        next.encoder.extra["rescale_filter"] = to_std(filter);
    // Zero means "no rescale": send the canvas at its own size. A rescale equal to the canvas
    // is not the same thing stored -- it would survive a canvas resize and quietly pin the
    // encode to the old size.
    if (width <= 0 || height <= 0)
        next.rescale.reset();
    else
        next.rescale = ldoc::Vec2{static_cast<double>(width), static_cast<double>(height)};
    retitle_if_auto(session_->project(), *existing, next);
    if (next == *existing)
        return;
    run(ldoc::SetEncode{std::move(next)});
}

void Document::setOutputEncode(const QString& output_id, const QString& encode_id) {
    const auto out_parsed = parse_id(output_id);
    const auto enc_parsed = parse_id(encode_id);
    if (!out_parsed || !enc_parsed)
        return;
    const ldoc::Project& p = session_->project();
    const ldoc::Output* out = nullptr;
    for (const ldoc::Output& o : p.outputs) {
        if (o.id == *out_parsed)
            out = &o;
    }
    const ldoc::Encode* onto = p.encode(*enc_parsed);
    if (!out || !onto || out->encode == *enc_parsed)
        return;

    ldoc::Output next = *out;
    next.encode = *enc_parsed;
    run(ldoc::SetOutput{std::move(next)});
}

void Document::addOutputOnEncode(const QString& encode_id, const QString& name) {
    const auto parsed = parse_id(encode_id);
    if (!parsed)
        return;
    const ldoc::Project& p = session_->project();
    if (!p.encode(*parsed)) {
        emit notice(QStringLiteral("That encode is gone."));
        return;
    }
    ldoc::Output o;
    o.id = ldoc::Id::generate();
    o.name = name.isEmpty() ? std::string{"Output"} : to_std(name);
    o.encode = *parsed;
    o.position = below_outputs(p);
    // Disabled and pointed nowhere, exactly as addOutput makes one. Sharing an encode does not
    // make a destination any less of a thing that could go live by accident.
    o.enabled = false;
    run(ldoc::AddOutput{std::move(o), p.outputs.size()});
}

void Document::edit_encode(const QString& id, const std::function<void(ldoc::Encode&)>& change) {
    const auto parsed = parse_id(id);
    if (!parsed) return;
    const auto& p = session_->project();
    const auto* existing = p.encode(*parsed);
    if (!existing) return;
    ldoc::Encode next = *existing;
    change(next);
    if (next.encoder.implementation == "nvenc") {
        if (next.encoder.preset.empty()) next.encoder.preset = "p5";
        auto& profile = next.encoder.extra["nvenc.profile"];
        const auto* text = std::get_if<std::string>(&profile);
        if (!text || text->empty() || next.encoder.codec != existing->encoder.codec)
            profile = std::string{next.encoder.codec == "h264" ? "high" : "main"};
    }
    retitle_if_auto(p, *existing, next);
    if (next == *existing)
        return;
    run(ldoc::SetEncode{std::move(next)});
}

void Document::edit_audio_encode(const QString& id,
                                 const std::function<void(ldoc::AudioEncode&)>& change,
                                 std::string_view gesture) {
    const auto parsed = parse_id(id);
    if (!parsed)
        return;
    const auto* existing = session_->project().audio_encode(*parsed);
    if (!existing)
        return;
    ldoc::AudioEncode next = *existing;
    change(next);
    if (next == *existing)
        return; // nothing to put on the undo stack
    if (gesture.empty()) {
        run(ldoc::SetAudioEncode{std::move(next)});
        return;
    }
    const auto r = session_->run(ldoc::SetAudioEncode{std::move(next)}, gesture);
    if (!r)
        emit notice(qstr(r.error()));
}

void Document::addAudioEncode() {
    const ldoc::Project& p = session_->project();
    ldoc::AudioEncode e;
    e.id = ldoc::Id::generate();
    e.codec = "aac";
    e.bitrate_kbps = preference("audioKbps").toInt();
    e.name = numbered("Audio Encoder", p.audio_encodes);
    e.position = below_encoders(p);
    run(ldoc::AddAudioEncode{std::move(e), p.audio_encodes.size()});
}

void Document::removeAudioEncode(const QString& id) {
    const auto parsed = parse_id(id);
    if (!parsed || !session_->project().audio_encode(*parsed))
        return;
    // The command refuses while an output still names it, so clear those first rather than
    // handing the operator a refusal they would have to undo by hand.
    std::vector<ldoc::Command> steps;
    for (const ldoc::Output& o : session_->project().outputs) {
        if (o.audio_encode && *o.audio_encode == *parsed) {
            ldoc::Output next = o;
            next.audio_encode.reset();
            steps.push_back(ldoc::SetOutput{std::move(next)});
        }
    }
    steps.push_back(ldoc::RemoveAudioEncode{*parsed});
    run(ldoc::make_batch(std::move(steps), "Remove audio encode"));
}

void Document::renameAudioEncode(const QString& id, const QString& name) {
    if (name.isEmpty())
        return;
    edit_audio_encode(id, [&](ldoc::AudioEncode& e) { e.name = to_std(name); });
}

void Document::setAudioEncodeBus(const QString& id, const QString& busId) {
    const auto parsed = parse_id(busId);
    if (!parsed)
        return;
    edit_audio_encode(id, [&](ldoc::AudioEncode& e) { e.bus = *parsed; });
}

void Document::setAudioEncodeCodec(const QString& id, const QString& codec) {
    if (codec != QLatin1String("aac") && codec != QLatin1String("opus"))
        return;
    edit_audio_encode(id, [&](ldoc::AudioEncode& e) { e.codec = to_std(codec); });
}

void Document::setAudioEncodeBitrate(const QString& id, int kbps) {
    if (kbps <= 0)
        return;
    edit_audio_encode(id, [kbps](ldoc::AudioEncode& e) { e.bitrate_kbps = kbps; });
}

QVariantMap Document::audioEncodeSettings(const QString& id) const {
    const auto parsed = parse_id(id);
    if (!parsed)
        return {};
    const auto* e = session_->project().audio_encode(*parsed);
    if (!e)
        return {};
    const ldoc::Bus* b = session_->project().bus(e->bus);
    return {{"id", id_str(e->id)},
            {"name", qstr(e->name)},
            {"busId", b ? id_str(e->bus) : QString{}},
            {"busName", b ? qstr(b->name) : QString{}},
            {"codec", qstr(e->codec)},
            {"bitrateKbps", e->bitrate_kbps}};
}

QVariantList Document::audioEncodeChoices() const {
    QVariantList choices;
    for (const ldoc::AudioEncode& e : session_->project().audio_encodes)
        choices.append(QVariantMap{{"id", id_str(e.id)}, {"name", qstr(e.name)}});
    return choices;
}

QVariantList Document::audioBusChoices() const {
    QVariantList choices;
    // Program, VOD and the numbered tracks: the buses that are a destination for a mix rather
    // than a place one source arrives. An input bus is not something to encode.
    for (const ldoc::Bus& b : session_->project().buses) {
        if (b.kind == ldoc::BusKind::Program || b.kind == ldoc::BusKind::Vod ||
            b.kind == ldoc::BusKind::Track || b.kind == ldoc::BusKind::Submix)
            choices.append(QVariantMap{{"id", id_str(b.id)}, {"name", qstr(b.name)}});
    }
    return choices;
}

void Document::setOutputAudioEncode(const QString& outputId, const QString& audioEncodeId) {
    // An empty id means no audio, which is a destination that goes out silent. validate()
    // warns rather than refusing, because a silent file capture is a thing someone can mean.
    std::optional<ldoc::Id> wanted;
    if (!audioEncodeId.isEmpty()) {
        const auto parsed = parse_id(audioEncodeId);
        if (!parsed || !session_->project().audio_encode(*parsed))
            return;
        wanted = *parsed;
    }
    edit_output(outputId, [&](ldoc::Output& o) { o.audio_encode = wanted; });
}

QString Document::outputAudioEncode(const QString& outputId) const {
    const auto parsed = parse_id(outputId);
    if (!parsed)
        return {};
    for (const ldoc::Output& o : session_->project().outputs) {
        if (o.id == *parsed)
            return o.audio_encode ? id_str(*o.audio_encode) : QString{};
    }
    return {};
}

void Document::setRecordingDirectory(const QString& outputId, const QString& path) {
    const auto id = parse_id(outputId);
    const auto& outputs = session_->project().outputs;
    const auto output = std::find_if(outputs.begin(), outputs.end(),
        [&](const auto& item) { return id && item.id == *id; });
    if (output == outputs.end() || output->destination.kind != ldoc::DestinationKind::File)
        return;
    QString directory = path.trimmed();
    if (directory == "~" || directory.startsWith("~/"))
        directory.replace(0, 1, QDir::homePath());
    if (!directory.isEmpty()) {
        if (directory.contains(QChar::Null) || !QDir::isAbsolutePath(directory) ||
            !QFileInfo(directory).isDir()) {
            emit notice(QStringLiteral("Choose an existing absolute recording directory."));
            return;
        }
        directory = QDir::cleanPath(directory);
    }
    setOutputDestination(outputId, QStringLiteral("file"), directory);
}

QStringList Document::fontStyles(const QString& family) const {
    auto styles = QFontDatabase::styles(family);
    // A family Qt does not know returns nothing, and a field with no options cannot be set at
    // all, so fall back to the one style every face has rather than offering an empty list.
    if (styles.isEmpty())
        styles.append(QStringLiteral("Regular"));
    return styles;
}

QString Document::recordingDirectory() const {
    for (const auto& output : session_->project().outputs)
        if (output.destination.kind == ldoc::DestinationKind::File &&
            !output.destination.url.empty())
            return qstr(output.destination.url);
    if (const auto folder = preference("recordingFolder").toString(); !folder.isEmpty())
        return folder;
    if (hasProject())
        return project_dir_ + "/Recordings";
    return session_->path().empty() ? QDir::homePath()
                                   : qstr(session_->path().parent_path().string());
}

QString Document::replayOutputId() const {
    for (const auto& output : session_->project().outputs)
        if (output.destination.kind == ldoc::DestinationKind::Replay) return id_str(output.id);
    return {};
}

void Document::setReplaySettings(const QString& id, int seconds, int memoryMB) {
    if (seconds < 1 || seconds > 86400 || memoryMB < 1 || memoryMB > 1048576) {
        emit notice(tr("Replay requires 1–86400 seconds and 1–1048576 MB."));
        return;
    }
    edit_output(id, [&](ldoc::Output& output) {
        if (output.destination.kind != ldoc::DestinationKind::Replay) return;
        output.destination.replay_seconds = static_cast<std::uint32_t>(seconds);
        output.destination.replay_memory_mb = static_cast<std::uint32_t>(memoryMB);
    });
}

QString Document::replayPath() const {
    for (const auto& output : session_->project().outputs) {
        if (output.destination.kind != ldoc::DestinationKind::Replay) continue;
        auto path = recordingPathFor(id_str(output.encode));
        if (!path.isEmpty())
            path = path.chopped(4) + QStringLiteral("_clip.mkv");
        return path;
    }
    return {};
}

QString Document::recordingPathFor(const QString& encodeId, const QString& outputId) const {
    const auto parsed = parse_id(encodeId);
    if (!parsed)
        return {};
    const ldoc::Encode* e = session_->project().encode(*parsed);
    if (!e)
        return {};
    QString folder;
    if (const auto wanted = parse_id(outputId))
        for (const auto& o : session_->project().outputs)
            if (o.id == *wanted)
                folder = qstr(o.destination.url);
    const auto base =
        std::filesystem::path{to_std(folder.isEmpty() ? recordingDirectory() : folder)};
    const QDateTime now = QDateTime::currentDateTime();
    QString name = qstr(e->name).simplified();
    name.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]+")), QStringLiteral("-"));
    if (name.isEmpty())
        name = QStringLiteral("recording");
#ifdef _WIN32
    const auto suffix = QStringLiteral(".mp4");
#else
    const auto suffix = QStringLiteral(".mkv");
#endif
    const auto at = [&](const QString& stem) {
        return qstr((base / to_std(stem + suffix)).string());
    };
    const QString pattern = preference("recordingName").toString();
    if (pattern.isEmpty())
        return at(QStringLiteral("%1-%2-%3")
                      .arg(name, now.toString(QStringLiteral("yyyyMMdd-hhmmss-zzz")),
                           id_str(ldoc::Id::generate())));
    // A name of the operator's own can come round again, and a recording never starts over an
    // existing file: count up past what is there and past what this run has already given out,
    // which may not have been written yet.
    const QString stem = recordingName(pattern, name, now);
    static QSet<QString> given;
    QString path = at(stem);
    for (int n = 2; given.contains(path) || QFileInfo::exists(path); ++n)
        path = at(QStringLiteral("%1-%2").arg(stem).arg(n));
    given.insert(path);
    return path;
}

QString Document::recordingName(const QString& pattern, const QString& output,
                                const QDateTime& when) {
    QString name = pattern;
    name.replace(QStringLiteral("{output}"), output);
    name.replace(QStringLiteral("{date}"), when.toString(QStringLiteral("yyyy-MM-dd")));
    name.replace(QStringLiteral("{time}"), when.toString(QStringLiteral("hh-mm-ss")));
    // Whatever a file name may not have on any of the three systems.
    static const QRegularExpression refused(QStringLiteral("[\\x00-\\x1f<>:\"/\\\\|?*]+"));
    name = name.replace(refused, QStringLiteral("-")).simplified().left(120);
    while (name.startsWith(QLatin1Char('.')))
        name.remove(0, 1);
    while (name.endsWith(QLatin1Char('.')) || name.endsWith(QLatin1Char(' ')))
        name.chop(1);
    return name.isEmpty() ? QStringLiteral("recording") : name;
}

QString Document::encodeCanvasOf(const QString& encodeId) const {
    const auto parsed = parse_id(encodeId);
    if (!parsed)
        return {};
    const ldoc::Encode* e = session_->project().encode(*parsed);
    return e && session_->project().canvas(e->canvas) ? id_str(e->canvas) : QString{};
}

QVariantList Document::outputsWithAudio() const {
    QVariantList out;
    for (const ldoc::Output& o : session_->project().outputs) {
        if (o.audio_encode)
            out.append(QVariantMap{{"id", id_str(o.id)},
                                   {"audioEncode", id_str(*o.audio_encode)}});
    }
    return out;
}

void Document::setGraphPosition(const QString& kind, const QString& id, double x, double y,
                                bool dragging) {
    // One gesture per node, named by it, so dragging two in turn is two undo steps even if the
    // operator never lets go in between -- the same handling a fader gets.
    const std::string gesture =
        dragging ? std::format("graph.move:{}", to_std(id)) : std::string{};
    const ldoc::Vec2 at{x, y};
    if (kind == QLatin1String("encode")) {
        const auto parsed = parse_id(id);
        if (!parsed)
            return;
        const auto* existing = session_->project().encode(*parsed);
        if (!existing || existing->position == at)
            return;
        ldoc::Encode next = *existing;
        next.position = at;
        if (gesture.empty()) {
            run(ldoc::SetEncode{std::move(next)});
            return;
        }
        const auto r = session_->run(ldoc::SetEncode{std::move(next)}, gesture);
        if (!r)
            emit notice(qstr(r.error()));
        return;
    }
    if (kind == QLatin1String("audio-encode")) {
        edit_audio_encode(id, [at](ldoc::AudioEncode& e) { e.position = at; }, gesture);
        return;
    }
    if (kind != QLatin1String("output"))
        return;
    const auto parsed = parse_id(id);
    if (!parsed)
        return;
    const ldoc::Output* existing = nullptr;
    for (const ldoc::Output& o : session_->project().outputs) {
        if (o.id == *parsed)
            existing = &o;
    }
    if (!existing || existing->position == at)
        return;
    ldoc::Output next = *existing;
    next.position = at;
    if (gesture.empty()) {
        run(ldoc::SetOutput{std::move(next)});
        return;
    }
    const auto r = session_->run(ldoc::SetOutput{std::move(next)}, gesture);
    if (!r)
        emit notice(qstr(r.error()));
}

void Document::setOutputBitrate(const QString& id, int kbps) {
    const auto encode = outputEncoderSettings(id).value("id").toString();
    setEncodeBitrate(encode, kbps);
}

void Document::setEncodeBitrate(const QString& id, int kbps) {
    edit_encode(id, [kbps](ldoc::Encode& e) { e.encoder.bitrate_kbps = kbps; });
}

void Document::setOutputEncoder(const QString& id, const QString& codec, const QString& implementation) {
    const auto encode = outputEncoderSettings(id).value("id").toString();
    setEncodeEncoder(encode, codec, implementation);
}

void Document::setEncodeEncoder(const QString& id, const QString& codec,
                                const QString& implementation, const QString& device) {
    bool supported = false;
    for (const auto& entry : codecs()) {
        const auto choice = entry.toMap();
        supported = supported || (choice.value("codec").toString() == codec &&
                                  choice.value("implementation").toString() == implementation);
    }
    if (!supported) {
        emit notice(QStringLiteral("Unknown video encoder configuration."));
        return;
    }
    edit_encode(id, [&](ldoc::Encode& e) {
        if (e.encoder.implementation != to_std(implementation)) {
            e.encoder.preset.clear();
            if ((e.encoder.rate_control == "crf" && implementation != "x264") ||
                (e.encoder.rate_control == "cqp" && implementation != "nvenc"))
                e.encoder.rate_control = "cbr";
        }
        e.encoder.codec = to_std(codec);
        e.encoder.implementation = to_std(implementation);
        if (device.isEmpty())
            e.encoder.extra.erase("encoder.device");
        else
            e.encoder.extra["encoder.device"] = to_std(device);
        if (implementation == "nvenc") {
            auto& profile = e.encoder.extra["nvenc.profile"];
            const auto* text = std::get_if<std::string>(&profile);
            const auto allowed = codec == "h264" ? QStringList{"baseline", "main", "high"}
                               : codec == "hevc" ? QStringList{"main", "main10"} : QStringList{"main"};
            if (!text || !allowed.contains(qstr(*text)))
                profile = to_std(codec == "h264" ? QStringLiteral("high") : QStringLiteral("main"));
        }
    });
}

void Document::setOutputService(const QString& id, const QString& service) {
    const auto entry = Connectors::service(service);
    if (entry.isEmpty()) return;
    const auto kind = ldoc::destination_kind_from_string(to_std(entry.value("kind").toString()));
    if (!kind) return;
    if (connectors_.target() == id) connectors_.cancel();
    edit_output(id, [&](ldoc::Output& o) {
        if (o.destination.kind == ldoc::DestinationKind::File ||
            o.destination.kind == ldoc::DestinationKind::Replay) return;
        o.destination.service = to_std(service);
        o.destination.kind = *kind;
        o.destination.url.clear();
        o.destination.credential_ref.clear();
        o.enabled = false;
        const auto servers = entry.value("servers").toList();
        if (!servers.isEmpty()) {
            const auto url = servers.first().toMap().value("id").toString();
            o.destination.url = to_std(url);
            if (url.startsWith("rtmps://")) o.destination.kind = ldoc::DestinationKind::Rtmps;
        }
    });
}

void Document::connectOutputAccount(const QString& id) {
    const auto settings = outputEncoderSettings(id);
    if (settings.isEmpty()) return;
    connectors_.start(id, settings.value("service").toString(), id_str(session_->project().id));
}

void Document::setOutputDestination(const QString& id, const QString& kind, const QString& url) {
    const auto parsed_kind = ldoc::destination_kind_from_string(to_std(kind));
    if (!kind.isEmpty() && !parsed_kind) {
        emit notice(QStringLiteral("'%1' is not a kind of destination this build knows.")
                        .arg(kind));
        return;
    }
    edit_output(id, [&](ldoc::Output& o) {
        const auto permanent = [](ldoc::DestinationKind k) {
            return k == ldoc::DestinationKind::File || k == ldoc::DestinationKind::Replay;
        };
        if (parsed_kind && *parsed_kind != o.destination.kind &&
            (permanent(o.destination.kind) || permanent(*parsed_kind)))
            return;
        if (parsed_kind)
            o.destination.kind = *parsed_kind;
        o.destination.url = to_std(url);
    });
}

QVariantList Document::encodeChoices() const {
    QVariantList choices;
    for (const auto& e : session_->project().encodes) {
        QVariantList destinations;
        for (const auto& o : session_->project().outputs) {
            if (o.encode == e.id)
                destinations.append(QVariantMap{{"id", id_str(o.id)}, {"name", qstr(o.name)}});
        }
        choices.append(QVariantMap{{"id", id_str(e.id)}, {"name", qstr(e.name)},
                                   {"destinations", destinations}});
    }
    return choices;
}

QVariantMap Document::outputEncoderSettings(const QString& id) const {
    const auto parsed = parse_id(id);
    if (!parsed) return {};
    for (const auto& o : session_->project().outputs) {
        if (o.id == *parsed) {
            auto settings = encodeSettings(id_str(o.encode));
            settings["outputName"] = qstr(o.name);
            const auto kind = ldoc::to_string(o.destination.kind);
            settings["destinationKind"] = QString::fromUtf8(kind.data(), static_cast<qsizetype>(kind.size()));
            settings["url"] = qstr(o.destination.url);
            settings["credentialRef"] = qstr(o.destination.credential_ref);
            settings["enabled"] = armed(session_->project(), o);
            settings["replaySeconds"] = o.destination.replay_seconds;
            settings["replayMemoryMB"] = o.destination.replay_memory_mb;
            const auto fallback = o.destination.kind == ldoc::DestinationKind::Rtmps
                ? QStringLiteral("rtmp") : settings["destinationKind"].toString();
            settings["service"] = o.destination.service.empty() ? fallback : qstr(o.destination.service);
            settings["serviceIcon"] = Connectors::iconFor(settings["service"].toString(),
                                                          settings["destinationKind"].toString());
            return settings;
        }
    }
    return {};
}

QVariantMap Document::encodeSettings(const QString& id) const {
    const auto parsed = parse_id(id);
    if (!parsed) return {};
    if (const auto* e = session_->project().encode(*parsed)) {
        QVariantMap extra;
        for (const auto& [key, value] : e->encoder.extra) {
            if (const auto* text = std::get_if<std::string>(&value)) extra[qstr(key)] = qstr(*text);
            else if (const auto* flag = std::get_if<bool>(&value)) extra[qstr(key)] = *flag;
            else if (const auto* number = std::get_if<std::int64_t>(&value))
                extra[qstr(key)] = QVariant::fromValue(static_cast<qlonglong>(*number));
        }
        QString preset = qstr(e->encoder.preset);
        if (e->encoder.implementation == "nvenc") {
            if (preset.isEmpty()) preset = QStringLiteral("p5");
            if (extra.value("nvenc.profile").toString().isEmpty())
                extra["nvenc.profile"] = e->encoder.codec == "h264" ? "high" : "main";
        }
        return {{"id", id_str(e->id)}, {"name", qstr(e->name)},
                {"rateControl", qstr(e->encoder.rate_control)},
                {"preset", preset}, {"extra", extra},
                {"width", e->rescale ? e->rescale->x : 0},
                {"height", e->rescale ? e->rescale->y : 0},
                {"codec", qstr(e->encoder.codec)},
                {"implementation", qstr(e->encoder.implementation)},
                {"bitrate", e->encoder.bitrate_kbps},
                {"keyframeMs", e->encoder.keyframe_interval_ms}};
    }
    return {};
}

void Document::setOutputEncodingOptions(const QString& id, const QString& rateControl, const QString& preset, int keyframeMs) {
    const auto encode = outputEncoderSettings(id).value("id").toString();
    setEncodeOptions(encode, rateControl, preset, keyframeMs);
}

void Document::setEncodeOptions(const QString& id, const QString& rateControl,
                                        const QString& preset, int keyframeMs) {
    if ((rateControl != "cbr" && rateControl != "vbr" && rateControl != "cqp" &&
         rateControl != "crf") || keyframeMs < 0 || keyframeMs > 600000 ||
        preset.size() > 128 || preset.contains(QChar::Null)) {
        emit notice(QStringLiteral("Invalid encoder settings."));
        return;
    }
    edit_encode(id, [&](ldoc::Encode& e) {
        e.encoder.rate_control = to_std(rateControl);
        e.encoder.preset = to_std(preset.trimmed());
        e.encoder.keyframe_interval_ms = keyframeMs;
    });
}

void Document::makeOutputEncodeIndependent(const QString& id) {
    const auto parsed = parse_id(id);
    if (!parsed) return;
    const auto& p = session_->project();
    for (const auto& o : p.outputs) {
        if (o.id != *parsed) continue;
        const auto* existing = p.encode(o.encode);
        if (!existing) return;
        const auto users = std::count_if(p.outputs.begin(), p.outputs.end(),
            [&](const auto& other) { return other.encode == o.encode; });
        if (users < 2) return;
        auto copy = *existing;
        copy.id = ldoc::Id::generate();
        copy.name += " (independent)";
        auto output = o;
        output.encode = copy.id;
        run(ldoc::make_batch({ldoc::AddEncode{copy, p.encodes.size()},
                             ldoc::SetOutput{output}}, "Make encoder independent"));
        return;
    }
}

void Document::setOutputEncoderExtra(const QString& id, const QString& key, const QVariant& value) {
    const auto encode = outputEncoderSettings(id).value("id").toString();
    setEncodeExtra(encode, key, value);
}

std::optional<ldoc::ParamValue> Document::encoderExtraValue(
    const QString& key, const QVariant& value) {
    const QMap<QString, QStringList> enums{
        {"nvenc.tuning", {"hq", "ll", "ull", "lossless"}},
        {"nvenc.multipass", {"disabled", "quarter", "full"}},
        {"nvenc.profile", {"", "baseline", "main", "high", "main10"}},
        {"x264.profile", {"", "baseline", "main", "high"}},
        {"x264.tune", {"", "film", "animation", "grain", "stillimage", "psnr", "ssim", "fastdecode", "zerolatency"}},
        {"audio.codec", {"aac", "opus"}},
        {"rescale_filter", {"bilinear", "bicubic", "lanczos"}}
    };
    const QMap<QString, QPair<int, int>> numbers{
        {"nvenc.bframes", {0, 4}}, {"x264.buffer_kbps", {0, 1000000}},
        {"quality", {0, 63}}, {"gpu", {-1, 255}}, {"audio.track", {1, 6}},
        {"audio.vod_track", {0, 6}}, {"audio.bitrate_kbps", {32, 512}}
    };
    const QStringList flags{"nvenc.lookahead", "nvenc.adaptive_quantization", "x264.custom_buffer"};
    ldoc::ParamValue stored;
    bool valid = false;
    if (enums.contains(key)) {
        valid = value.metaType().id() == QMetaType::QString && enums[key].contains(value.toString());
        stored = to_std(value.toString());
    } else if (numbers.contains(key)) {
        bool ok = false;
        const double number = value.toDouble(&ok);
        const auto bounds = numbers[key];
        valid = ok && std::isfinite(number) && std::floor(number) == number &&
                number >= bounds.first && number <= bounds.second;
        stored = valid ? static_cast<std::int64_t>(number) : std::int64_t{0};
    } else if (flags.contains(key)) {
        valid = value.metaType().id() == QMetaType::Bool;
        stored = value.toBool();
    } else if (key == "encoder.device") {
        static const QRegularExpression address(
            QStringLiteral("^(?:[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]|[0-9a-f]{4}:[0-9a-f]{4}(?:#\\d)?)?$"));
        valid = address.match(value.toString()).hasMatch();
        stored = to_std(value.toString());
    } else if (key == "nvenc.options" || key == "x264.options") {
        const auto text = value.toString();
        valid = value.metaType().id() == QMetaType::QString && text.size() <= 4096 &&
                !text.contains(QChar::Null) && !text.contains('\n') && !text.contains('\r');
        stored = to_std(text);
    }
    return valid ? std::optional<ldoc::ParamValue>{stored} : std::nullopt;
}

void Document::setEncodeExtra(const QString& id, const QString& key, const QVariant& value) {
    const auto stored = encoderExtraValue(key, value);
    if (!stored) {
        emit notice(QStringLiteral("Invalid encoder option."));
        return;
    }
    edit_encode(id, [&](ldoc::Encode& e) { e.encoder.extra[to_std(key)] = *stored; });
}

void Document::saveOutputKey(const QString& id, const QString& key) {
    const auto parsed = parse_id(id);
    if (!parsed || key.isEmpty() || key.size() > 16384 || key.contains(QChar::Null)) {
        emit notice(QStringLiteral("Enter a nonempty stream key (at most 16384 characters)."));
        emit outputKeySaveFinished(id, false);
        return;
    }
    QString ref;
    bool found = false;
    for (const auto& o : session_->project().outputs) {
        if (o.id == *parsed) {
            ref = qstr(o.destination.credential_ref);
            found = true;
            break;
        }
    }
    if (!found) {
        emit outputKeySaveFinished(id, false);
        return;
    }
    // A copied profile starts with the keys of the one it was copied from. A new key is its own.
    if (ref.isEmpty() || credentialShared(ref))
        ref = QStringLiteral("munkicast-output-%1").arg(id_str(ldoc::Id::generate()));
#ifdef _WIN32
    QString error;
    auto secret = key.toUtf8();
    const bool stored = store_stream_key(ref, secret, error);
    secret.fill('\0');
    if (stored)
        setOutputCredentialRef(id, ref);
    emit notice(stored ? QStringLiteral("Stream key saved in Windows Credential Manager.") : error);
    emit outputKeySaveFinished(id, stored);
    return;
#endif
    const auto projectId = session_->project().id;
    const auto service = outputEncoderSettings(id).value("service");
    // The project or the service may have changed while the key was being saved.
    const auto finish = [this, id, ref, projectId, service](bool stored, const QString& message) {
        const bool same = stored && session_->project().id == projectId &&
                          outputEncoderSettings(id).value("service") == service;
        if (same)
            setOutputCredentialRef(id, ref);
        emit notice(message);
        emit outputKeySaveFinished(id, same);
    };
#ifdef __APPLE__
    if (!g_key_helper) {
        QThreadPool::globalInstance()->start([self = QPointer(this), ref, finish, secret = key.toUtf8()]() mutable {
            QString error;
            const bool stored = store_stream_key(ref, secret, error);
            secret.fill('\0');
            QMetaObject::invokeMethod(qApp, [self, finish, stored, error] {
                if (self)
                    finish(stored, stored ? QStringLiteral("Stream key saved in the Mac's keychain.") : error);
            });
        });
        return;
    }
#endif
    const auto helper = QStandardPaths::findExecutable(QStringLiteral("secret-tool"));
    if (helper.isEmpty()) {
        emit notice(QStringLiteral("Install secret-tool and unlock a Secret Service keyring to save keys."));
        emit outputKeySaveFinished(id, false);
        return;
    }
    auto* process = new QProcess(this);
    auto* timeout = new QTimer(process);
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, process, [process] { process->kill(); });
    connect(process, &QProcess::errorOccurred, this,
            [this, process, id](QProcess::ProcessError error) {
                if (error == QProcess::FailedToStart) {
                    emit notice(QStringLiteral("Could not start the stream key store."));
                    emit outputKeySaveFinished(id, false);
                    process->deleteLater();
                }
            });
    connect(process, &QProcess::finished, this,
            [process, timeout, finish](int code, QProcess::ExitStatus status) {
        timeout->stop();
        const bool stored = status == QProcess::NormalExit && code == 0;
        finish(stored, stored ? QStringLiteral("Stream key saved in the system keyring.")
                              : QStringLiteral("Stream key was not saved. Check that the Secret Service keyring is unlocked."));
        process->deleteLater();
    });
    process->start(helper, {QStringLiteral("store"), QStringLiteral("--label=MunkiCast stream key"),
                            QStringLiteral("application"), QStringLiteral("munkicast"),
                            QStringLiteral("credential"), ref});
    process->write(key.toUtf8());
    process->closeWriteChannel();
    timeout->start(30000);
}

void Document::setOutputCredentialRef(const QString& id, const QString& ref) {
    edit_output(id, [&](ldoc::Output& o) { o.destination.credential_ref = to_std(ref); });
}

// ---- the nodes of the current scene -----------------------------------------------------------

namespace {

/// Where a new node goes: inside the selected group if one is selected, otherwise at the top of
/// the scene. Top, because `roots[0]` is the front-most node and a new thing should be visible.
struct Destination {
    std::optional<ldoc::Id> parent;
    std::size_t index = 0;
};

} // namespace

void Document::addSourceNode(const QString& name) {
    const ldoc::Scene* s = current_scene();
    if (!s)
        return;
    ldoc::Node n = ldoc::make_node(ldoc::NodeKind::Source,
                                   name.isEmpty() ? std::string{"Source"} : to_std(name));
    const QString id = id_str(n.id);

    Destination dest;
    if (const ldoc::Node* sel = current_node(); sel && sel->is_group())
        dest.parent = sel->id;
    run(ldoc::AddNode{s->id, dest.parent, dest.index, std::move(n)});
    selectNode(id);
}

void Document::addGroup(const QString& name) {
    const ldoc::Scene* s = current_scene();
    if (!s)
        return;
    ldoc::Node n = ldoc::make_node(ldoc::NodeKind::Group,
                                   name.isEmpty() ? std::string{"Group"} : to_std(name));
    const QString id = id_str(n.id);
    run(ldoc::AddNode{s->id, std::nullopt, 0, std::move(n)});
    selectNode(id);
}

void Document::groupSelectedNodes() {
    const ldoc::Scene* s = current_scene();
    const QStringList chosen = selectedNodes();
    if (!s || chosen.isEmpty()) {
        emit notice(QStringLiteral("Select the sources to group first."));
        return;
    }

    // Where the group goes: the place of the topmost selected node, so the grouped items keep
    // their draw order relative to everything else (ADR-0037). selectedNodes() is already in
    // scene order, so the first entry is that node.
    struct At {
        std::optional<ldoc::Id> parent;
        std::size_t index = 0;
        bool found = false;
    };
    const auto place_of = [&](const ldoc::Id& wanted) {
        At at;
        const std::function<void(const std::vector<ldoc::Node>&, std::optional<ldoc::Id>)> walk =
            [&](const std::vector<ldoc::Node>& nodes, std::optional<ldoc::Id> parent) {
                for (std::size_t i = 0; i < nodes.size(); ++i) {
                    if (nodes[i].id == wanted) {
                        at = At{parent, i, true};
                        return;
                    }
                    if (const auto* g = std::get_if<ldoc::GroupData>(&nodes[i].data))
                        walk(g->children, nodes[i].id);
                }
            };
        walk(s->roots, std::nullopt);
        return at;
    };

    const auto first = parse_id(chosen.front());
    if (!first)
        return;
    const At top = place_of(*first);
    if (!top.found)
        return;

    // A node cannot be moved inside a group that is itself being moved inside the new one, and
    // a group that contains another selected node would take it along twice. Dropping the
    // descendants is right rather than refusing: selecting a group and something inside it
    // plainly means "group these", and the inner one is already coming.
    QStringList moving;
    for (const QString& id : chosen) {
        const auto parsed = parse_id(id);
        if (parsed && !inside_any(*s, chosen, *parsed))
            moving << id;
    }
    if (moving.isEmpty())
        return;

    ldoc::Node group = ldoc::make_node(ldoc::NodeKind::Group, "Group");
    const ldoc::Id group_id = group.id;

    std::vector<ldoc::Command> steps;
    steps.push_back(ldoc::AddNode{s->id, top.parent, top.index, std::move(group)});
    // In order, each to the end of the group, so the list inside reads the way it read outside.
    std::size_t at = 0;
    for (const QString& id : moving) {
        const auto parsed = parse_id(id);
        if (!parsed)
            continue;
        steps.push_back(ldoc::MoveNode{s->id, *parsed, group_id, at});
        ++at;
    }
    run(ldoc::make_batch(std::move(steps), "Group sources"));
    selectNode(id_str(group_id));
}

QString Document::parentOfNode(const QString& nodeId) const {
    const ldoc::Scene* s = current_scene();
    const auto wanted = parse_id(nodeId);
    if (!s || !wanted)
        return {};
    QString found;
    const std::function<void(const std::vector<ldoc::Node>&, const QString&)> walk =
        [&](const std::vector<ldoc::Node>& nodes, const QString& parent) {
            for (const ldoc::Node& n : nodes) {
                if (n.id == *wanted) {
                    found = parent;
                    return;
                }
                if (const auto* g = std::get_if<ldoc::GroupData>(&n.data))
                    walk(g->children, id_str(n.id));
            }
        };
    walk(s->roots, QString{});
    return found;
}

void Document::ungroupNode(const QString& nodeId) {
    const ldoc::Scene* s = current_scene();
    const auto parsed = parse_id(nodeId);
    const ldoc::Node* group = (s && parsed) ? ldoc::find_node(s->roots, *parsed) : nullptr;
    if (!group)
        return;
    const auto* data = std::get_if<ldoc::GroupData>(&group->data);
    if (!data) {
        emit notice(QStringLiteral("Only a group can be taken apart."));
        return;
    }
    if (data->size && !data->children.empty()) {
        emit notice(QStringLiteral("This group has saved surface bounds; ungrouping could change "
                                   "clipping and blending. Move its sources out individually."));
        return;
    }
    const ldoc::Scene* group_scene = current_scene();
    if (const auto* canvas = current_canvas(); canvas && group_scene &&
        (!group_space(*group, node_space(*group_scene, group->id, *canvas)).isIdentity() ||
         group->blend.opacity != 1.0)) {
        emit notice(QStringLiteral("Reset the group's transform and opacity before ungrouping; "
                                   "ungrouping now would change its children's picture."));
        return;
    }

    // Where the group sits now, so its children land in its place rather than at the top.
    std::optional<ldoc::Id> parent;
    std::size_t index = 0;
    {
        const std::function<bool(const std::vector<ldoc::Node>&, std::optional<ldoc::Id>)> walk =
            [&](const std::vector<ldoc::Node>& nodes, std::optional<ldoc::Id> within) {
                for (std::size_t i = 0; i < nodes.size(); ++i) {
                    if (nodes[i].id == *parsed) {
                        parent = within;
                        index = i;
                        return true;
                    }
                    if (const auto* g = std::get_if<ldoc::GroupData>(&nodes[i].data)) {
                        if (walk(g->children, nodes[i].id))
                            return true;
                    }
                }
                return false;
            };
        walk(s->roots, std::nullopt);
    }

    // An empty group is just removed. Moving nothing and then deleting it is the same
    // outcome with an extra step in the undo description.
    std::vector<ldoc::Command> steps;
    std::size_t at = index;
    for (const ldoc::Node& child : data->children) {
        steps.push_back(ldoc::MoveNode{s->id, child.id, parent, at});
        ++at;
    }
    steps.push_back(ldoc::RemoveNode{s->id, *parsed});
    // The children's ids, read before the command runs -- `group` points into the project and
    // the batch rewrites it.
    QStringList freed;
    for (const ldoc::Node& child : data->children)
        freed << id_str(child.id);

    run(ldoc::make_batch(std::move(steps),
                         std::format("Ungroup {}", group->name)));

    // Selected after, not before: the rebuild the session triggers prunes anything that is not
    // in the scene, and before the move the children were still inside the group.
    selected_node_.clear();
    also_selected_.clear();
    if (!freed.isEmpty()) {
        selected_node_ = freed.takeLast();
        also_selected_ = freed;
        selection_anchor_ = selected_node_;
    }
    emit selectionChanged();
}

void Document::selectAllNodes() {
    const ldoc::Scene* s = current_scene();
    if (!s || s->roots.empty())
        return;
    QStringList all;
    for (const ldoc::Node& n : s->roots)
        all << id_str(n.id);
    // The last one leads, so the Properties panel points at the bottom of the list rather
    // than at nothing -- and so a following ctrl-click has an anchor to measure from.
    selected_node_ = all.takeLast();
    also_selected_ = all;
    selection_anchor_ = selected_node_;
    emit selectionChanged();
}

namespace {

/// Where a node sits: its parent, and its index among that parent's children.
struct Seat {
    std::optional<ldoc::Id> parent;
    std::size_t index = 0;
    bool found = false;
};

Seat seat_of(const ldoc::Scene& scene, const ldoc::Id& wanted) {
    Seat out;
    const std::function<bool(const std::vector<ldoc::Node>&, std::optional<ldoc::Id>)> walk =
        [&](const std::vector<ldoc::Node>& nodes, std::optional<ldoc::Id> parent) {
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                if (nodes[i].id == wanted) {
                    out = Seat{parent, i, true};
                    return true;
                }
                if (const auto* g = std::get_if<ldoc::GroupData>(&nodes[i].data)) {
                    if (walk(g->children, nodes[i].id))
                        return true;
                }
            }
            return false;
        };
    walk(scene.roots, std::nullopt);
    return out;
}

/// Whether `target` is `root` or sits anywhere inside it. Dropping a group into its own
/// contents is the one move that cannot be allowed: the tree would stop being a tree.
bool within(const ldoc::Scene& scene, const ldoc::Id& root, const ldoc::Id& target) {
    const ldoc::Node* n = ldoc::find_node(scene.roots, root);
    if (!n)
        return false;
    bool found = false;
    ldoc::visit(*n, [&](const ldoc::Node& each) {
        if (each.id == target)
            found = true;
    });
    return found;
}

} // namespace

void Document::moveSelectedIntoGroup(const QString& groupId) {
    const ldoc::Scene* s = current_scene();
    const QStringList chosen = selectedNodes();
    if (!s || chosen.isEmpty())
        return;

    std::optional<ldoc::Id> into;
    if (!groupId.isEmpty()) {
        const auto parsed = parse_id(groupId);
        const ldoc::Node* g = parsed ? ldoc::find_node(s->roots, *parsed) : nullptr;
        if (!g || !std::holds_alternative<ldoc::GroupData>(g->data)) {
            emit notice(QStringLiteral("That is not a group."));
            return;
        }
        into = *parsed;
    }

    // Where they land: the end of the group, in the order they are in now, so the list reads
    // the way it read before the move.
    std::size_t at = 0;
    if (into) {
        const ldoc::Node* g = ldoc::find_node(s->roots, *into);
        const auto* data = g ? std::get_if<ldoc::GroupData>(&g->data) : nullptr;
        at = data ? data->children.size() : 0;
    } else {
        at = s->roots.size();
    }

    std::vector<ldoc::Command> steps;
    for (const QString& id : chosen) {
        const auto parsed = parse_id(id);
        if (!parsed || inside_any(*s, chosen, *parsed))
            continue;
        // A node already in the right place is not a move, and MoveNode would make an undo
        // step out of it.
        if (parentOfNode(id) == groupId)
            continue;
        steps.push_back(ldoc::MoveNode{s->id, *parsed, into, at});
        ++at;
    }
    if (steps.empty())
        return;
    run(steps.size() == 1
            ? steps.front()
            : ldoc::make_batch(std::move(steps),
                               std::format("Move {} sources", steps.size())));
}

void Document::toggleGroupExpanded(const QString& canvasId, const QString& nodeId) {
    const auto* scene = scene_of_canvas(canvas_key(canvasId));
    const auto id = parse_id(nodeId);
    const auto* node = scene && id ? ldoc::find_node(scene->roots, *id) : nullptr;
    if (!node || !node->is_group())
        return;
    if (collapsed_groups_.removeAll(nodeId) == 0)
        collapsed_groups_ << nodeId;
    selectNodeOn(canvasId, nodeId);
    rebuild();
}

QVariantMap Document::nodeAtRow(int row) const {
    const auto it = nodes_by_canvas_.find(current_canvas_);
    if (it == nodes_by_canvas_.end() || !it->second)
        return {};
    const std::vector<NodeRow>& rows = it->second->rows();
    if (row < 0 || static_cast<std::size_t>(row) >= rows.size())
        return {};
    QVariantMap m;
    m["id"] = rows[static_cast<std::size_t>(row)].id;
    m["isGroup"] = rows[static_cast<std::size_t>(row)].isGroup;
    return m;
}

int Document::rowOfNode(const QString& nodeId) const {
    const auto it = nodes_by_canvas_.find(current_canvas_);
    if (it == nodes_by_canvas_.end() || !it->second)
        return -1;
    const std::vector<NodeRow>& rows = it->second->rows();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].id == nodeId)
            return static_cast<int>(i);
    }
    return -1;
}

bool Document::canDropAt(const QString& targetId, const QString& zone) const {
    const ldoc::Scene* s = current_scene();
    const auto target = parse_id(targetId);
    if (!s || !target)
        return false;
    const ldoc::Node* t = ldoc::find_node(s->roots, *target);
    if (!t)
        return false;
    if (zone == QLatin1String("into") && !std::holds_alternative<ldoc::GroupData>(t->data))
        return false;

    const QStringList chosen = selectedNodes();
    if (chosen.isEmpty())
        return false;
    for (const QString& id : chosen) {
        const auto parsed = parse_id(id);
        if (!parsed)
            continue;
        // Into itself, or into something it contains: the move has no meaning and the tree
        // would stop being one.
        if (within(*s, *parsed, *target))
            return false;
    }
    return true;
}

void Document::dropSelectedAt(const QString& targetId, const QString& zone) {
    const ldoc::Scene* s = current_scene();
    const auto target = parse_id(targetId);
    if (!s || !target || !canDropAt(targetId, zone))
        return;

    std::optional<ldoc::Id> parent;
    std::size_t index = 0;
    if (zone == QLatin1String("into")) {
        const ldoc::Node* t = ldoc::find_node(s->roots, *target);
        const auto* g = t ? std::get_if<ldoc::GroupData>(&t->data) : nullptr;
        parent = *target;
        // The top of the group, which is the front of the draw order -- a layers panel drops
        // what you dragged above what was already there.
        index = 0;
        static_cast<void>(g);
    } else {
        const Seat at = seat_of(*s, *target);
        if (!at.found)
            return;
        parent = at.parent;
        index = zone == QLatin1String("below") ? at.index + 1 : at.index;
    }

    // Moved in order, each after the last, so a multi-row drag keeps its arrangement.
    const QStringList chosen = selectedNodes();
    std::vector<ldoc::Command> steps;
    std::size_t at = index;
    for (const QString& id : chosen) {
        const auto parsed = parse_id(id);
        if (!parsed || inside_any(*s, chosen, *parsed))
            continue;
        // Moving a node down within its own parent: every node before it shifts up by one as
        // it leaves, so the index it was given counts one too many.
        const Seat from = seat_of(*s, *parsed);
        std::size_t landing = at;
        if (from.found && from.parent == parent && from.index < at && landing > 0)
            --landing;
        steps.push_back(ldoc::MoveNode{s->id, *parsed, parent, landing});
        ++at;
    }
    if (steps.empty())
        return;
    run(steps.size() == 1
            ? steps.front()
            : ldoc::make_batch(std::move(steps),
                               std::format("Move {} sources", steps.size())));
}

void Document::removeSelectedNodes() {
    const ldoc::Scene* s = current_scene();
    const QStringList chosen = selectedNodes();
    if (!s || chosen.isEmpty())
        return;
    std::vector<ldoc::Command> steps;
    for (const QString& id : chosen) {
        const auto parsed = parse_id(id);
        if (!parsed || inside_any(*s, chosen, *parsed))
            continue;
        steps.push_back(ldoc::RemoveNode{s->id, *parsed});
    }
    if (steps.empty())
        return;
    run(steps.size() == 1
            ? steps.front()
            : ldoc::make_batch(std::move(steps),
                               std::format("Remove {} sources", steps.size())));
}

void Document::removeNode(const QString& id) {
    const ldoc::Scene* s = current_scene();
    const auto parsed = parse_id(id);
    if (s && parsed)
        run(ldoc::RemoveNode{s->id, *parsed});
}

void Document::renameNode(const QString& id, const QString& name) {
    const ldoc::Scene* s = current_scene();
    const auto parsed = parse_id(id);
    if (s && parsed)
        run(ldoc::RenameNode{s->id, *parsed, to_std(name)});
}

void Document::setNodeVisible(const QString& id, bool visible) {
    const ldoc::Scene* s = current_scene();
    const auto parsed = parse_id(id);
    if (s && parsed)
        run(ldoc::SetNodeVisible{s->id, *parsed, visible});
}

void Document::setNodeLocked(const QString& id, bool locked) {
    const ldoc::Scene* s = current_scene();
    const auto parsed = parse_id(id);
    if (s && parsed)
        run(ldoc::SetNodeLocked{s->id, *parsed, locked});
}

void Document::moveNode(const QString& id, int delta) {
    const ldoc::Scene* s = current_scene();
    const auto parsed = parse_id(id);
    if (!s || !parsed || delta == 0)
        return;

    // Find the node's siblings so the move stays within its own level: the Sources panel's up and
    // down move a thing within its group, not out of it.
    const std::function<bool(const std::vector<ldoc::Node>&, std::optional<ldoc::Id>)> search =
        [&](const std::vector<ldoc::Node>& nodes,
            std::optional<ldoc::Id> parent) -> bool {
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            if (nodes[i].id == *parsed) {
                const auto target = static_cast<std::ptrdiff_t>(i) + delta;
                if (target < 0 || target >= static_cast<std::ptrdiff_t>(nodes.size()))
                    return true; // already at the end; not an error, just nothing to do
                run(ldoc::MoveNode{s->id, *parsed, parent,
                                   static_cast<std::size_t>(target)});
                return true;
            }
            if (const auto* kids = nodes[i].children()) {
                if (search(*kids, nodes[i].id))
                    return true;
            }
        }
        return false;
    };
    search(s->roots, std::nullopt);
}

// ---- properties -------------------------------------------------------------------------------

/// The pixel size of the surface the selected node is positioned against: the canvas, or the
/// group's surface when it is nested. Every px-to-fraction conversion in the shell divides by
/// this (ADR-0070). Falls back to 1x1 rather than 0x0 so a conversion is never a division by
/// zero -- a canvas with no size has nothing placed on it anyway.
ldoc::Vec2 Document::current_node_space() const {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    const ldoc::Canvas* c = current_canvas();
    if (!s || !n || !c || c->width <= 0 || c->height <= 0)
        return {1.0, 1.0};
    return node_space(*s, n->id, *c);
}

void Document::setNodePosition(double x, double y) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    if (!s || !n)
        return;
    const ldoc::Vec2 space = current_node_space();
    ldoc::Transform t = n->transform;
    t.position = ldoc::Vec2{x / space.x, y / space.y};
    run(ldoc::SetNodeTransform{s->id, n->id, t});
}

void Document::setNodeFrame(double x, double y, double scaleX, double scaleY, bool dragging) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    if (!s || !n || n->locked)
        return;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(scaleX) || !std::isfinite(scaleY))
        return;
    ldoc::Transform t = n->transform;
    t.position = ldoc::Vec2{x, y};
    t.scale = ldoc::Vec2{scaleX, scaleY};
    if (t == n->transform)
        return;
    const ldoc::SetNodeTransform command{s->id, n->id, t};
    if (!dragging) {
        run(command);
        return;
    }
    // One name for the whole drag, position and scale together, so the inverse kept is the
    // transform from before the press. Closed by endGesture().
    const std::string gesture = std::format("node.frame:{}", n->id.to_string());
    const auto applied = session_->run(command, gesture);
    if (!applied)
        emit notice(qstr(applied.error()));
}

bool Document::prepare_transform(const ldoc::Scene*& scene, const ldoc::Node*& node) {
    scene = current_scene();
    node = current_node();
    if (!scene || !node)
        return false;
    if (node->locked) {
        emit notice(QStringLiteral("That source is locked."));
        return false;
    }
    return true;
}

void Document::setDrawnRect(double x, double y, double width, double height, bool dragging) {
    const ldoc::Scene* scene = current_scene();
    const ldoc::Node* node = current_node();
    const ldoc::Canvas* canvas = current_canvas();
    if (!scene || !node || !canvas || node->locked)
        return;
    if (!std::isfinite(x) || !std::isfinite(y) || !(width > 0.0) || !(height > 0.0))
        return;
    bool invertible = false;
    ldoc::Vec2 space{static_cast<double>(canvas->width), static_cast<double>(canvas->height)};
    const auto inverse =
        parent_space(*scene, node->id, *canvas, &space).inverted(&invertible);
    if (!invertible) return;
    const auto local = inverse.mapRect(QRectF(x, y, width, height));
    x = local.x(); y = local.y(); width = local.width(); height = local.height();
    double natural_w = 0.0;
    double natural_h = 0.0;
    const bool have = natural_size(session_->project(), *canvas, *node, natural_w, natural_h);
    // Solves back into the stored unit: `solved.x`/`y` are fractions of `space` (ADR-0070).
    const auto solved = lcomp::solve_drawn_rect(*node, space.x, space.y, natural_w, natural_h,
                                                have, x, y, width, height);
    if (!solved)
        return;
    ldoc::Transform t = node->transform;
    t.position = ldoc::Vec2{solved->x, solved->y};
    t.scale = ldoc::Vec2{solved->scale_x, solved->scale_y};

    // Resizing text re-rasterises it rather than magnifying a bitmap. Every other source has a
    // fixed number of pixels and scaling one is the only thing a handle can mean, but type has
    // no native size -- it has a size it was asked for -- so magnifying it is the one thing a
    // handle must not do. Folding the scale into the font size and leaving the scale at 1 makes
    // the soft result unreachable instead of merely avoidable, and it is what an operator
    // coming from OBS expects, where the texture is always re-rendered from the font size.
    //
    // Uniform only, from the larger of the two factors: a font has one size, so a handle drag
    // that stretched one axis has no type size to mean. The aspect it does not satisfy is left
    // to the box and the alignment, which is where a shape belongs.
    if (const auto* placed = std::get_if<ldoc::SourceData>(&node->data);
        placed && placed->source && !dragging) {
        if (const ldoc::Source* src = session_->project().source(*placed->source);
            src && src->type == "source.text") {
            const double factor = std::max(std::abs(t.scale.x), std::abs(t.scale.y));
            const auto current = number_setting(src->settings, "size").value_or(48.0);
            const double wanted = std::round(current * factor);
            // Clamped to what the worker will draw (it clamps to 1..1024 itself), and skipped
            // when the drag did not change the size enough to move the type by a whole pixel --
            // otherwise a nudge would rewrite the source for no visible gain.
            const double sized = std::clamp(wanted, 1.0, 1024.0);
            if (std::abs(sized - current) >= 1.0) {
                ldoc::Source resized = *src;
                resized.settings["size"] = static_cast<std::int64_t>(sized);
                // The sign is the flip and is kept; the magnitude has become the font size.
                t.scale = ldoc::Vec2{t.scale.x < 0.0 ? -1.0 : 1.0, t.scale.y < 0.0 ? -1.0 : 1.0};
                run(ldoc::SetSource{std::move(resized)});
                run(ldoc::SetNodeTransform{scene->id, node->id, t});
                return;
            }
        }
    }

    if (t == node->transform)
        return;
    const ldoc::SetNodeTransform command{scene->id, node->id, t};
    if (!dragging) {
        run(command);
        return;
    }
    const std::string gesture = std::format("node.frame:{}", node->id.to_string());
    const auto applied = session_->run(command, gesture);
    if (!applied)
        emit notice(qstr(applied.error()));
}

void Document::resetTransform() {
    const ldoc::Scene* scene = nullptr;
    const ldoc::Node* node = nullptr;
    if (!prepare_transform(scene, node))
        return;
    ldoc::Transform t = node->transform;
    t.position = {};
    t.rotation_deg = 0.0;
    t.scale = {1.0, 1.0};
    t.skew_deg = {};
    if (t == node->transform)
        return;
    run(ldoc::SetNodeTransform{scene->id, node->id, t});
}

void Document::rotateBy(double degrees) {
    const ldoc::Scene* scene = nullptr;
    const ldoc::Node* node = nullptr;
    if (!prepare_transform(scene, node) || !std::isfinite(degrees))
        return;
    ldoc::Transform t = node->transform;
    double turned = std::fmod(t.rotation_deg + degrees, 360.0);
    if (turned < 0.0)
        turned += 360.0;
    t.rotation_deg = turned;
    if (t == node->transform)
        return;
    run(ldoc::SetNodeTransform{scene->id, node->id, t});
}

void Document::flipHorizontal() {
    const ldoc::Scene* scene = nullptr;
    const ldoc::Node* node = nullptr;
    if (!prepare_transform(scene, node))
        return;
    ldoc::Transform t = node->transform;
    t.scale.x = t.scale.x == 0.0 ? -1.0 : -t.scale.x;
    if (t == node->transform)
        return;
    run(ldoc::SetNodeTransform{scene->id, node->id, t});
}

void Document::flipVertical() {
    const ldoc::Scene* scene = nullptr;
    const ldoc::Node* node = nullptr;
    if (!prepare_transform(scene, node))
        return;
    ldoc::Transform t = node->transform;
    t.scale.y = t.scale.y == 0.0 ? -1.0 : -t.scale.y;
    if (t == node->transform)
        return;
    run(ldoc::SetNodeTransform{scene->id, node->id, t});
}

void Document::fitToCanvas(bool stretch) {
    const ldoc::Scene* scene = nullptr;
    const ldoc::Node* node = nullptr;
    if (!prepare_transform(scene, node))
        return;
    const ldoc::Canvas* canvas = current_canvas();
    if (!canvas || canvas->width <= 0 || canvas->height <= 0)
        return;
    const QVariantMap rect = placed_rect(*scene, *canvas, *node);
    const double w = rect.value(QStringLiteral("width")).toDouble();
    const double h = rect.value(QStringLiteral("height")).toDouble();
    if (!(w > 0.0) || !(h > 0.0))
        return;
    const double cw = static_cast<double>(canvas->width);
    const double ch = static_cast<double>(canvas->height);
    if (stretch) {
        setDrawnRect(0.0, 0.0, cw, ch, false);
        return;
    }
    const double s = std::min(cw / w, ch / h);
    const double nw = w * s;
    const double nh = h * s;
    setDrawnRect((cw - nw) / 2.0, (ch - nh) / 2.0, nw, nh, false);
}

void Document::centerOnCanvas(bool horizontal, bool vertical) {
    const ldoc::Scene* scene = nullptr;
    const ldoc::Node* node = nullptr;
    if (!prepare_transform(scene, node))
        return;
    const ldoc::Canvas* canvas = current_canvas();
    if (!canvas || canvas->width <= 0 || canvas->height <= 0)
        return;
    const QVariantMap rect = placed_rect(*scene, *canvas, *node);
    const double w = rect.value(QStringLiteral("width")).toDouble();
    const double h = rect.value(QStringLiteral("height")).toDouble();
    if (!(w > 0.0) || !(h > 0.0))
        return;
    double nx = rect.value(QStringLiteral("x")).toDouble();
    double ny = rect.value(QStringLiteral("y")).toDouble();
    if (horizontal)
        nx = (static_cast<double>(canvas->width) - w) / 2.0;
    if (vertical)
        ny = (static_cast<double>(canvas->height) - h) / 2.0;
    setDrawnRect(nx, ny, w, h, false);
}

void Document::copyTransform() {
    const ldoc::Node* node = current_node();
    if (!node) {
        emit notice(QStringLiteral("Select a source to copy the transform from."));
        return;
    }
    copied_transform_ = node->transform;
    emit notice(QStringLiteral("Copied the transform."));
}

void Document::pasteTransform() {
    if (!copied_transform_) {
        emit notice(QStringLiteral("There is no transform to paste."));
        return;
    }
    const ldoc::Scene* scene = nullptr;
    const ldoc::Node* node = nullptr;
    if (!prepare_transform(scene, node))
        return;
    if (node->transform == *copied_transform_)
        return;
    run(ldoc::SetNodeTransform{scene->id, node->id, *copied_transform_});
}

bool Document::hasCopiedTransform() const { return copied_transform_.has_value(); }

void Document::moveSelectedToEnd(bool front) {
    const ldoc::Scene* scene = current_scene();
    const QString id = selectedNode();
    const auto parsed = parse_id(id);
    if (!scene || !parsed)
        return;
    const std::function<bool(const std::vector<ldoc::Node>&)> search =
        [&](const std::vector<ldoc::Node>& nodes) -> bool {
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            if (nodes[i].id == *parsed) {
                const int delta = front ? -static_cast<int>(i)
                                        : static_cast<int>(nodes.size() - 1 - i);
                moveNode(id, delta);
                return true;
            }
            if (const auto* kids = nodes[i].children()) {
                if (search(*kids))
                    return true;
            }
        }
        return false;
    };
    search(scene->roots);
}

void Document::requestRename() {
    if (selected_node_.isEmpty())
        return;
    emit renameRequested(selected_node_);
}

void Document::setNodeScale(double x, double y) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    if (!s || !n)
        return;
    ldoc::Transform t = n->transform;
    t.scale = ldoc::Vec2{x, y};
    run(ldoc::SetNodeTransform{s->id, n->id, t});
}

void Document::setNodeRotation(double degrees) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    if (!s || !n)
        return;
    ldoc::Transform t = n->transform;
    t.rotation_deg = degrees;
    run(ldoc::SetNodeTransform{s->id, n->id, t});
}

void Document::setNodeOpacity(double opacity) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    if (!s || !n)
        return;
    ldoc::Blend b = n->blend;
    b.opacity = std::clamp(opacity, 0.0, 1.0);
    run(ldoc::SetNodeBlend{s->id, n->id, b});
}

QStringList Document::fitModes() const {
    QStringList out;
    for (int i = 0; i < 6; ++i) {
        const auto name = ldoc::to_string(static_cast<ldoc::FitMode>(i));
        out << QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
    }
    return out;
}

void Document::setNodeFit(const QString& fit) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    const auto parsed = ldoc::fit_mode_from_string(to_std(fit));
    if (!s || !n || !parsed)
        return;
    ldoc::Layout l = n->layout;
    l.fit = *parsed;
    run(ldoc::SetNodeLayout{s->id, n->id, l});
}

void Document::setNodeBoxSize(double w, double h) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    if (!s || !n)
        return;
    const ldoc::Vec2 space = current_node_space();
    ldoc::Layout l = n->layout;
    l.size = ldoc::Vec2{std::max(0.0, w) / space.x, std::max(0.0, h) / space.y};
    run(ldoc::SetNodeLayout{s->id, n->id, l});
}

void Document::setNodeCrop(double left, double top, double right, double bottom) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    if (!s || !n)
        return;
    ldoc::Layout l = n->layout;
    l.crop = ldoc::CropRect{std::max(0.0, left), std::max(0.0, top), std::max(0.0, right),
                            std::max(0.0, bottom)};
    run(ldoc::SetNodeLayout{s->id, n->id, l});
}

void Document::setNodeAlignment(double x, double y) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    if (!s || !n)
        return;
    ldoc::Layout l = n->layout;
    l.alignment = ldoc::Vec2{std::clamp(x, 0.0, 1.0), std::clamp(y, 0.0, 1.0)};
    run(ldoc::SetNodeLayout{s->id, n->id, l});
}

void Document::setNodeAnchor(double x, double y) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    const ldoc::Canvas* c = current_canvas();
    if (!s || !n || !c)
        return;
    const ldoc::Vec2 wanted{std::clamp(x, 0.0, 1.0), std::clamp(y, 0.0, 1.0)};
    if (wanted == n->layout.anchor)
        return;
    // Moving the anchor must not move the content. The position says where the anchor point
    // sits, so changing which point that is would slide the node by the difference -- not what
    // an operator picking "centre" is asking for. The position is corrected by the same offset
    // in the same command, so the node stays exactly where it is and only what it is measured
    // from changes. Both are one SetNodeLayout plus one SetNodeTransform, so one undo puts both
    // back.
    const ldoc::Vec2 space = current_node_space();
    double natural_w = 0.0;
    double natural_h = 0.0;
    const bool have = natural_size(session_->project(), *c, *n, natural_w, natural_h);
    lcomp::GapReason why = lcomp::GapReason::NoSize;
    const auto frame = lcomp::drawn_frame(*n, space.x, space.y, natural_w, natural_h, have, why);
    ldoc::Layout l = n->layout;
    l.anchor = wanted;
    // Without a drawn rectangle there is no offset to compensate -- an unplaceable node has no
    // size yet -- so the anchor is still recorded and the position left alone.
    if (frame && frame->width > 0.0 && frame->height > 0.0 && space.x > 0.0 && space.y > 0.0) {
        ldoc::Transform t = n->transform;
        t.position.x += (wanted.x - n->layout.anchor.x) * frame->width / space.x;
        t.position.y += (wanted.y - n->layout.anchor.y) * frame->height / space.y;
        run(ldoc::SetNodeTransform{s->id, n->id, t});
    }
    run(ldoc::SetNodeLayout{s->id, n->id, l});
}

/// The anchor for every node drawing this source, as one undo step.
///
/// The source settings page says "Used in N places. Changing it changes all of them" at the top,
/// and this honours that rather than making one row on the page an exception. Properties stays
/// the place to anchor a single node differently from its siblings.
///
/// Each node is compensated against its own drawn rectangle, because two nodes using one source
/// can be at different scales, so the offset that keeps a node still is not the same for both.
void Document::setSourceAnchor(const QString& sourceId, double x, double y) {
    const auto id = ldoc::Id::parse(to_std(sourceId));
    if (!id || !session_)
        return;
    const ldoc::Vec2 wanted{std::clamp(x, 0.0, 1.0), std::clamp(y, 0.0, 1.0)};
    const ldoc::Project& p = session_->project();
    std::vector<ldoc::Command> steps;
    for (const ldoc::Scene& scene : p.scenes) {
        const ldoc::Canvas* canvas = nullptr;
        for (const ldoc::Canvas& c : p.canvases)
            if (c.id == scene.canvas)
                canvas = &c;
        if (!canvas)
            continue;
        const ldoc::Vec2 space{static_cast<double>(canvas->width),
                               static_cast<double>(canvas->height)};
        ldoc::visit(scene.roots, [&](const ldoc::Node& node) {
            const auto* placed = std::get_if<ldoc::SourceData>(&node.data);
            if (!placed || !placed->source || *placed->source != *id)
                return;
            if (node.layout.anchor == wanted)
                return;
            double natural_w = 0.0;
            double natural_h = 0.0;
            const bool have = natural_size(p, *canvas, node, natural_w, natural_h);
            lcomp::GapReason why = lcomp::GapReason::NoSize;
            const auto frame =
                lcomp::drawn_frame(node, space.x, space.y, natural_w, natural_h, have, why);
            if (frame && frame->width > 0.0 && frame->height > 0.0) {
                ldoc::Transform t = node.transform;
                t.position.x += (wanted.x - node.layout.anchor.x) * frame->width / space.x;
                t.position.y += (wanted.y - node.layout.anchor.y) * frame->height / space.y;
                steps.push_back(ldoc::SetNodeTransform{scene.id, node.id, t});
            }
            ldoc::Layout l = node.layout;
            l.anchor = wanted;
            steps.push_back(ldoc::SetNodeLayout{scene.id, node.id, l});
        });
    }
    if (steps.empty())
        return;
    run(ldoc::make_batch(std::move(steps), "Anchor text"));
}

void Document::setNodeBlendMode(const QString& mode) {
    const ldoc::Scene* s = current_scene();
    const ldoc::Node* n = current_node();
    const auto parsed = ldoc::blend_mode_from_string(to_std(mode));
    if (!s || !n || !parsed)
        return;
    ldoc::Blend b = n->blend;
    b.mode = *parsed;
    run(ldoc::SetNodeBlend{s->id, n->id, b});
}

// ---- history and persistence -------------------------------------------------------------------

const ldoc::Project& Document::projectForBindings() const { return session_->project(); }

void Document::runCommand(const ldoc::Command& command) { run(command); }

void Document::undo() {
    if (const auto r = session_->undo(); !r)
        emit notice(qstr(r.error()));
}

void Document::redo() {
    if (const auto r = session_->redo(); !r)
        emit notice(qstr(r.error()));
}

void Document::save() {
    emit saving();
    if (live_) {
        save_when_idle_ = true;
        emit notice(QStringLiteral("Will save when recording and streaming stop."));
        return;
    }
    if (session_->path().empty()) {
        saveCurrentCollection();
        return;
    }
    if (const auto r = session_->save(); !r)
        emit notice(QStringLiteral("Could not save: %1").arg(qstr(r.error())));
    else
        rememberCollection();
}

void Document::saveInBackground() {
    emit saving();
    if (session_->path().empty())
        return;
    QPointer<Document> self(this);
    session_->save_async(
        [self](std::function<void()> completion) {
            if (self)
                QMetaObject::invokeMethod(self, std::move(completion), Qt::QueuedConnection);
        },
        [self](std::expected<void, std::string> result) {
            if (!self) return;
            if (!result)
                emit self->notice(QStringLiteral("Could not save: %1").arg(qstr(result.error())));
            else
                self->rememberCollection();
        });
}

void Document::setLive(bool live) {
    if (live_ == live)
        return;
    live_ = live;
    if (live_) {
        autosave_.stop();
        return;
    }
    if (session_->dirty() || save_when_idle_) {
        save_when_idle_ = false;
        saveInBackground();
    }
}

void Document::flushSaves() {
    session_->wait_for_save();
}

} // namespace munkicast::ui

std::expected<std::string, std::string> munkicast::ui::Document::remoteCommand(
    const ldoc::Command& command) {
    return session_->run(command);
}
