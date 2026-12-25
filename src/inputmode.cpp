#include "inputmode.h"

#include <QCoreApplication>
#include <QEvent>
#include <QGuiApplication>
#include <QJSEngine>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPointer>
#include <QQmlEngine>
#include <QWindow>
#include <cmath>

namespace {

bool isModifierKey(int key) {
    switch (key) {
    case Qt::Key_Shift:
    case Qt::Key_Control:
    case Qt::Key_Meta:
    case Qt::Key_Alt:
    case Qt::Key_AltGr:
    case Qt::Key_CapsLock:
    case Qt::Key_NumLock:
    case Qt::Key_ScrollLock:
    case Qt::Key_Super_L:
    case Qt::Key_Super_R:
    case Qt::Key_Hyper_L:
    case Qt::Key_Hyper_R:
    case Qt::Key_unknown:
        return true;
    default:
        return false;
    }
}

} // namespace

InputMode::InputMode(QObject *parent) : QObject(parent) {
    if (auto *app = QCoreApplication::instance())
        app->installEventFilter(this);
}

InputMode *InputMode::instance() {
    static QPointer<InputMode> s_instance;
    if (!s_instance)
        s_instance = new InputMode(QCoreApplication::instance());
    return s_instance;
}

void InputMode::registerQml() {
    qmlRegisterSingletonType<InputMode>("Folio", 1, 0, "InputMode", [](QQmlEngine *, QJSEngine *) -> QObject * {
        InputMode *mode = instance();
        QJSEngine::setObjectOwnership(mode, QJSEngine::CppOwnership);
        return mode;
    });
}

void InputMode::setKeyboard(bool keyboard) {
    if (m_keyboard == keyboard)
        return;
    m_keyboard = keyboard;
    emit changed();
}

bool InputMode::eventFilter(QObject *watched, QEvent *event) {
    if (!watched->isWindowType())
        return false;
    switch (event->type()) {
    case QEvent::KeyPress:
    case QEvent::ShortcutOverride: {
        const auto *key = static_cast<QKeyEvent *>(event);
        if (isModifierKey(key->key()) || QGuiApplication::mouseButtons() != Qt::NoButton)
            return false;
        ++m_generation;
        m_anchorValid = m_hasPointer;
        m_anchor = m_lastPos;
        setKeyboard(true);
        break;
    }
    case QEvent::MouseMove: {
        const QPointF pos = static_cast<QMouseEvent *>(event)->globalPosition();
        m_lastPos = pos;
        m_hasPointer = true;
        if (m_keyboard && (!m_anchorValid
                           || std::abs(pos.x() - m_anchor.x()) > 1.0
                           || std::abs(pos.y() - m_anchor.y()) > 1.0)) {
            ++m_generation;
            m_anchorValid = false;
            setKeyboard(false);
        }
        break;
    }
    case QEvent::MouseButtonPress: {
        m_lastPos = static_cast<QMouseEvent *>(event)->globalPosition();
        m_hasPointer = true;
        m_anchorValid = false;
        // Defer leaving keyboard mode until after this press is hit-tested so
        // hover-only buttons (eject, unpin) cannot appear under a stationary
        // click meant for the row underneath.
        const quint64 gen = ++m_generation;
        QMetaObject::invokeMethod(this, [this, gen] {
            if (m_generation == gen)
                setKeyboard(false);
        }, Qt::QueuedConnection);
        break;
    }
    case QEvent::Wheel:
    case QEvent::DragEnter:
    case QEvent::DragMove:
        ++m_generation;
        m_anchorValid = false;
        setKeyboard(false);
        break;
    case QEvent::Leave:
        m_hasPointer = false;
        m_anchorValid = false;
        break;
    case QEvent::Show:
        if (const auto *w = qobject_cast<QWindow *>(watched)) {
            const Qt::WindowType type = w->type();
            if (type != Qt::Popup && type != Qt::ToolTip) {
                ++m_generation;
                m_hasPointer = false;
                m_anchorValid = false;
                setKeyboard(true);
            }
        }
        break;
    default:
        break;
    }
    return false;
}
