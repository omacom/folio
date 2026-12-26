#pragma once

#include <QObject>
#include <QPointer>
#include <QQuickItem>

// Adds kinetic momentum after touchpad scroll gestures and smooth easing for
// discrete mouse-wheel notches on a Flickable (ListView, GridView, or the
// horizontal columns Flickable). A single application-wide dispatcher locks
// each wheel gesture to its dominant axis, so vertical and horizontal
// scrolling stay independent and share the same step and sensitivity.
// Ctrl+wheel is left untouched for zoom, and platforms that already deliver
// Qt::ScrollMomentum never double-coast.
class KineticScroll : public QObject {
    Q_OBJECT
    Q_PROPERTY(QQuickItem *target READ target WRITE setTarget NOTIFY targetChanged)
    Q_PROPERTY(bool horizontal READ horizontal WRITE setHorizontal NOTIFY horizontalChanged)

public:
    explicit KineticScroll(QObject *parent = nullptr);
    ~KineticScroll() override;

    QQuickItem *target() const { return m_target; }
    void setTarget(QQuickItem *target);
    bool horizontal() const { return m_horizontal; }
    void setHorizontal(bool horizontal);

signals:
    void targetChanged();
    void horizontalChanged();

private:
    QPointer<QQuickItem> m_target;
    bool m_horizontal = false;
    QObject *m_host = nullptr;
};
