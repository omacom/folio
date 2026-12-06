#pragma once

#include <QObject>
#include <QPointer>
#include <QQmlEngine>

class QQuickItem;
class QQuickWindow;

class InputModeAttached : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool keyboard READ keyboard NOTIFY changed)
    Q_PROPERTY(bool pointer READ pointer NOTIFY changed)

public:
    explicit InputModeAttached(QObject *parent = nullptr);
    ~InputModeAttached() override;

    bool keyboard() const;
    bool pointer() const { return !keyboard(); }

signals:
    void changed();

private:
    class WindowInput;

    void watch(QQuickWindow *window);

    QPointer<QQuickItem> m_item;
    QPointer<WindowInput> m_tracker;
};

// Tracks whether the window is currently being navigated by keyboard or by
// pointer, so hover highlights disappear during keyboard navigation and
// keyboard-only focus rings disappear during mouse navigation.
class InputMode : public QObject {
    Q_OBJECT

public:
    explicit InputMode(QObject *parent = nullptr) : QObject(parent) {}

    static InputModeAttached *qmlAttachedProperties(QObject *object) {
        return new InputModeAttached(object);
    }
};

QML_DECLARE_TYPEINFO(InputMode, QML_HAS_ATTACHED_PROPERTIES)
