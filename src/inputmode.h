#pragma once

#include <QObject>
#include <QPointF>

// Tracks whether the user is currently navigating by keyboard or by pointer so
// mouse hover highlights stay out of the way during keyboard navigation and
// keyboard-only focus rings stay out of the way during mouse navigation.
class InputMode : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool keyboard READ keyboard NOTIFY changed)
    Q_PROPERTY(bool pointer READ pointer NOTIFY changed)

public:
    static InputMode *instance();
    static void registerQml();

    bool keyboard() const { return m_keyboard; }
    bool pointer() const { return !m_keyboard; }

signals:
    void changed();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    explicit InputMode(QObject *parent = nullptr);
    void setKeyboard(bool keyboard);

    bool m_keyboard = true;
    bool m_hasPointer = false;
    QPointF m_lastPos;
    bool m_anchorValid = false;
    QPointF m_anchor;
    quint64 m_generation = 0;
};
