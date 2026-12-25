#include "vimkeys.h"

#include <QGuiApplication>
#include <QInputMethodQueryEvent>
#include <QKeyEvent>
#include <QSettings>
#include <QWindow>

#ifdef FOLIO_QPA_KEYS
#include <qpa/qwindowsysteminterface.h>
#endif

// A g waiting for the second one of gg is let go of when the keys go
// somewhere else (another pane, a dialog).
VimKeys::VimKeys(QObject *parent) : QObject(parent) {
    connect(qGuiApp, &QGuiApplication::focusObjectChanged, this, [this] { m_g = false; });
}

void VimKeys::install(QObject *app) {
    if (QSettings().value("vimKeys", false).toBool())
        app->installEventFilter(new VimKeys(app));
}

// Whether the window's keys go into a text field.
static bool typing(QWindow *window) {
    QObject *focus = window->focusObject();
    if (!focus)
        return false;
    QInputMethodQueryEvent query(Qt::ImEnabled);
    QCoreApplication::sendEvent(focus, &query);
    return query.value(Qt::ImEnabled).toBool();
}

// As if `key` had been pressed or let go of: with Qt's private QPA header,
// Qt's shortcuts see it too (the preview steps and scrolls with them),
// before the window does.
static void send(QWindow *window, QEvent::Type type, int key, Qt::KeyboardModifiers modifiers,
                 bool autoRepeat, ushort count) {
#ifdef FOLIO_QPA_KEYS
    QWindowSystemInterface::handleKeyEvent<QWindowSystemInterface::SynchronousDelivery>(
        window, type, key, modifiers, QString(), autoRepeat, count);
#else
    QKeyEvent replacement(type, key, modifiers, QString(), autoRepeat, count);
    QCoreApplication::sendEvent(window, &replacement);
#endif
}

bool VimKeys::eventFilter(QObject *watched, QEvent *event) {
    switch (event->type()) {
    // So does a click, or a key that's a shortcut (Escape letting go of a
    // selection): Qt offers each key to the shortcuts before the window.
    case QEvent::MouseButtonPress:
        m_g = false;
        return false;
    case QEvent::ShortcutOverride:
        if (static_cast<QKeyEvent *>(event)->key() != Qt::Key_G)
            m_g = false;
        return false;
    case QEvent::KeyPress:
    case QEvent::KeyRelease:
        break;
    default:
        return false;
    }
    // Keys come to the window first; the items it passes them on to are
    // left alone.
    auto *window = qobject_cast<QWindow *>(watched);
    if (!window)
        return false;
    auto *key = static_cast<QKeyEvent *>(event);

    // A key is let go of as it was pressed: an arrow stays an arrow, though
    // focus or Shift changed in between, and a letter stays a letter.
    // Held down, it repeats as it was pressed.
    const auto held = m_down.constFind(key->key());
    if (event->type() == QEvent::KeyRelease || (key->isAutoRepeat() && held != m_down.constEnd())) {
        if (held == m_down.constEnd())
            return false;
        const Down down = *held;
        if (event->type() == QEvent::KeyRelease && !key->isAutoRepeat())
            m_down.erase(held);
        if (down.to)
            send(window, event->type(), down.to, down.modifiers, key->isAutoRepeat(), key->count());
        return true;
    }

    // Pressed anew: a release that went to another window is forgotten.
    m_down.remove(key->key());

    const Qt::KeyboardModifiers modifiers = key->modifiers() & ~Qt::KeypadModifier;
    const bool shift = modifiers == Qt::ShiftModifier;
    if ((modifiers != Qt::NoModifier && !shift) || typing(window)) {
        m_g = false;
        return false;
    }

    Down down{0, modifiers};
    switch (key->key()) {
    case Qt::Key_H: down.to = Qt::Key_Left; break;
    case Qt::Key_J: down.to = Qt::Key_Down; break;
    case Qt::Key_K: down.to = Qt::Key_Up; break;
    case Qt::Key_L: down.to = Qt::Key_Right; break;
    case Qt::Key_G:
        // G (by Shift or Caps Lock) is End itself, not Shift+End, which
        // would extend the selection.
        if (key->text() == QLatin1String("G")) {
            down = {Qt::Key_End, Qt::NoModifier};
            break;
        }
        // gg: the first g waits, the second goes to the top.
        m_g = !m_g;
        if (m_g) {
            m_down.insert(key->key(), down);
            return true;
        }
        down = {Qt::Key_Home, Qt::NoModifier};
        break;
    default:
        m_g = false;
        return false;
    }
    m_g = false;
    m_down.insert(key->key(), down);
    send(window, QEvent::KeyPress, down.to, down.modifiers, key->isAutoRepeat(), key->count());
    return true;
}
