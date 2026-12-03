#include "places.h"
#include "disks.h"
#include "fileops.h"
#include "foldermodel.h"
#include "mounter.h"

#include <QCollator>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUrl>
#include <QFileInfo>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QtConcurrent>
#include <QPointer>
#include <algorithm>
#include <memory>

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

namespace {

// Whether `path` is one of home's own folders, which only Home lists.
bool inHome(const QString &path, const QString &home) {
    return QFileInfo(path).absolutePath() == QDir::cleanPath(home);
}

// Home's own folders, all but the dot-hidden ones and those hidden from
// Home (as refreshPlaces lists them), are already under Home.
bool listedUnderHome(const QString &path, const QString &home, const QStringList &hidden) {
    const QString clean = QDir::cleanPath(home);
    const QFileInfo info(path);
    return path == clean || (inHome(path, home) && !info.isHidden() && !hidden.contains(info.fileName()));
}

// Home's folders read capitalized there, as the XDG ones are: go as Go,
// omarchy as Omarchy.
QString homeName(const QString &name) {
    return name.isEmpty() ? name : name.left(1).toUpper() + name.mid(1);
}

// Omarchy's own folder reads as the name it goes by.
QString displayName(const QString &name) {
    return name == "omarchy" ? QStringLiteral("Omarchy") : name;
}

struct BookmarkLine {
    QString localPath;
    // Everything from the first space after the URI onward, preserved verbatim
    // (including any trailing spaces in the label) when rewriting.
    QString labelSuffix;
};

BookmarkLine parseBookmarkLine(const QString &line) {
    qsizetype start = 0;
    while (start < line.size() && line.at(start).isSpace())
        ++start;
    if (start == line.size())
        return {};
    const qsizetype space = line.indexOf(QLatin1Char(' '), start);
    const QUrl url((space < 0 ? line.mid(start) : line.mid(start, space - start)).trimmed());
    if (!url.isLocalFile())
        return {};
    return {QDir::cleanPath(url.toLocalFile()), space < 0 ? QString() : line.mid(space)};
}

// Reads bookmark lines ("file:///path Label") into pinned entries, leaving
// out folders already listed under Home and missing folders.
QVariantList parseBookmarks(const QStringList &lines, const QString &home, const QStringList &hidden) {
    QVariantList pinned;
    QStringList seen;
    for (const QString &raw : lines) {
        const BookmarkLine entry = parseBookmarkLine(raw);
        // Remote bookmarks (sftp://, smb://) stay in the file for GTK, but
        // only local folders are pinned here for now.
        if (entry.localPath.isEmpty())
            continue;
        // Home's visible folders are already under Home; Omarchy also seeds
        // a few of those as bookmarks for the file dialogs.
        if (listedUnderHome(entry.localPath, home, hidden) || seen.contains(entry.localPath)
            || !QFileInfo(entry.localPath).isDir())
            continue;
        seen << entry.localPath;
        const QString label = entry.labelSuffix.trimmed();
        pinned << QVariantMap{{"name", label.isEmpty() ? displayName(QFileInfo(entry.localPath).fileName()) : label},
                              {"path", entry.localPath}, {"icon", "folder"}};
    }
    return pinned;
}

// Visits every GIO mount that has a local root path, stopping early when `fn`
// returns false. The monitor is kept: let go of, it's made again on the next
// call, asking each of GVfs's volume monitors for its mounts over D-Bus.
template <typename Fn>
void forEachGMount(Fn &&fn) {
    static GVolumeMonitor *const monitor = g_volume_monitor_get();
    GList *mounts = g_volume_monitor_get_mounts(monitor);
    for (GList *l = mounts; l; l = l->next) {
        GMount *gmount = G_MOUNT(l->data);
        GFile *root = g_mount_get_root(gmount);
        char *rootPath = g_file_get_path(root);
        bool keepGoing = true;
        if (rootPath) {
            keepGoing = fn(QString::fromUtf8(rootPath), gmount);
            g_free(rootPath);
        }
        g_object_unref(root);
        if (!keepGoing)
            break;
    }
    g_list_free_full(mounts, g_object_unref);
}

// GIO's mount at `path`, with a reference for the caller, or null when GIO
// doesn't list one there (a drive only fstab knows of, which a user can't
// unmount anyway).
GMount *mountAt(const QString &path) {
    GMount *found = nullptr;
    forEachGMount([&](const QString &rootPath, GMount *gmount) {
        if (rootPath != path)
            return true;
        found = G_MOUNT(g_object_ref(gmount));
        return false;
    });
    return found;
}

// What an eject or unmount needs to report back once GIO is done. The
// sidebar can be gone by then, so it's held by a guard.
struct Release {
    QPointer<Places> places;
    QString name;
    bool eject;
};

void released(GObject *source, GAsyncResult *result, gpointer data) {
    std::unique_ptr<Release> release(static_cast<Release *>(data));
    GError *error = nullptr;
    const bool ok = release->eject ? g_mount_eject_with_operation_finish(G_MOUNT(source), result, &error)
                                   : g_mount_unmount_with_operation_finish(G_MOUNT(source), result, &error);
    if (Places *places = release->places.data()) {
        if (ok) {
            places->refresh();
        } else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY)) {
            emit places->failed(release->eject ? Places::tr("%1 is in use and can't be ejected.").arg(release->name)
                                               : Places::tr("%1 is in use and can't be unmounted.").arg(release->name));
        } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED)) {
            const QString why = QString::fromUtf8(error ? error->message : "");
            emit places->failed(release->eject ? Places::tr("Couldn't eject %1: %2").arg(release->name, why)
                                               : Places::tr("Couldn't unmount %1: %2").arg(release->name, why));
        }
    }
    if (error)
        g_error_free(error);
}

// Whether a mount could be a physical drive to show in the sidebar: a real
// block device (not loop or zram), not a pseudo-filesystem, and not mounted
// where the system lives.
bool isPhysicalMount(const QString &root, const QString &device, const QString &type) {
    static const QStringList pseudo{"tmpfs", "devtmpfs", "squashfs", "overlay", "ramfs", "fuse.portal",
                                    "fuse.gvfsd-fuse", "efivarfs", "autofs"};
    const bool block = device.startsWith("/dev/") && !device.startsWith("/dev/loop")
                       && !device.startsWith("/dev/zram");
    return block && !Disks::isSystemMount(root) && !pseudo.contains(type);
}

// Whether a mount's free space is safe and meaningful to read off the UI
// thread: local block devices (including /, /home, etc.) and tmpfs, never
// network or FUSE filesystems that might block on statvfs().
bool isLocalSpaceMount(const QString &device, const QString &type) {
    if (type == QLatin1String("tmpfs"))
        return true;
    static const QStringList skipped{"devtmpfs", "squashfs", "overlay", "ramfs", "fuse.portal",
                                     "fuse.gvfsd-fuse", "efivarfs", "autofs"};
    const bool block = device.startsWith("/dev/") && !device.startsWith("/dev/loop")
                       && !device.startsWith("/dev/zram");
    return block && !skipped.contains(type);
}

bool isGvfsPath(const QString &cleanPath) {
    const QString gvfs = Mounter::root();
    return !gvfs.isEmpty() && (cleanPath == gvfs || cleanPath.startsWith(gvfs + '/'));
}

} // namespace

Places::Places(const QString &home, QObject *parent)
    : QObject(parent), m_home(home.isEmpty() ? QDir::homePath() : home), m_realHome(home.isEmpty()) {
    // Drives get plugged in and folders come and go: a gentle poll keeps
    // the sidebar honest without any background service.
    m_systemDevice = QString::fromUtf8(QStorageInfo::root().device());
    connect(&m_mounts, &QFutureWatcherBase::finished, this, &Places::mountsRead);
    m_poll.setInterval(15000);
    connect(&m_poll, &QTimer::timeout, this, &Places::refresh);
    if (m_realHome)
        m_poll.start();
    refresh();
}

void Places::refresh() {
    // Told only when a list changed: each time it's told, the sidebar
    // makes all its rows again, and the poll mostly finds nothing new.
    const QVariantList places = m_places, pinned = m_pinned, views = m_views;
    refreshPlaces();
    refreshPinned();
    refreshDevices();
    if (m_places != places || m_pinned != pinned || m_views != views)
        emit changed();
}

QString Places::userDirectory(int location, const QString &fallback) const {
    if (m_realHome) {
        const QString path = QStandardPaths::writableLocation(QStandardPaths::StandardLocation(location));
        if (!path.isEmpty() && path != m_home)
            return path;
    }
    return m_home + "/" + fallback;
}

// The sidebar's Home section is every folder in home but the hidden ones,
// the way they appear in the home folder itself, so whatever someone keeps
// at the top of their home (Work, omarchy, Dropbox) is one click away
// without pinning it.
void Places::refreshPlaces() {
    QVariantList places;
    auto add = [&](const QString &name, const QString &path, const QString &icon) {
        places << QVariantMap{{"name", name}, {"path", path}, {"icon", icon}};
    };
    // The XDG folders keep their own glyphs, wherever user-dirs points.
    const QHash<QString, QString> icons{
        {userDirectory(QStandardPaths::DocumentsLocation, "Documents"), "documents"},
        {userDirectory(QStandardPaths::DownloadLocation, "Downloads"), "downloads"},
        {userDirectory(QStandardPaths::PicturesLocation, "Pictures"), "pictures"},
        {userDirectory(QStandardPaths::MusicLocation, "Music"), "music"},
        {userDirectory(QStandardPaths::MoviesLocation, "Videos"), "videos"},
    };

    QStringList names = QDir(m_home).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::NoSort);
    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(names.begin(), names.end(), [&](const QString &a, const QString &b) {
        const int cmp = collator.compare(a, b);
        return cmp != 0 ? cmp < 0 : a < b;
    });
    m_hidden = readHidden();
    names.removeIf([&](const QString &name) { return m_hidden.contains(name); });
    // Capitalize home folders unless two visible ones would share a label
    // (e.g. Work and work), in which case keep their exact names.
    QHash<QString, int> labelCounts;
    for (const QString &name : names)
        ++labelCounts[homeName(name)];
    for (const QString &name : names) {
        const QString path = m_home + "/" + name;
        const QString label = homeName(name);
        // Omarchy's own folder shows Omarchy's mark.
        add(labelCounts.value(label) > 1 ? name : label, path,
            icons.value(path, name == "omarchy" ? QStringLiteral(":/omarchy.svg") : QStringLiteral("folder")));
    }

    m_places = places;

    // Views: lists that aren't a folder of their own. The sidebar names
    // them, so a language switch renames them at once.
    m_views = {QVariantMap{{"path", FolderModel::recentPath()}, {"icon", "recent"}},
               QVariantMap{{"path", QDir::cleanPath(FileOps::homeTrash() + "/files")}, {"icon", "trash"}}};
}

QString Places::configPath() const {
    // Tests use a temporary home, whose settings live inside it.
    return m_realHome ? QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
                      : m_home + "/.config";
}

QString Places::bookmarksPath() const {
    return configPath() + "/gtk-3.0/bookmarks";
}

QString Places::hiddenPath() const {
    return configPath() + "/folio/hidden-in-home";
}

// A JSON array of names, so a name with any character in it (a newline
// even) is kept whole.
QStringList Places::readHidden() const {
    QFile file(hiddenPath());
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QStringList names;
    for (const QJsonValue &name : QJsonDocument::fromJson(file.readAll()).array())
        if (!name.toString().isEmpty())
            names << name.toString();
    return names;
}

bool Places::writeHidden(const QStringList &names) {
    QDir().mkpath(QFileInfo(hiddenPath()).absolutePath());
    QSaveFile file(hiddenPath());
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.write(QJsonDocument(QJsonArray::fromStringList(names)).toJson());
    return file.commit();
}

bool Places::hiddenFromHome(const QString &path) const {
    const QString clean = QDir::cleanPath(path);
    return inHome(clean, m_home) && m_hidden.contains(QFileInfo(clean).fileName());
}

void Places::hideFromHome(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    if (!inHome(clean, m_home) || hiddenFromHome(clean))
        return;
    QStringList names = readHidden();
    names << QFileInfo(clean).fileName();
    if (!writeHidden(names)) {
        emit failed(tr("Couldn't save the hidden folders to %1.").arg(hiddenPath()));
        return;
    }
    refreshPlaces();
    refreshPinned();
    emit changed();
}

void Places::showInHome(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    QStringList names = readHidden();
    if (!inHome(clean, m_home) || names.removeAll(QFileInfo(clean).fileName()) == 0)
        return;
    if (!writeHidden(names)) {
        emit failed(tr("Couldn't save the hidden folders to %1.").arg(hiddenPath()));
        return;
    }
    refreshPlaces();
    refreshPinned();
    emit changed();
}

void Places::renamed(const QString &from, const QString &to) {
    const QString before = QDir::cleanPath(from), after = QDir::cleanPath(to);
    if (hiddenFromHome(before)) {
        QStringList names = readHidden();
        names.removeAll(QFileInfo(before).fileName());
        if (inHome(after, m_home))
            names << QFileInfo(after).fileName();
        if (!writeHidden(names))
            emit failed(tr("Couldn't save the hidden folders to %1.").arg(hiddenPath()));
    }
    // A pin (at the renamed folder or under it) keeps its label, and only its
    // path changes. Skip regular file renames so a file reusing a removed
    // folder's name never rewrites saved bookmarks under that old path.
    if (!before.isEmpty() && !after.isEmpty() && before != after && QFileInfo(after).isDir()) {
        const QString beforePrefix = before.endsWith('/') ? before : before + '/';
        const QString afterPrefix = after.endsWith('/') ? after : after + '/';
        QStringList lines = readBookmarkLines();
        bool moved = false;
        for (QString &line : lines) {
            const BookmarkLine entry = parseBookmarkLine(line);
            if (entry.localPath.isEmpty())
                continue;
            QString updated;
            if (entry.localPath == before)
                updated = after;
            else if (entry.localPath.startsWith(beforePrefix))
                updated = afterPrefix + entry.localPath.mid(beforePrefix.size());
            else
                continue;
            line = QString::fromUtf8(QUrl::fromLocalFile(updated).toEncoded()) + entry.labelSuffix;
            moved = true;
        }
        if (moved && !writeBookmarkLines(lines))
            emit failed(tr("Couldn't save the pin to %1.").arg(bookmarksPath()));
    }
    refreshPlaces();
    refreshPinned();
    emit changed();
}

QStringList Places::readBookmarkLines() const {
    QFile file(bookmarksPath());
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QStringList lines = QString::fromUtf8(file.readAll()).split('\n');
    lines.removeAll(QString());
    return lines;
}

bool Places::writeBookmarkLines(const QStringList &lines) {
    QDir().mkpath(QFileInfo(bookmarksPath()).absolutePath());
    // Written beside the file and renamed over it, so GTK never reads half
    // a list.
    QSaveFile file(bookmarksPath());
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.write((lines.join('\n') + '\n').toUtf8());
    return file.commit();
}

void Places::refreshPinned() {
    m_pinned = parseBookmarks(readBookmarkLines(), m_home, m_hidden);
}

bool Places::isPinned(const QString &path) const {
    const QString clean = QDir::cleanPath(path);
    for (const QVariant &p : m_pinned)
        if (p.toMap().value("path").toString() == clean)
            return true;
    return false;
}

QString Places::pin(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    const QFileInfo info(clean);
    if (!info.isDir())
        return tr("Only folders can be pinned.");
    if (listedUnderHome(clean, m_home, m_hidden))
        return tr("%1 is already under Home.").arg(displayName(info.fileName()));
    if (isPinned(clean))
        return {};
    QStringList lines = readBookmarkLines();
    lines << QString::fromUtf8(QUrl::fromLocalFile(clean).toEncoded());
    if (!writeBookmarkLines(lines))
        return tr("Couldn't save the pin to %1.").arg(bookmarksPath());
    refreshPinned();
    emit changed();
    return {};
}

void Places::unpin(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    QStringList lines = readBookmarkLines();
    const int before = lines.size();
    lines.erase(std::remove_if(lines.begin(), lines.end(), [&](const QString &line) {
        const QString localPath = parseBookmarkLine(line).localPath;
        return !localPath.isEmpty() && localPath == clean;
    }), lines.end());
    if (lines.size() == before)
        return;
    if (!writeBookmarkLines(lines)) {
        emit failed(tr("Couldn't save the pin to %1.").arg(bookmarksPath()));
        return;
    }
    refreshPinned();
    emit changed();
}

QVariantList Places::physicalDrives(const QList<Mount> &mounts, const QString &systemDevice) {
    QVariantList drives;
    QStringList seen;
    for (const Mount &m : mounts) {
        // Btrfs subvolumes of the system disk share its device.
        if (!isPhysicalMount(m.root, m.device, m.type) || m.device == systemDevice || seen.contains(m.device))
            continue;
        seen << m.device;
        const QString name = m.label.isEmpty() ? QFileInfo(m.root).fileName() : m.label;
        // A drive that can be ejected is one to pull out afterwards; only
        // eject makes sure it can be (the stick powered down, the disc out).
        const QString release = m.canEject ? "eject" : m.canUnmount ? "unmount" : "";
        drives << QVariantMap{{"name", name.isEmpty() ? m.root : name}, {"path", m.root}, {"icon", "drive"},
                              {"release", release}, {"free", m.free}};
    }
    return drives;
}

qint64 Places::freeSpaceFor(const QString &path, const QList<Mount> &mounts) {
    if (!path.startsWith('/'))
        return -1;
    const QString clean = QDir::cleanPath(path);
    if (isGvfsPath(clean))
        return -1;
    qint64 bestFree = -1;
    qsizetype bestLen = -1;
    for (const Mount &m : mounts) {
        if (m.root.isEmpty())
            continue;
        const QString root = QDir::cleanPath(m.root);
        const bool matches = root == QLatin1String("/") || clean == root || clean.startsWith(root + '/');
        if (matches && root.size() > bestLen) {
            bestLen = root.size();
            bestFree = m.free;
        }
    }
    return bestFree;
}

qint64 Places::freeSpaceFor(const QString &path) const {
    return freeSpaceFor(path, m_spaceMounts);
}

QList<Places::Mount> Places::readMounts() {
    QList<Mount> mounts;
    auto volumes = QStorageInfo::mountedVolumes();
    // Shortest path first, so a drive mounted twice is listed at its top.
    std::sort(volumes.begin(), volumes.end(),
              [](const QStorageInfo &a, const QStorageInfo &b) { return a.rootPath().size() < b.rootPath().size(); });
    for (const QStorageInfo &v : volumes) {
        const QString root = v.rootPath();
        const QString device = QString::fromUtf8(v.device());
        const QString type = QString::fromUtf8(v.fileSystemType());
        // Skip pseudo, non-block and network mounts before calling isReady()/bytesAvailable()
        // so we never issue statvfs() on virtual or unresponsive network filesystems.
        if (!isPhysicalMount(root, device, type) && !isLocalSpaceMount(device, type))
            continue;
        if (!v.isValid() || !v.isReady())
            continue;
        Mount mount{root, device, type, v.name()};
        // A read-only medium (an installer image, a DVD) has nothing free to
        // speak of; it says nothing rather than "0 B free".
        mount.free = v.isReadOnly() ? -1 : v.bytesAvailable();
        mounts << mount;
    }
    return mounts;
}

void Places::refreshDevices() {
    // One reading at a time: a filesystem that hangs holds up only the
    // next reading, never a pile of them, and never the window.
    if (m_mounts.isRunning()) {
        m_rereadMounts = true;
        return;
    }
    // In a pool that's never torn down: Qt's own waits for its work on the
    // way out, and a filesystem that never answers would then keep Folio
    // from quitting.
    static QThreadPool *const pool = new QThreadPool;
    m_mounts.setFuture(QtConcurrent::run(pool, &Places::readMounts));
}

void Places::mountsRead() {
    QList<Mount> mounts = m_mounts.result();
    // What GIO can do with each drive is asked here, on the UI thread, where
    // GIO's volume monitor lives; fetch the mount list once for all drives.
    if (!mounts.isEmpty()) {
        struct GMountInfo {
            bool canEject = false;
            bool canUnmount = false;
            QString name;
        };
        QHash<QString, GMountInfo> byRoot;
        forEachGMount([&](const QString &rootPath, GMount *gmount) {
            char *name = g_mount_get_name(gmount);
            byRoot.insert(rootPath, {bool(g_mount_can_eject(gmount)), bool(g_mount_can_unmount(gmount)),
                                     QString::fromUtf8(name)});
            g_free(name);
            return true;
        });
        for (Mount &mount : mounts) {
            if (const auto it = byRoot.constFind(mount.root); it != byRoot.cend()) {
                mount.canEject = it->canEject;
                mount.canUnmount = it->canUnmount;
                // Unlabeled, it goes by GIO's name ("2.0 TB Volume") rather
                // than the UUID udisks mounts it under.
                if (mount.label.isEmpty())
                    mount.label = it->name;
            }
        }
    }
    const bool spaceDiffered = mounts.size() != m_spaceMounts.size()
        || !std::equal(mounts.cbegin(), mounts.cend(), m_spaceMounts.cbegin(),
                       [](const Mount &a, const Mount &b) { return a.root == b.root && a.free == b.free; });
    if (spaceDiffered) {
        m_spaceMounts = mounts;
        ++m_spaceRevision;
        emit spaceChanged();
    }
    const QVariantList devices = physicalDrives(mounts, m_systemDevice);
    if (devices != m_devices) {
        m_devices = devices;
        emit changed();
    }
    if (std::exchange(m_rereadMounts, false))
        refreshDevices();
}

void Places::leave(const QString &root) {
    emit releasing(root);
    // The process's own working directory follows the folder shown, and
    // would hold the drive too.
    if (const QString here = QDir::currentPath(); here == root || here.startsWith(root + "/"))
        QDir::setCurrent(m_home);
}

void Places::eject(const QString &path) {
    QVariantMap drive;
    for (const QVariant &d : m_devices)
        if (d.toMap().value("path").toString() == path)
            drive = d.toMap();
    const QString release = drive.value("release").toString();
    GMount *mount = release.isEmpty() ? nullptr : mountAt(path);
    if (!mount)
        return;
    leave(path);
    // Without a mount operation, a drive in use is reported as busy rather
    // than put to a question nobody here would answer, which GIO takes as a
    // cancel. Qt runs on GLib's main loop, so the answer comes back on the
    // UI thread.
    auto *context = new Release{this, drive.value("name").toString(), release == "eject"};
    if (context->eject)
        g_mount_eject_with_operation(mount, G_MOUNT_UNMOUNT_NONE, nullptr, nullptr, released, context);
    else
        g_mount_unmount_with_operation(mount, G_MOUNT_UNMOUNT_NONE, nullptr, nullptr, released, context);
    g_object_unref(mount);
}
