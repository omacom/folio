#include "filemanager1.h"

#include <QDBusConnection>
#include <QDir>
#include <QFileInfo>
#include <QUrl>

#include "windows.h"

FileManager1::FileManager1(Windows *windows) : QDBusAbstractAdaptor(windows), m_windows(windows) {}

bool FileManager1::registerOn(Windows *windows) {
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return false;
    auto *adaptor = new FileManager1(windows);
    const QString path = QStringLiteral("/org/freedesktop/FileManager1");
    if (bus.registerObject(path, windows)) {
        if (bus.registerService(QStringLiteral("org.freedesktop.FileManager1")))
            return true;
        bus.unregisterObject(path);
    }
    delete adaptor;
    return false;
}

// Folio shows one place at a time: the first local file or folder asked for.
// Strip trailing slashes (preserving root `/`) so folder URIs like
// `file:///tmp/foo/` resolve to parent `/tmp` + item `foo` in ShowItems.
static QString firstLocalPath(const QStringList &uris) {
    for (const QString &uri : uris)
        if (const QString path = QUrl(uri).toLocalFile(); !path.isEmpty())
            return QDir::cleanPath(path);
    return {};
}

void FileManager1::ShowFolders(const QStringList &uris, const QString &) {
    const QString path = firstLocalPath(uris);
    if (path.isEmpty())
        return;
    // Open a new window so the compositor places it on the active workspace
    // instead of reusing a window on another workspace (#261).
    m_windows->open(path);
}

void FileManager1::ShowItems(const QStringList &uris, const QString &) {
    const QString path = firstLocalPath(uris);
    if (path.isEmpty())
        return;
    const QFileInfo info(path);
    if (info.fileName().isEmpty())
        m_windows->open(path);
    else
        m_windows->open(info.absolutePath(), info.fileName());
}

// There is no properties dialog; the preview pane shows the same details.
void FileManager1::ShowItemProperties(const QStringList &uris, const QString &startupId) {
    ShowItems(uris, startupId);
}
