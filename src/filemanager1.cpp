#include "filemanager1.h"

#include <QDBusConnection>
#include <QDir>
#include <QFileInfo>
#include <QUrl>

#include "backend.h"
#include "windows.h"

FileManager1::FileManager1(Windows *windows) : QDBusAbstractAdaptor(windows), m_windows(windows) {}

void FileManager1::registerOn(Windows *windows) {
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;
    new FileManager1(windows);
    if (bus.registerObject("/org/freedesktop/FileManager1", windows))
        bus.registerService("org.freedesktop.FileManager1");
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
    // The window used last shows it; with none open, a new one.
    if (Backend *backend = m_windows->latest())
        backend->showFolder(path);
    else
        m_windows->open(path);
}

void FileManager1::ShowItems(const QStringList &uris, const QString &) {
    const QString path = firstLocalPath(uris);
    if (path.isEmpty())
        return;
    const QFileInfo info(path);
    if (info.fileName().isEmpty()) {
        if (Backend *backend = m_windows->latest())
            backend->showFolder(path);
        else
            m_windows->open(path);
        return;
    }
    if (Backend *backend = m_windows->latest())
        backend->showItem(path);
    else
        m_windows->open(info.absolutePath(), info.fileName());
}

// There is no properties dialog; the preview pane shows the same details.
void FileManager1::ShowItemProperties(const QStringList &uris, const QString &startupId) {
    ShowItems(uris, startupId);
}
