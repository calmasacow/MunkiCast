// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QVariantList>
#include <QVariantMap>

#include <ldoc/document.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <vector>

namespace munkicast::ui {

/// The show's graphics, as an operator plays them.
///
/// Two kinds of change, kept apart. The *values* of a graphic's fields belong to the show: they
/// are stored on its source, saved with the project, and Update is one undo step like any other
/// edit. *Playing* one is not an edit. It leaves the project as it was, so undo can never put a
/// graphic back on air, and nothing is playing when a project is opened.
class OnAir : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    /// One row per graphic source: id, name, graphicId, onAir, pending, fields.
    Q_PROPERTY(QVariantList graphics READ graphics NOTIFY changed)

public:
    static OnAir* create(QQmlEngine* engine, QJSEngine*);
    /// The one the shell made, or null in a process without one.
    [[nodiscard]] static OnAir* instance();
    ~OnAir() override;

    [[nodiscard]] QVariantList graphics() const;

    /// What the operator has typed for a field, not yet on air.
    Q_INVOKABLE void setField(const QString& sourceId, const QString& key, const QString& value);
    /// Send what has been typed to the graphic, playing or not.
    Q_INVOKABLE void update(const QString& sourceId);
    /// Update, then play from the start.
    Q_INVOKABLE void play(const QString& sourceId);
    Q_INVOKABLE void stop(const QString& sourceId);
    Q_INVOKABLE void toggle(const QString& sourceId);
    /// Off air now, without the way out.
    Q_INVOKABLE void clearAll();
    /// Put a graphic of this project into the current scene.
    Q_INVOKABLE void addToScene(const QString& graphicId);

    /// Fill in what the renderer needs to know about each graphic source: the page it plays and
    /// what has been asked of it. On the copy that goes to the renderer, never in the project.
    void decorate(std::vector<ldoc::Source>& sources) const;

signals:
    void changed();
    /// Something the renderer has to be told, that is not a change to the document.
    void commanded();
    void notice(const QString& text);

private:
    explicit OnAir(QObject* parent = nullptr);

    struct Command {
        std::string name;
        std::int64_t serial = 0;
    };

    [[nodiscard]] const ldoc::Source* source(const QString& id) const;
    void command(const QString& sourceId, const std::string& name);
    /// The graphic a source plays, as last saved.
    [[nodiscard]] const ldoc::Graphic* saved(const ldoc::Id& id) const;

    class Document* document_ = nullptr;
    std::map<std::string, Command> commands_;
    std::map<QString, QVariantMap> typed_;
    std::int64_t serial_ = 0;
    ldoc::Id project_;

    struct Saved {
        std::filesystem::file_time_type at;
        ldoc::Graphic graphic;
    };
    mutable std::map<ldoc::Id, Saved> saved_;
};

} // namespace munkicast::ui
