// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QVariant>
#include <QVariantList>
#include <QStringList>
#include <QVariantMap>

#include "graphicpages.hpp"

#include <ldoc/workbench.hpp>

#include <filesystem>
#include <initializer_list>
#include <utility>
#include <vector>

namespace munkicast::ui {

/// The Graphics workspace: authoring the animated overlays a show plays back.
///
/// Its undo stack is its own, on the same terms as `Edit`. A keyframe moved here cannot be
/// undone from the Live tab, and a scene change on Live cannot be undone from here.
///
/// A graphic is authored as a `.manim` document and *played back* as HTML5: `exportHtml` writes
/// a self-contained page that a browser source plays, with the layers bound to fields the show
/// fills in at run time. Authoring in a document rather than in hand-written HTML is what makes
/// the timeline, the undo and the data bindings possible; shipping HTML is what makes the result
/// playable by anything, including playout systems that are not this one.
class Graphics : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(QVariantMap graphic READ graphic NOTIFY changed)
    Q_PROPERTY(bool hasGraphic READ hasGraphic NOTIFY changed)
    Q_PROPERTY(QVariantList graphics READ graphics NOTIFY listChanged)
    Q_PROPERTY(QString selectedLayer READ selectedLayer NOTIFY selectionChanged)
    /// Every selected layer, back to front. `selectedLayer` is the one of them picked last: it is
    /// what the properties show and what leads a drag.
    Q_PROPERTY(QStringList selectedLayers READ selectedLayers NOTIFY selectionChanged)
    Q_PROPERTY(QVariantMap selectedLayerDetails READ selectedLayerDetails NOTIFY selectionChanged)
    /// Every layer as it stands at the playhead: the values the stage draws.
    Q_PROPERTY(QVariantList frame READ frame NOTIFY frameChanged)
    /// Apart from `graphic`, so that playing and scrubbing move one number and not the document.
    Q_PROPERTY(int playhead READ playhead NOTIFY playheadChanged)
    /// The page the stage loads once, and the call that brings it up to date. The stage is the
    /// exported page held at the playhead, so it cannot show anything playout would not.
    Q_PROPERTY(QString stagePage READ stagePage CONSTANT)
    Q_PROPERTY(QString stageScript READ stageScript NOTIFY stageChanged)
    /// The fonts, apart from the document: they are far bigger, and a drag resends the document.
    Q_PROPERTY(QString stageFonts READ stageFonts NOTIFY fontsChanged)
    /// The stage is playing the graphic for real, script and all, instead of holding a frame.
    Q_PROPERTY(bool rehearsing READ rehearsing NOTIFY rehearsingChanged)
    /// What the script and the page have complained about since it was last loaded.
    Q_PROPERTY(QStringList problems READ problems NOTIFY problemsChanged)
    Q_PROPERTY(QVariantList fields READ fields NOTIFY fieldsChanged)
    Q_PROPERTY(QString script READ script NOTIFY scriptChanged)
    Q_PROPERTY(QStringList fontFamilies READ fontFamilies NOTIFY fontsChanged)
    Q_PROPERTY(QVariantList templates READ templates NOTIFY templatesChanged)
    Q_PROPERTY(QStringList dataFields READ dataFields NOTIFY fieldsChanged)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY historyChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY historyChanged)
    Q_PROPERTY(bool dirty READ dirty NOTIFY historyChanged)

public:
    static Graphics* create(QQmlEngine* engine, QJSEngine*);



    [[nodiscard]] QVariantMap graphic() const;
    [[nodiscard]] bool hasGraphic() const { return !open_.is_nil(); }
    [[nodiscard]] QVariantList graphics() const;
    [[nodiscard]] QString selectedLayer() const;
    [[nodiscard]] QStringList selectedLayers() const;
    [[nodiscard]] QVariantMap selectedLayerDetails() const;
    [[nodiscard]] QVariantList frame() const;
    [[nodiscard]] QString stagePage() const;
    [[nodiscard]] QString stageScript() const;
    [[nodiscard]] QStringList dataFields() const;
    [[nodiscard]] bool canUndo() const;
    [[nodiscard]] bool canRedo() const;
    [[nodiscard]] bool dirty() const;

    [[nodiscard]] int playhead() const;
    [[nodiscard]] QString stageFonts() const;
    [[nodiscard]] bool rehearsing() const { return rehearsing_; }
    [[nodiscard]] QStringList problems() const { return problems_; }
    [[nodiscard]] QVariantList fields() const;
    [[nodiscard]] QString script() const;
    [[nodiscard]] QStringList fontFamilies() const;
    [[nodiscard]] QVariantList templates() const;

    /// Where templates the operator saves are kept. Set before the engine makes the singleton.
    static void configure(std::filesystem::path templates);

    Q_INVOKABLE QString createGraphic(const QString& name);
    Q_INVOKABLE void renameGraphic(const QString& name);
    Q_INVOKABLE QString duplicateGraphic();
    /// Take the open graphic out of the project. Its file stays, so undo can bring it back.
    Q_INVOKABLE void removeGraphic();
    Q_INVOKABLE void setFormat(int width, int height, double fps, int duration);

    Q_INVOKABLE QString createFromTemplate(const QString& id);
    Q_INVOKABLE void saveAsTemplate();
    Q_INVOKABLE void removeTemplate(const QString& id);
    /// "html", "casparcg", "spx" or "ograf", into the project's Exports folder. Returns the
    /// file to open there.
    Q_INVOKABLE QString exportAs(const QString& format);
    Q_INVOKABLE void openGraphic(const QString& id);
    Q_INVOKABLE void save();
    /// Every open graphic with unsaved work.
    Q_INVOKABLE void saveAll();
    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    Q_INVOKABLE void endGesture();

    Q_INVOKABLE void setPlayhead(int frame);
    Q_INVOKABLE void addLayer(const QString& kind);
    Q_INVOKABLE void addImage(const QString& path);
    /// Play another graphic of this project inside the open one.
    Q_INVOKABLE void addComposition(const QString& graphicId);
    /// The graphics that can: every other one that does not already play this one.
    Q_INVOKABLE [[nodiscard]] QVariantList compositionChoices() const;
    Q_INVOKABLE void duplicateSelectedLayer();
    /// Up the list is towards the back, as the layers are drawn.
    Q_INVOKABLE void reorderLayer(const QString& id, int index);
    Q_INVOKABLE void removeSelectedLayer();
    /// This layer and no other. An empty id for none.
    Q_INVOKABLE void selectLayer(const QString& id);
    /// These and no others. The last one leads.
    Q_INVOKABLE void selectLayers(const QStringList& ids);
    /// Add a layer to the selection, or take it out if it is in it.
    Q_INVOKABLE void toggleLayer(const QString& id);
    /// Make a layer that is already selected the leading one.
    Q_INVOKABLE void leadWith(const QString& id);
    /// Move the leading layer to this place on the stage, and the rest of the selection as far.
    /// One undo step per drag.
    Q_INVOKABLE void moveSelectedLayer(double x, double y);
    /// Resize it, with the position the dragged corner leaves it at. One undo step per drag.
    Q_INVOKABLE void resizeSelectedLayer(double x, double y, double width, double height);
    /// Line the selected layers up with each other, or a layer selected by itself with the graphic:
    /// -1 for the left or top, 0 for the middle, 1 for the right or bottom. A turned layer goes
    /// by what is seen of it, and a locked one stays where it is.
    Q_INVOKABLE void alignSelectedLayers(bool across, int side);
    /// Set one channel of the selected layer at the playhead, as a drag on the stage does.
    Q_INVOKABLE void setChannelValue(const QString& channel, double value);
    /// Set a property of the selected layer: "name", "text", "dataField", "color", "fontSize",
    /// "visible", "locked", "source", "mask", or anything `look` has.
    Q_INVOKABLE void setLayerProperty(const QString& key, const QVariant& value);
    /// Put a keyframe on one of the selected layer's channels at the playhead, holding its
    /// current value. Removing one is the same call with `on` false.
    Q_INVOKABLE void setKeyframe(const QString& channel, bool on);
    /// Whether that channel has a keyframe exactly at the playhead, for the diamond's state.
    Q_INVOKABLE [[nodiscard]] bool hasKeyframe(const QString& channel) const;

    // Keyframes by where they are. An empty channel means every channel with a key there, which
    // is what the timeline's one lane per layer shows.
    Q_INVOKABLE bool moveKeyframe(const QString& layer, const QString& channel, int from, int to);
    Q_INVOKABLE void removeKeyframe(const QString& layer, const QString& channel, int at);
    Q_INVOKABLE void setKeyframeEase(const QString& layer, const QString& channel, int at,
                                     const QString& ease);
    /// When a layer is on screen. `out` below zero is the end of the graphic. With `withKeys`
    /// its keyframes move as far as `in` does, which is what dragging the whole bar means.
    Q_INVOKABLE void setLayerSpan(const QString& layer, int in, int out, bool withKeys);
    /// Below zero for none.
    Q_INVOKABLE void setPlayout(int stop, int loop);

    /// Replace the declared fields: key, label, type, value, options.
    Q_INVOKABLE void setFields(const QVariantList& fields);
    Q_INVOKABLE void setScript(const QString& script);
    /// Carry a font file with this graphic. Returns the family it holds.
    Q_INVOKABLE QString addFont(const QString& path);

    Q_INVOKABLE void rehearse(bool on);
    /// "play", "stop" or "update", on the stage only.
    Q_INVOKABLE void rehearsalCommand(const QString& command);
    /// A value to rehearse with. Not part of the graphic.
    Q_INVOKABLE void setTestValue(const QString& key, const QString& value);
    Q_INVOKABLE void reportProblems(const QStringList& problems);

    /// `exportAs("html")`: one self-contained page that plays by itself.
    Q_INVOKABLE QString exportHtml();

    void setProject(const std::filesystem::path& dir);
    [[nodiscard]] ldoc::Workbench& workbench() { return bench_; }

signals:
    void changed();
    void frameChanged();
    void stageChanged();
    void fontsChanged();
    void scriptChanged();
    void historyChanged();
    void playheadChanged();
    void rehearsingChanged();
    void problemsChanged();
    void fieldsChanged();
    void templatesChanged();
    /// Script for the stage to run now.
    void stageCommand(const QString& script);
    /// A graphic's page was written: whoever plays it has a new version to pick up.
    void published();
    void listChanged();
    void selectionChanged();
    void notice(const QString& text);

private:
    /// Private so that `create` is the only way in.
    ///
    /// A QML singleton with a public default constructor gets default-constructed, and the
    /// `create` overload -- which is where it is wired to `Document` -- is never called. That
    /// fails quietly: the workspace comes up with no project and refuses every edit, saying
    /// only "open a project first" about one that is already open.
    explicit Graphics(QObject* parent = nullptr);

    [[nodiscard]] ldoc::GraphicHistory* history();
    [[nodiscard]] const ldoc::GraphicHistory* history() const;
    bool run(const ldoc::GraphicCommand& command, const QString& gesture = {},
             bool transform_only = false);
    void invalidateCaches();
    void emitAllChanged();
    void edit_channels(const ldoc::Layer& layer, const QString& channel,
                       const std::function<bool(ldoc::Channel&)>& edit,
                       const QString& description, const QString& gesture = {});
    void insert_layer(ldoc::Layer layer);
    /// A graphic of this project, as it is being edited if it is open and as saved if not.
    [[nodiscard]] std::optional<ldoc::Graphic> find(const ldoc::Id& id) const;
    [[nodiscard]] GraphicBundle bundle(const ldoc::Graphic& root) const;
    bool write(ldoc::GraphicHistory& h);
    /// Bring the on-air page of every graphic up to date, writing only those that differ.
    /// When `only` is non-nil, only that graphic and any graphic nesting it are checked.
    void write_pages(const ldoc::Id& only = {});
    /// Make a graphic, with everything it plays, part of the project and open it.
    QString adopt(GraphicBundle bundle);
    [[nodiscard]] QString values_json() const;
    /// The selected layer, or nothing. Every editing call starts here.
    [[nodiscard]] const ldoc::Layer* selected() const;
    /// All of them, in the order they are drawn. Never one that is no longer there.
    [[nodiscard]] std::vector<const ldoc::Layer*> all_selected() const;
    /// Give the selected layer these values at the playhead, as part of `gesture`.
    void setAtPlayhead(std::initializer_list<std::pair<ldoc::ChannelId, double>> values,
                       const QString& description, const QString& gesture);

    class Document* document_ = nullptr;
    ldoc::Workbench bench_;
    ldoc::Id open_;
    ldoc::Id selected_layer_;
    /// What is selected besides it.
    std::vector<ldoc::Id> also_selected_;
    bool rehearsing_ = false;
    QStringList problems_;
    QVariantMap test_values_;
    std::filesystem::path dir_;
    mutable QVariantMap graphic_cache_;
    mutable bool graphic_stale_ = true;
    mutable QVariantList frame_cache_;
    mutable bool frame_stale_ = true;
    mutable QString stage_script_cache_;
    mutable bool stage_script_stale_ = true;
    mutable QStringList font_families_cache_;
    mutable bool font_families_stale_ = true;
};

} // namespace munkicast::ui
