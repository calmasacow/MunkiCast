// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "edit.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTimer>

#include <functional>

// QTest's own way into the shortcut map. A QKeyEvent sent to the window skips it, so every
// Shortcut would look dead to a check that only sent events.
Q_GUI_EXPORT void qt_handleKeyEvent(QWindow* window, QEvent::Type t, int k,
                                    Qt::KeyboardModifiers mods, const QString& text, bool autorep,
                                    ushort count);
Q_GUI_EXPORT bool qt_sendShortcutOverrideEvent(QObject* o, ulong timestamp, int k,
                                               Qt::KeyboardModifiers mods, const QString& text,
                                               bool autorep, ushort count);

namespace munkicast::ui {

inline constexpr Qt::KeyboardModifiers kNone = Qt::NoModifier;
inline constexpr Qt::KeyboardModifiers kCtrl = Qt::ControlModifier;
inline constexpr Qt::KeyboardModifiers kShift = Qt::ShiftModifier;
inline constexpr Qt::KeyboardModifiers kAlt = Qt::AltModifier;

/// A pair of hands: everything here goes in at the window, the way it would from a mouse and
/// a keyboard. The document is only ever read, to see what they did.
class Hands {
public:
    Hands(QQuickWindow& window, Edit& edit) : window_(window), edit_(edit) {}

    void wait(int ms = 25) const {
        QEventLoop loop;
        QTimer::singleShot(ms, &loop, &QEventLoop::quit);
        loop.exec();
    }
    bool until(const std::function<bool()>& ready, int ms = 4000) const {
        QElapsedTimer clock;
        clock.start();
        while (!ready() && clock.elapsed() < ms)
            wait(10);
        return ready();
    }

    [[nodiscard]] QList<QQuickItem*> all(const QString& name) const {
        QList<QQuickItem*> found;
        QList<QQuickItem*> stack{window_.contentItem()};
        while (!stack.isEmpty()) {
            QQuickItem* item = stack.takeLast();
            if (item->objectName() == name && item->isVisible())
                found.append(item);
            const auto inside = item->childItems();
            for (auto it = inside.rbegin(); it != inside.rend(); ++it)
                stack.append(*it);
        }
        return found;
    }
    [[nodiscard]] QQuickItem* one(const QString& name) const { return all(name).value(0); }

    void mouse(QEvent::Type type, const QPointF& at, Qt::MouseButton button,
               Qt::MouseButtons buttons, Qt::KeyboardModifiers mods = kNone) const {
        QMouseEvent event(type, at, at, button, buttons, mods);
        QCoreApplication::sendEvent(&window_, &event);
        QCoreApplication::processEvents();
    }
    void hover(const QPointF& at) const {
        mouse(QEvent::MouseMove, at, Qt::NoButton, Qt::NoButton);
    }
    void click(const QPointF& at, Qt::KeyboardModifiers mods = kNone,
               Qt::MouseButton button = Qt::LeftButton) const {
        hover(at);
        mouse(QEvent::MouseButtonPress, at, button, button, mods);
        mouse(QEvent::MouseButtonRelease, at, button, Qt::NoButton, mods);
        wait();
    }
    bool click(QQuickItem* item, Qt::KeyboardModifiers mods = kNone,
               Qt::MouseButton button = Qt::LeftButton) const {
        if (!item)
            return false;
        click(middle(item), mods, button);
        return true;
    }
    bool click(const QString& name) const { return click(one(name)); }
    void doubleClick(const QPointF& at) const {
        mouse(QEvent::MouseButtonPress, at, Qt::LeftButton, Qt::LeftButton);
        mouse(QEvent::MouseButtonRelease, at, Qt::LeftButton, Qt::NoButton);
        mouse(QEvent::MouseButtonPress, at, Qt::LeftButton, Qt::LeftButton);
        mouse(QEvent::MouseButtonDblClick, at, Qt::LeftButton, Qt::LeftButton);
        mouse(QEvent::MouseButtonRelease, at, Qt::LeftButton, Qt::NoButton);
        wait();
    }
    /// Press, walk there, and let go -- or press Escape instead of letting go.
    void drag(const QPointF& from, const QPointF& to, Qt::KeyboardModifiers mods = kNone,
              bool escape = false) const {
        hover(from);
        mouse(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton, mods);
        for (int i = 1; i <= 8; ++i) {
            mouse(QEvent::MouseMove, from + (to - from) * (i / 8.0), Qt::NoButton, Qt::LeftButton,
                  mods);
            wait(3);
        }
        if (escape)
            key(Qt::Key_Escape);
        mouse(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton, mods);
        wait();
    }

    void key(int k, Qt::KeyboardModifiers mods = kNone, const QString& text = {}) const {
        if (!qt_sendShortcutOverrideEvent(&window_, 0, k, mods, text, false, 1)) {
            QKeyEvent press(QEvent::KeyPress, k, mods, text);
            QCoreApplication::sendEvent(&window_, &press);
            QKeyEvent release(QEvent::KeyRelease, k, mods, text);
            QCoreApplication::sendEvent(&window_, &release);
        }
        wait();
    }
    /// Into whatever has the keyboard.
    void type(const QString& text) const {
        // Through the shortcuts first, as a keyboard is: a letter typed into a field must not
        // take up a tool.
        for (const QChar c : text)
            key(c.isLetterOrNumber() && c.unicode() < 128 ? c.toUpper().unicode() : 0,
                c.isUpper() ? kShift : kNone, QString(c));
        wait();
    }

    [[nodiscard]] static QPointF middle(const QQuickItem* item) {
        return item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
    }

    // ---- the timeline ----
    [[nodiscard]] QQuickItem* lanes() const { return one(QStringLiteral("timelineLanes")); }
    /// Somewhere on a clip: `along` and `down` are shares of it.
    [[nodiscard]] QPointF on(const ldoc::Id& clip, double along = 0.5, double down = 0.5) const {
        QRectF r;
        QMetaObject::invokeMethod(lanes(), "clipRect", Q_RETURN_ARG(QRectF, r),
                                  Q_ARG(QString, QString::fromStdString(clip.to_string())));
        return lanes()->mapToScene(QPointF(r.left() + r.width() * along, r.top() + r.height() * down));
    }
    [[nodiscard]] double scale() const { return lanes()->property("scale").toDouble(); }
    void toFrame(int frame) const {
        edit_.setPlayhead(frame);
        wait();
    }

private:
    QQuickWindow& window_;
    Edit& edit_;
};

} // namespace munkicast::ui
