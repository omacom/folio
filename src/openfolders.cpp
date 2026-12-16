#include "openfolders.h"

#include <QCoreApplication>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDir>
#include <QFile>
#include <QFutureWatcher>
#include <QHash>
#include <QScopeGuard>
#include <QSet>
#include <QSettings>
#include <QtConcurrent>
#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#include "windows.h"

static const QString servicePrefix = QStringLiteral("org.omarchy.folio.OpenFolders.p");
static const QString objectPath = QStringLiteral("/org/omarchy/folio/OpenFolders");
static const QString interfaceName = QStringLiteral("org.omarchy.folio.OpenFolders");

static QString ownService() {
    return servicePrefix + QString::number(QCoreApplication::applicationPid());
}

OpenFoldersService::OpenFoldersService(Windows *windows, QObject *parent)
    : QDBusAbstractAdaptor(parent), m_windows(windows) {}

bool OpenFoldersService::registerOn(Windows *windows, QDBusConnection bus) {
    if (!bus.isConnected())
        return false;
    auto *object = new QObject(windows);
    new OpenFoldersService(windows, object);
    if (bus.registerObject(objectPath, object)
        && bus.registerService(ownService()))
        return true;
    delete object;
    return false;
}

QStringList OpenFoldersService::Folders(QStringList &names, QList<qlonglong> &used) {
    QStringList paths;
    // Turned off, they aren't told either.
    if (!QSettings().value("openFolders/windows", true).toBool())
        return paths;
    for (const OpenFolder &folder : m_windows->openFolders()) {
        paths << folder.path;
        names << folder.name;
        used << folder.used;
    }
    return paths;
}

OpenFolders::OpenFolders(const QDBusConnection &bus, QObject *parent) : QObject(parent), m_bus(bus) {
    readSources();
}

void OpenFolders::readSources() {
    QSettings settings;
    QStringList sources;
    for (const char *source : {"windows", "terminals"})
        if (settings.value(QStringLiteral("openFolders/") + source, true).toBool())
            sources << source;
    if (sources == m_sources)
        return;
    m_sources = sources;
    emit sourcesChanged();
}

void OpenFolders::offer(const QString &source, bool on) {
    {
        QSettings settings;
        settings.setValue("openFolders/" + source, on);
    }
    readSources();
    refresh();
}

void OpenFolders::refresh() {
    if (m_waiting > 0) {
        m_again = true;
        return;
    }
    readSources();
    m_found.clear();
    // What's asked for is settled now, whatever's picked meanwhile.
    const bool windows = m_sources.contains("windows");
    if (m_others && windows)
        m_found << m_others();
    // Held until everything's been asked for.
    ++m_waiting;
    const auto asked = qScopeGuard([this] { arrived(); });
    // Without a bus there's no asking the others, but the rest is known.
    if (windows && m_bus.isConnected())
        askOthers();
    if (m_proc.isEmpty() || !m_sources.contains("terminals"))
        return;
    // Off the window's thread: there can be hundreds of processes.
    ++m_waiting;
    auto *terminals = new QFutureWatcher<QList<OpenFolder>>(this);
    connect(terminals, &QFutureWatcherBase::finished, this, [this, terminals] {
        terminals->deleteLater();
        m_found << terminals->result();
        arrived();
    });
    terminals->setFuture(QtConcurrent::run([proc = m_proc, home = QDir::homePath()] {
        return OpenFolders::terminals(home, proc);
    }));
}

void OpenFolders::askOthers() {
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
                if (name.startsWith(servicePrefix) && (!m_others || name != ownService()))
                    ask(name);
        arrived();
    });
}

// Where `link` points, without looking at what's there.
static QString pointsTo(const QString &link) {
    char target[4096];
    const ssize_t size = readlink(QFile::encodeName(link).constData(), target, sizeof target);
    return size > 0 && size < ssize_t(sizeof target) ? QFile::decodeName(QByteArray(target, size)) : QString();
}

QList<OpenFolder> OpenFolders::terminals(const QString &home, const QString &proc, const QString &pts) {
    QList<OpenFolder> found;
    const QString here = pointsTo(proc + "/self/ns/mnt");
    const QStringList processes = QDir(proc).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &pid : processes) {
        if (!pid.at(0).isDigit())
            continue;
        QFile file(proc + '/' + pid + "/stat");
        if (!file.open(QIODevice::ReadOnly))
            continue;
        // Its name, in parentheses, can hold anything, parentheses too.
        const QByteArray stat = file.readAll();
        const QList<QByteArray> fields = stat.mid(stat.lastIndexOf(')') + 2).split(' ');
        if (fields.size() < 6)
            continue;
        // Each terminal has one shell (or whatever was started in its
        // place) leading its session.
        const QByteArray session = fields.at(3), foreground = fields.at(5);
        const uint tty = fields.at(4).toUInt();
        const uint major = (tty >> 8) & 0xfff, minor = (tty & 0xff) | ((tty >> 12) & 0xfff00);
        if (session != pid.toLatin1() || major < 136 || major > 143)
            continue;
        // Someone else's say nothing. A folder deleted since says so in its name.
        // Nor does a container's, whose folders aren't the ones here.
        const auto folderOf = [&](const QString &process) {
            const QString space = pointsTo(proc + '/' + process + "/ns/mnt");
            return space.isEmpty() || here.isEmpty() || space == here ? pointsTo(proc + '/' + process + "/cwd") : QString();
        };
        QString path = folderOf(QString::fromLatin1(foreground));
        if (path.isEmpty())
            path = folderOf(pid);
        if (!path.startsWith('/') || path == "/" || path == home || path.endsWith(" (deleted)"))
            continue;
        struct stat device;
        qint64 used = 0;
        const QString terminal = pts + '/' + QString::number((major - 136) * 256 + minor);
        if (::stat(QFile::encodeName(terminal).constData(), &device) == 0)
            used = qint64(device.st_atim.tv_sec) * 1000 + device.st_atim.tv_nsec / 1000000;
        found << OpenFolder{path, {}, used};
    }
    return found;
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
