#include "filemanager1.h"

#include <QDBusConnection>
#include <QDir>
#include <QFileInfo>
#include <QUrl>

#include "backend.h"
#include "windows.h"

FileManager1::FileManager1(Windows *windows, const Workspace &workspace)
    : QDBusAbstractAdaptor(windows), m_windows(windows), m_workspace(workspace) {}

bool FileManager1::registerOn(Windows *windows) {
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return false;
    auto *adaptor = new FileManager1(windows);
    adaptor->m_running = true;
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

// Opens a new window, which the compositor places on the active workspace,
// rather than reusing one on another workspace (#261). If the requested
// folder fails to open, fall back to Home while keeping the error banner.
static void openInNewWindow(Windows *windows, const QString &folder, const QString &select = {}) {
    Backend *backend = windows->open(folder, select);
    if (backend && backend->path().isEmpty()) {
        backend->navigate(QDir::homePath());
        backend->showFolder(folder);
    }
}

// The Folio on the active workspace goes there; without one, a new window
// opens on that workspace.
void FileManager1::show(const QString &folder, const QString &select) {
    if (m_running)
        m_workspace = Workspace(Workspace::runningSocket());
    m_workspace.show(m_windows, folder, select, [windows = m_windows, folder, select](bool shown) {
        if (!shown)
            openInNewWindow(windows, folder, select);
    });
}

void FileManager1::ShowFolders(const QStringList &uris, const QString &) {
    const QString path = firstLocalPath(uris);
    if (path.isEmpty())
        return;
    show(path);
}

void FileManager1::ShowItems(const QStringList &uris, const QString &) {
    const QString path = firstLocalPath(uris);
    if (path.isEmpty())
        return;
    const QFileInfo info(path);
    if (info.fileName().isEmpty())
        show(path);
    else
        show(info.absolutePath(), info.fileName());
}

// There is no properties dialog; the preview pane shows the same details.
void FileManager1::ShowItemProperties(const QStringList &uris, const QString &startupId) {
    ShowItems(uris, startupId);
}
