#include "openfolders.h"

#include <QCoreApplication>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDir>
#include <QHash>
#include <QSet>
#include <algorithm>
#include <utility>

#include "windows.h"

static const QString servicePrefix = QStringLiteral("org.omarchy.folio.OpenFolders.p");
static const QString objectPath = QStringLiteral("/org/omarchy/folio/OpenFolders");
static const QString interfaceName = QStringLiteral("org.omarchy.folio.OpenFolders");

OpenFoldersService::OpenFoldersService(Windows *windows, QObject *parent)
    : QDBusAbstractAdaptor(parent), m_windows(windows) {}

bool OpenFoldersService::registerOn(Windows *windows, QDBusConnection bus) {
    if (!bus.isConnected())
        return false;
    auto *object = new QObject(windows);
    new OpenFoldersService(windows, object);
    if (bus.registerObject(objectPath, object)
        && bus.registerService(servicePrefix + QString::number(QCoreApplication::applicationPid())))
        return true;
    delete object;
    return false;
}

QStringList OpenFoldersService::Folders(QStringList &names, QList<qlonglong> &used) {
    QStringList paths;
    for (const OpenFolder &folder : m_windows->openFolders()) {
        paths << folder.path;
        names << folder.name;
        used << folder.used;
    }
    return paths;
}

OpenFolders::OpenFolders(const QDBusConnection &bus, QObject *parent) : QObject(parent), m_bus(bus) {}

void OpenFolders::refresh() {
    if (m_waiting > 0) {
        m_again = true;
        return;
    }
    if (!m_bus.isConnected())
        return;
    m_found.clear();
    ++m_waiting;
    const QDBusMessage list = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("ListNames"));
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(list, patience), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher] {
        watcher->deleteLater();
        const QDBusPendingReply<QStringList> reply = *watcher;
        if (!reply.isError())
            for (const QString &name : reply.value())
                if (name.startsWith(servicePrefix))
                    ask(name);
        arrived();
    });
}

void OpenFolders::ask(const QString &service) {
    ++m_waiting;
    QDBusMessage call = QDBusMessage::createMethodCall(service, objectPath, interfaceName, QStringLiteral("Folders"));
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(call, patience), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher] {
        watcher->deleteLater();
        const QDBusPendingReply<QStringList, QStringList, QList<qlonglong>> reply = *watcher;
        if (!reply.isError()) {
            const QStringList paths = reply.argumentAt<0>(), names = reply.argumentAt<1>();
            const QList<qlonglong> used = reply.argumentAt<2>();
            for (qsizetype i = 0; i < paths.size(); ++i)
                m_found << OpenFolder{paths.at(i), names.value(i), used.value(i)};
        }
        arrived();
    });
}

void OpenFolders::arrived() {
    if (--m_waiting > 0)
        return;
    // Shown together, once, so the rows don't move under the pointer.
    const QVariantList rows = OpenFolders::rows(std::exchange(m_found, {}), QDir::homePath());
    if (rows != m_folders) {
        m_folders = rows;
        emit changed();
    }
    if (std::exchange(m_again, false))
        refresh();
}

// Nothing is looked up on disk here: one of these can be on a server that's
// gone, and whether a folder is there is found out when it's opened.
QVariantList OpenFolders::rows(QList<OpenFolder> open, const QString &home) {
    std::stable_sort(open.begin(), open.end(),
                     [](const OpenFolder &a, const OpenFolder &b) { return a.used > b.used; });
    QList<OpenFolder> kept;
    QSet<QString> seen;
    QHash<QString, int> named;
    for (OpenFolder folder : std::as_const(open)) {
        if (!folder.path.startsWith('/'))
            continue;
        folder.path = QDir::cleanPath(folder.path);
        if (seen.contains(folder.path))
            continue;
        seen.insert(folder.path);
        if (folder.name.isEmpty())
            folder.name = folder.path == "/" ? folder.path : folder.path.section('/', -1);
        ++named[folder.name];
        kept << folder;
        if (kept.size() == most)
            break;
    }
    QVariantList rows;
    for (const OpenFolder &folder : std::as_const(kept)) {
        QString detail;
        if (named.value(folder.name) > 1) {
            detail = folder.path.section('/', 0, -2);
            if (detail.isEmpty())
                detail = QStringLiteral("/");
            else if (detail == home || detail.startsWith(home + '/'))
                detail = '~' + detail.mid(home.size());
        }
        rows << QVariantMap{{"name", folder.name}, {"path", folder.path}, {"icon", "folder"}, {"detail", detail}};
    }
    return rows;
}
