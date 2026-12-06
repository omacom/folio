#include "inputmode.h"

#include <QEvent>
#include <QGuiApplication>
#include <QHash>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPointF>
#include <QQuickItem>
#include <QQuickWindow>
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

// One event filter per window, shared by every item attached to InputMode so
// columns, lists, grids, sidebars, and buttons never install duplicate filters.
class InputModeAttached::WindowInput : public QObject {
    Q_OBJECT

public:
    static WindowInput *acquire(QQuickWindow *window) {
        if (!window)
            return nullptr;
        auto &map = registry();
        WindowInput *input = map.value(window);
        if (!input) {
            input = new WindowInput(window);
            map.insert(window, input);
            QObject::connect(window, &QObject::destroyed, input, [input, window]() {
                registry().remove(window);
                input->m_window = nullptr;
                delete input;
            });
        }
        ++input->m_refs;
        return input;
    }

    void release() {
        if (--m_refs > 0)
            return;
        if (m_window) {
            registry().remove(m_window);
            m_window->removeEventFilter(this);
            m_window = nullptr;
        }
        delete this;
    }

    bool keyboard() const { return m_keyboard; }

signals:
    void changed();

protected:
    bool eventFilter(QObject *, QEvent *event) override {
        switch (event->type()) {
        case QEvent::KeyPress:
        case QEvent::ShortcutOverride: {
            const auto *key = static_cast<QKeyEvent *>(event);
            if (isModifierKey(key->key()) || QGuiApplication::mouseButtons() != Qt::NoButton)
                return false;
            m_anchorValid = m_hasPointer;
            m_anchor = m_lastPos;
            setKeyboard(true);
            break;
        }
        case QEvent::MouseMove: {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            const QPointF pos = mouse->position();
            m_lastPos = pos;
            m_hasPointer = true;
            if (m_keyboard) {
                if (!m_anchorValid
                    || std::abs(pos.x() - m_anchor.x()) > 1.0
                    || std::abs(pos.y() - m_anchor.y()) > 1.0) {
                    m_anchorValid = false;
                    setKeyboard(false);
                }
            }
            break;
        }
        case QEvent::MouseButtonPress: {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            m_lastPos = mouse->position();
            m_hasPointer = true;
            m_anchorValid = false;
            setKeyboard(false);
            break;
        }
        case QEvent::Wheel:
        case QEvent::DragEnter:
        case QEvent::DragMove:
            m_anchorValid = false;
            setKeyboard(false);
            break;
        case QEvent::Leave:
            m_hasPointer = false;
            m_anchorValid = false;
            break;
        default:
            break;
        }
        return false;
    }

private:
    explicit WindowInput(QQuickWindow *window) : m_window(window) {
        m_window->installEventFilter(this);
    }

    void setKeyboard(bool keyboard) {
        if (m_keyboard == keyboard)
            return;
        m_keyboard = keyboard;
        emit changed();
    }

    static QHash<QQuickWindow *, WindowInput *> &registry() {
        static QHash<QQuickWindow *, WindowInput *> map;
        return map;
    }

    QQuickWindow *m_window = nullptr;
    int m_refs = 0;
    bool m_keyboard = true;
    bool m_hasPointer = false;
    QPointF m_lastPos;
    bool m_anchorValid = false;
    QPointF m_anchor;
};

InputModeAttached::InputModeAttached(QObject *parent) : QObject(parent) {
    if (auto *item = qobject_cast<QQuickItem *>(parent)) {
        m_item = item;
        connect(item, &QQuickItem::windowChanged, this, &InputModeAttached::watch);
        watch(item->window());
    } else if (auto *window = qobject_cast<QQuickWindow *>(parent)) {
        watch(window);
    }
}

InputModeAttached::~InputModeAttached() {
    if (m_item)
        disconnect(m_item, &QQuickItem::windowChanged, this, &InputModeAttached::watch);
    watch(nullptr);
}

bool InputModeAttached::keyboard() const {
    return m_tracker ? m_tracker->keyboard() : true;
}

void InputModeAttached::watch(QQuickWindow *window) {
    const bool before = keyboard();
    if (m_tracker) {
        disconnect(m_tracker, &WindowInput::changed, this, &InputModeAttached::changed);
        m_tracker->release();
        m_tracker = nullptr;
    }
    if (window) {
        m_tracker = WindowInput::acquire(window);
        if (m_tracker)
            connect(m_tracker, &WindowInput::changed, this, &InputModeAttached::changed);
    }
    if (keyboard() != before)
        emit changed();
}

#include "inputmode.moc"
