// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QObject>
#include <QString>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>
#include <filesystem>

class QJSEngine;
class QQmlEngine;

namespace munkicast::ui {

/// The two cache preferences, readable without the singleton.
///
/// `AssetCache` needs them on its own thread and before QML has instantiated anything, and the
/// Preferences constructor is private because Qt owns the instance. These read the same stored
/// values the properties do -- there is one copy of each, not a mirror.
[[nodiscard]] QString cache_dir();
[[nodiscard]] bool caching_enabled();

/// One of the settings in `Preferences::values`, for code with no QML engine to ask.
[[nodiscard]] QVariant preference(const char* key);

/// The project problems the operator chose never to see again, by `Document`'s key for them.
[[nodiscard]] bool problem_hidden(const QString& key);
/// False when the preferences file cannot be written, and then nothing changed.
bool set_problems_hidden(const QStringList& keys, bool hidden);

/// Machine-wide settings from Edit > Preferences, kept in preferences.json beside the other
/// configuration. They belong to this computer, not to a collection.
class Preferences : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    /// GPU memory the compositor may use, in MiB. 0 means automatic: half the GPU memory the
    /// driver reports free at renderer start.
    Q_PROPERTY(int gpuBudgetMib READ gpuBudgetMib NOTIFY changed)

    /// Where prepared copies of show assets are kept. Empty means the default under
    /// $XDG_CACHE_HOME. See `assetcache.hpp` for why they exist at all.
    Q_PROPERTY(QString cacheDir READ cacheDir NOTIFY changed)
    /// Whether prepared copies are used. Off means every source reads the path in its settings.
    Q_PROPERTY(bool cachingEnabled READ cachingEnabled NOTIFY changed)
    Q_PROPERTY(bool showOutputMissedFrames READ showOutputMissedFrames NOTIFY changed)
    /// Whether a layer dragged on the graphics stage snaps into line with what is around it.
    Q_PROPERTY(bool snapGraphics READ snapGraphics NOTIFY changed)
    /// How much of the Graphics tools panel is above its divider, or left of it: 0 to 1.
    Q_PROPERTY(double graphicsToolsSplit READ graphicsToolsSplit NOTIFY changed)
    /// How the Edit page is set up: what its timeline draws and how tall.
    /// A map rather than a property each, because they are the page's to add to. A key that is
    /// not there is at its default, which the page knows and this does not.
    Q_PROPERTY(QVariantMap editPage READ editPage NOTIFY changed)
    /// The plain settings of the Preferences window, every one of them present: what was chosen,
    /// or its default. The table in preferences.cpp says which there are and what each may be.
    Q_PROPERTY(QVariantMap values READ values NOTIFY changed)

  public:
    /// Where preferences live. Call before the QML engine instantiates the singleton; this
    /// also exports them to the environment the render process inherits.
    static void configure(std::filesystem::path path);
    static Preferences* create(QQmlEngine*, QJSEngine*);

    [[nodiscard]] int gpuBudgetMib() const;
    /// The configured directory, or the default when none was configured. Always absolute.
    [[nodiscard]] QString cacheDir() const;
    [[nodiscard]] bool cachingEnabled() const;
    /// Saves, then restarts the render process so it takes effect. False when out of range
    /// (0, or 256 MiB to 65536 MiB) or the file cannot be written.
    Q_INVOKABLE bool setGpuBudgetMib(int mib);
    /// Saves. An empty path restores the default. False when the path is not absolute, is
    /// absurdly long, or the preferences file cannot be written. The renderer is *not*
    /// restarted: prepared paths travel inside the published document, so nothing the render
    /// process read at startup depends on this.
    Q_INVOKABLE bool setCacheDir(const QString& path);
    Q_INVOKABLE bool setCachingEnabled(bool on);
    [[nodiscard]] bool showOutputMissedFrames() const;
    Q_INVOKABLE bool setShowOutputMissedFrames(bool on);
    [[nodiscard]] bool snapGraphics() const;
    Q_INVOKABLE bool setSnapGraphics(bool on);
    [[nodiscard]] double graphicsToolsSplit() const;
    Q_INVOKABLE bool setGraphicsToolsSplit(double share);
    [[nodiscard]] QVariantMap editPage() const;
    Q_INVOKABLE void setEditPage(const QString& key, const QVariant& value);
    [[nodiscard]] QVariantMap values() const;
    /// Saves. False when there is no such setting, the value is not one it may have, or the
    /// preferences file cannot be written; nothing changed then.
    Q_INVOKABLE bool set(const QString& key, const QVariant& value);

  signals:
    void changed();
    /// Asks the preview to restart the render process.
    void restartRenderer();

  private:
    using QObject::QObject;
};

} // namespace munkicast::ui
