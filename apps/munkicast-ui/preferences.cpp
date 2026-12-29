// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "preferences.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QVariantMap>
#include <QStandardPaths>

#include <algorithm>

namespace munkicast::ui {
namespace {
QString g_path;
int g_gpu_budget_mib = 0;
/// Empty means "the default", which is resolved on read rather than stored. Storing the
/// resolved default would freeze a path that XDG is allowed to move.
QString g_cache_dir;
bool g_caching_enabled = false;
bool g_show_output_missed_frames = false;
bool g_snap_graphics = true;
double g_graphics_tools_split = 0.55;
QVariantMap g_edit_page;
QStringList g_hidden_problems;

QString default_cache_dir() {
    const auto base = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    return base.isEmpty() ? QString{} : base + QStringLiteral("/munkicast/cache");
}

/// Absolute, not absurd, and no embedded null -- the same three questions the source settings
/// ask of a path. Not checked for existence: the directory is created when a build runs, and
/// refusing a path because it is not there yet would refuse a fresh external disk.
bool valid_cache_dir(const QString& path) {
    return path.isEmpty() ||
           (QDir::isAbsolutePath(path) && path.size() <= 4096 && !path.contains(QChar::Null));
}

void export_budget() {
    if (g_gpu_budget_mib > 0)
        qputenv("MUNKICAST_GPU_BUDGET_MIB", QByteArray::number(g_gpu_budget_mib));
    else
        qunsetenv("MUNKICAST_GPU_BUDGET_MIB");
}

bool valid_budget(int mib) { return mib == 0 || (mib >= 256 && mib <= 65536); }

/// One writer for the whole file, so adding a key cannot drop the others -- which is what a
/// second `setX` writing only its own key would have done.
bool save() {
    if (g_path.isEmpty() || !QDir().mkpath(QFileInfo(g_path).absolutePath()))
        return false;
    QSaveFile file(g_path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.write(QJsonDocument(QJsonObject{{"version", 1},
                                         {"gpuBudgetMib", g_gpu_budget_mib},
                                         {"cacheDir", g_cache_dir},
                                         {"cachingEnabled", g_caching_enabled},
                                         {"showOutputMissedFrames", g_show_output_missed_frames},
                                         {"snapGraphics", g_snap_graphics},
                                         {"graphicsToolsSplit", g_graphics_tools_split},
                                         {"editPage", QJsonObject::fromVariantMap(g_edit_page)},
                                         {"hiddenProblems",
                                          QJsonArray::fromStringList(g_hidden_problems)}})
                   .toJson());
    return file.commit();
}
} // namespace

void Preferences::configure(std::filesystem::path path) {
    g_path = QString::fromStdString(path.string());
    g_show_output_missed_frames = false;
    g_snap_graphics = true;
    g_graphics_tools_split = 0.55;
    g_edit_page.clear();
    g_hidden_problems.clear();
    QFile file(g_path);
    if (file.open(QIODevice::ReadOnly) && file.size() <= 64 * 1024) {
        const auto json = QJsonDocument::fromJson(file.readAll()).object();
        const int mib = json.value("gpuBudgetMib").toInt(0);
        g_gpu_budget_mib = valid_budget(mib) ? mib : 0;
        const auto dir = json.value("cacheDir").toString();
        g_cache_dir = valid_cache_dir(dir) ? dir : QString{};
        g_caching_enabled = json.value("cachingEnabled").toBool(false);
        g_show_output_missed_frames = json.value("showOutputMissedFrames").toBool(false);
        g_snap_graphics = json.value("snapGraphics").toBool(true);
        g_graphics_tools_split =
            std::clamp(json.value("graphicsToolsSplit").toDouble(0.55), 0.0, 1.0);
        g_edit_page = json.value("editPage").toObject().toVariantMap();
        for (const auto& key : json.value("hiddenProblems").toArray())
            g_hidden_problems << key.toString();
    }
    export_budget();
}

Preferences* Preferences::create(QQmlEngine*, QJSEngine*) { return new Preferences(nullptr); }

int Preferences::gpuBudgetMib() const { return g_gpu_budget_mib; }

QString cache_dir() { return g_cache_dir.isEmpty() ? default_cache_dir() : g_cache_dir; }

bool caching_enabled() { return g_caching_enabled; }

bool problem_hidden(const QString& key) { return g_hidden_problems.contains(key); }

bool set_problems_hidden(const QStringList& keys, bool hidden) {
    const auto previous = g_hidden_problems;
    for (const QString& key : keys) {
        g_hidden_problems.removeAll(key);
        if (hidden)
            g_hidden_problems << key;
    }
    // ponytail: the oldest go first past 500, which keeps the file under the size it is read at.
    while (g_hidden_problems.size() > 500)
        g_hidden_problems.removeFirst();
    if (g_hidden_problems == previous || save())
        return true;
    g_hidden_problems = previous;
    return false;
}

QString Preferences::cacheDir() const { return cache_dir(); }

bool Preferences::cachingEnabled() const { return caching_enabled(); }

bool Preferences::setGpuBudgetMib(int mib) {
    if (!valid_budget(mib))
        return false;
    if (mib == g_gpu_budget_mib)
        return true;
    const int previous = g_gpu_budget_mib;
    g_gpu_budget_mib = mib;
    if (!save()) {
        g_gpu_budget_mib = previous;
        return false;
    }
    export_budget();
    emit changed();
    emit restartRenderer();
    return true;
}

bool Preferences::setCacheDir(const QString& path) {
    const auto trimmed = path.trimmed();
    if (!valid_cache_dir(trimmed))
        return false;
    if (trimmed == g_cache_dir)
        return true;
    const auto previous = g_cache_dir;
    g_cache_dir = trimmed;
    if (!save()) {
        g_cache_dir = previous;
        return false;
    }
    emit changed();
    return true;
}

bool Preferences::setCachingEnabled(bool on) {
    if (on == g_caching_enabled)
        return true;
    g_caching_enabled = on;
    if (!save()) {
        g_caching_enabled = !on;
        return false;
    }
    emit changed();
    return true;
}

bool Preferences::showOutputMissedFrames() const { return g_show_output_missed_frames; }

bool Preferences::setShowOutputMissedFrames(bool on) {
    if (on == g_show_output_missed_frames)
        return true;
    g_show_output_missed_frames = on;
    if (!save()) {
        g_show_output_missed_frames = !on;
        return false;
    }
    emit changed();
    return true;
}

bool Preferences::snapGraphics() const { return g_snap_graphics; }

bool Preferences::setSnapGraphics(bool on) {
    if (on == g_snap_graphics)
        return true;
    g_snap_graphics = on;
    if (!save()) {
        g_snap_graphics = !on;
        return false;
    }
    emit changed();
    return true;
}

QVariantMap Preferences::editPage() const { return g_edit_page; }

void Preferences::setEditPage(const QString& key, const QVariant& value) {
    if (g_edit_page.value(key) == value)
        return;
    g_edit_page[key] = value;
    save();
    emit changed();
}

double Preferences::graphicsToolsSplit() const { return g_graphics_tools_split; }

bool Preferences::setGraphicsToolsSplit(double share) {
    if (!(share >= 0.0 && share <= 1.0))
        return false;
    if (share == g_graphics_tools_split)
        return true;
    const double previous = g_graphics_tools_split;
    g_graphics_tools_split = share;
    if (!save()) {
        g_graphics_tools_split = previous;
        return false;
    }
    emit changed();
    return true;
}

} // namespace munkicast::ui
