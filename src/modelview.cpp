#include "modelview.h"

#include <cmath>

#include <QMouseEvent>
#include <QPointer>
#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <QWheelEvent>

#include "modelrenderer.h"

ModelView::ModelView(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    setAcceptedMouseButtons(Qt::LeftButton | Qt::MiddleButton);
    setCursor(Qt::OpenHandCursor);
}

void ModelView::setPath(const QString &path) {
    if (path == m_path)
        return;
    m_path = path;
    m_image = {};
    m_imageChanged = true;
    update();
    emit pathChanged();
    setStatus(path.isEmpty() ? Null : Loading);
    m_orbit = {};
    emit orbitChanged();
    redraw();
}

void ModelView::setBackground(const QColor &color) {
    if (color == m_background)
        return;
    m_background = color;
    emit backgroundChanged();
    redraw();
}

void ModelView::setStatus(Status status) {
    if (status == m_status)
        return;
    m_status = status;
    emit statusChanged();
}

void ModelView::setOrbit(const Orbit &orbit) {
    if (orbit == m_orbit)
        return;
    m_orbit = orbit;
    emit orbitChanged();
    redraw();
}

void ModelView::zoomBy(qreal factor) {
    Orbit orbit = m_orbit;
    orbit.zoomBy(factor);
    setOrbit(orbit);
}

void ModelView::reset() { setOrbit({}); }

void ModelView::redraw() {
    if (m_path.isEmpty() || !window() || m_status == Error)
        return;
    const QSize pixels = (size() * window()->effectiveDevicePixelRatio()).toSize();
    if (pixels.isEmpty())
        return;
    ModelRenderer::instance()->draw({m_path, pixels, m_background, m_orbit},
                        [view = QPointer<ModelView>(this), path = m_path](const QImage &image) {
        // Of a file already stepped past.
        if (!view || path != view->m_path)
            return;
        if (image.isNull()) {
            view->setStatus(Error);
            return;
        }
        view->m_image = image;
        view->m_imageChanged = true;
        view->update();
        view->setStatus(Ready);
    });
}

void ModelView::mousePressEvent(QMouseEvent *event) {
    m_last = event->position();
    setCursor(Qt::ClosedHandCursor);
    // A drag is the model's, whatever it passes over.
    setKeepMouseGrab(true);
}

void ModelView::mouseMoveEvent(QMouseEvent *event) {
    const QPointF moved = event->position() - m_last;
    m_last = event->position();
    Orbit orbit = m_orbit;
    if ((event->buttons() & Qt::MiddleButton) || (event->modifiers() & Qt::ShiftModifier))
        orbit.drag(moved.x(), moved.y(), height());
    else
        orbit.rotate(moved.x(), moved.y(), height());
    setOrbit(orbit);
}

void ModelView::mouseReleaseEvent(QMouseEvent *event) {
    if (event->buttons() == Qt::NoButton)
        mouseUngrabEvent();
}

void ModelView::mouseUngrabEvent() {
    setCursor(Qt::OpenHandCursor);
    setKeepMouseGrab(false);
}

void ModelView::mouseDoubleClickEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton)
        reset();
}

void ModelView::wheelEvent(QWheelEvent *event) {
    // A wheel's notch is 120; touchpads send many small steps.
    zoomBy(std::pow(1.15, event->angleDelta().y() / 120.0));
    event->accept();
}

void ModelView::geometryChange(const QRectF &now, const QRectF &before) {
    QQuickItem::geometryChange(now, before);
    if (now.size() != before.size()) {
        update();
        redraw();
    }
}

void ModelView::itemChange(ItemChange change, const ItemChangeData &data) {
    QQuickItem::itemChange(change, data);
    if ((change == ItemSceneChange && data.window) || change == ItemDevicePixelRatioHasChanged)
        redraw();
}

QSGNode *ModelView::updatePaintNode(QSGNode *old, UpdatePaintNodeData *) {
    auto *node = static_cast<QSGSimpleTextureNode *>(old);
    if (m_image.isNull()) {
        delete node;
        return nullptr;
    }
    if (!node) {
        node = new QSGSimpleTextureNode;
        node->setOwnsTexture(true);
        node->setFiltering(QSGTexture::Linear);
        m_imageChanged = true;
    }
    if (m_imageChanged) {
        node->setTexture(window()->createTextureFromImage(m_image, QQuickWindow::TextureIsOpaque));
        m_imageChanged = false;
    }
    node->setRect(boundingRect());
    return node;
}
