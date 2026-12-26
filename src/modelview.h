#pragma once

#include <QColor>
#include <QImage>
#include <QPointF>
#include <QQuickItem>

#include "orbit.h"

// A 3D model to turn around: drag to rotate it as on a turntable, drag with
// Shift or the middle button to move it, scroll to zoom, double-click to
// start over.
class ModelView : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QString path READ path WRITE setPath NOTIFY pathChanged)
    Q_PROPERTY(QColor background READ background WRITE setBackground NOTIFY backgroundChanged)
    Q_PROPERTY(Status status READ status NOTIFY statusChanged)
    Q_PROPERTY(qreal turn READ turn NOTIFY orbitChanged)
    Q_PROPERTY(qreal tilt READ tilt NOTIFY orbitChanged)
    Q_PROPERTY(qreal distance READ distance NOTIFY orbitChanged)

public:
    enum Status { Null, Loading, Ready, Error };
    Q_ENUM(Status)

    explicit ModelView(QQuickItem *parent = nullptr);

    QString path() const { return m_path; }
    void setPath(const QString &path);
    QColor background() const { return m_background; }
    void setBackground(const QColor &color);
    Status status() const { return m_status; }
    qreal turn() const { return m_orbit.turn; }
    qreal tilt() const { return m_orbit.tilt; }
    qreal distance() const { return m_orbit.distance; }

    Q_INVOKABLE void zoomBy(qreal factor);
    Q_INVOKABLE void reset();

signals:
    void pathChanged();
    void backgroundChanged();
    void statusChanged();
    void orbitChanged();

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseUngrabEvent() override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void geometryChange(const QRectF &now, const QRectF &before) override;
    void itemChange(ItemChange change, const ItemChangeData &data) override;
    QSGNode *updatePaintNode(QSGNode *node, UpdatePaintNodeData *) override;

private:
    void redraw();
    void setOrbit(const Orbit &orbit);
    void setStatus(Status status);

    QString m_path;
    QColor m_background = Qt::black;
    Status m_status = Null;
    Orbit m_orbit;
    QImage m_image;
    bool m_imageChanged = false;
    QPointF m_last;
};
