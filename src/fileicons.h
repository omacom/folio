#pragma once

#include <QQuickImageProvider>
#include <QString>

// The icon for a file, from Catppuccin's VSCode associations and Folio's own
// line icons for non-code categories. An empty result means Folio should draw
// its usual page preview instead.
QString fileIconFor(const QString &fileName, const QString &mime, const QString &kind);

// A bundled file icon: image://fileicon/<flavor>/<accent>/<name>.
class FileIconProvider : public QQuickImageProvider {
public:
    FileIconProvider() : QQuickImageProvider(QQuickImageProvider::Image) {}
    QImage requestImage(const QString &id, QSize *size, const QSize &requestedSize) override;
};
