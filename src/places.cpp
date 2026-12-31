#include "places.h"
#include "disks.h"
#include "fileops.h"
#include "foldermodel.h"

#include <QCollator>
#include <QDir>
#include <QEventLoopLocker>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSaveFile>
#include <QUrl>
#include <QFileInfo>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QtConcurrent>
#include <algorithm>
#include <memory>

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

FolioBookmark makeBookmark(const QString &uri, const QString &label) {
    const QUrl url(uri);
    if (!url.isValid() || url.scheme().isEmpty())
        return {};
    return {uri, url.isLocalFile() ? QDir::cleanPath(url.toLocalFile()) : QString(), label};
}

FolioBookmark parseBookmarkLine(const QString &line) {
    qsizetype start = 0;
    while (start < line.size() && line.at(start).isSpace())
        ++start;
    if (start == line.size())
        return {};
    const qsizetype space = line.indexOf(QLatin1Char(' '), start);
    const QString uri = (space < 0 ? line.mid(start) : line.mid(start, space - start)).trimmed();
    return makeBookmark(uri, space < 0 ? QString() : line.mid(space).trimmed());
}

// Reads Folio-owned bookmarks into sidebar pins: the local folders. Remote
// addresses are the Network section's (refreshNetwork).
QVariantList parseBookmarks(const QList<FolioBookmark> &bookmarks, const QString &home, const QStringList &hidden) {
    QVariantList pinned;
    QStringList seen;
    for (const FolioBookmark &entry : bookmarks) {
        if (entry.localPath.isEmpty())
            continue;
        // Home's visible folders are already under Home; Omarchy also seeds
        // a few of those as bookmarks for the file dialogs.
        if (listedUnderHome(entry.localPath, home, hidden) || seen.contains(entry.localPath)
            || !QFileInfo(entry.localPath).isDir())
            continue;
        seen << entry.localPath;
        const QString label = entry.label.trimmed();
        pinned << QVariantMap{{"name", label.isEmpty() ? displayName(QFileInfo(entry.localPath).fileName()) : label},
                              {"path", entry.localPath}, {"icon", "folder"}};
    }
    return pinned;
}

// Whether `device` is a real block device (not loop, zram, or a USB bus node).
bool isBlockDevice(const QString &device) {
    return device.startsWith("/dev/") && !device.startsWith("/dev/loop")
           && !device.startsWith("/dev/zram") && !device.startsWith("/dev/bus/");
}

// Whether a mount could be a physical drive to show in the sidebar: a real
// block device (not loop or zram), not a pseudo-filesystem, and not mounted
// where the system lives.
bool isPhysicalMount(const QString &root, const QString &device, const QString &type) {
    static const QStringList pseudo{"tmpfs", "devtmpfs", "squashfs", "overlay", "ramfs", "fuse.portal",
                                    "fuse.gvfsd-fuse", "efivarfs", "autofs"};
    return isBlockDevice(device) && !Disks::isSystemMount(root) && !pseudo.contains(type);
}

// Whether two device paths name the same block device (directly, or through
// symlinks such as /dev/mapper/luks-... -> /dev/dm-1).
bool sameDevice(const QString &a, const QString &b) {
    if (a.isEmpty() || b.isEmpty())
        return false;
    if (a == b)
        return true;
    const QString ca = QFileInfo(a).canonicalFilePath();
    const QString cb = QFileInfo(b).canonicalFilePath();
    return !ca.isEmpty() && !cb.isEmpty() && ca == cb;
}

// Whether a volume is mounted anywhere the system itself lives (or is the root
// device itself).
bool isSystemVolume(const Disk::Volume &volume, const QString &systemDevice) {
    if (!systemDevice.isEmpty() && sameDevice(volume.device, systemDevice))
        return true;
    return std::any_of(volume.mounts.begin(), volume.mounts.end(),
                       [](const QString &m) { return Disks::isSystemMount(QDir::cleanPath(m)); });
}

QString shortestMount(QStringList mounts) {
    if (mounts.isEmpty())
        return {};
    std::sort(mounts.begin(), mounts.end(), [](const QString &a, const QString &b) { return a.size() < b.size(); });
    return QDir::cleanPath(mounts.first());
}

// Distinguishes two filesystems that may reuse the same dm-N object path on
// the same disk (e.g. locking one LUKS partition and unlocking another).
QString volumeKeyFor(const Disk::Volume &volume) {
    if (volume.cryptoBacking.isEmpty() && volume.uuid.isEmpty())
        return {};
    return volume.cryptoBacking + '\n' + volume.uuid;
}

} // namespace

Places::Places(const QString &home, QObject *parent)
    : QObject(parent), m_home(home.isEmpty() ? QDir::homePath() : home), m_realHome(home.isEmpty()) {
    // Drives get plugged in and folders come and go: a gentle poll keeps
    // the sidebar honest without any background service.
    connect(&m_mounts, &QFutureWatcherBase::finished, this, &Places::mountsRead);
    // A server mounted or let go of, here or by another app, lights or
    // dims its row.
    connect(&m_remote, &RemoteMounts::changed, this, [this] {
        const QVariantList network = m_network;
        refreshNetwork();
        if (m_network != network)
            emit changed();
    });
    connect(&m_remote, &RemoteMounts::failed, this, [this](const QString &name, const QString &error) {
        emit failed(tr("Couldn't disconnect %1: %2").arg(name, error));
    });
    connect(&m_kernel, &KernelShares::changed, this, [this] {
        const QVariantList network = m_network;
        refreshNetwork();
        if (m_network != network)
            emit changed();
    });
    connect(&m_kernel, &KernelShares::failed, this, &Places::failed);
    connect(&m_remote, &RemoteMounts::forgetFailed, this, [this](const QString &error) {
        emit failed(tr("Couldn't forget the password: %1").arg(error));
    });
    m_poll.setInterval(15000);
    connect(&m_poll, &QTimer::timeout, this, &Places::refresh);
    if (m_realHome)
        m_poll.start();
    refresh();
}

void Places::refresh() {
    // Told only when a list changed: each time it's told, the sidebar
    // makes all its rows again, and the poll mostly finds nothing new.
    const QVariantList places = m_places, pinned = m_pinned, network = m_network, views = m_views;
    refreshPlaces();
    refreshPinned();
    refreshNetwork();
    refreshDevices();
    if (m_places != places || m_pinned != pinned || m_network != network || m_views != views)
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
    return configPath() + "/folio/bookmarks.json";
}

QString Places::legacyBookmarksPath() const {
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
        bool readable = false;
        QList<FolioBookmark> bookmarks = readBookmarks(&readable);
        if (!readable) {
            const auto affected = [&](const QVariant &pin) {
                const QString path = pin.toMap().value("path").toString();
                return path == before || path.startsWith(beforePrefix);
            };
            if (std::any_of(m_pinned.cbegin(), m_pinned.cend(), affected))
                emit failed(tr("Couldn't save the pin to %1.").arg(bookmarksPath()));
        } else {
            bool moved = false;
            for (FolioBookmark &entry : bookmarks) {
                if (entry.localPath.isEmpty())
                    continue;
                QString updated;
                if (entry.localPath == before)
                    updated = after;
                else if (entry.localPath.startsWith(beforePrefix))
                    updated = afterPrefix + entry.localPath.mid(beforePrefix.size());
                else
                    continue;
                entry.uri = QString::fromUtf8(QUrl::fromLocalFile(updated).toEncoded());
                entry.localPath = updated;
                moved = true;
            }
            if (moved && !writeBookmarks(bookmarks))
                emit failed(tr("Couldn't save the pin to %1.").arg(bookmarksPath()));
        }
    }
    refreshPlaces();
    refreshPinned();
    emit changed();
}

QList<FolioBookmark> Places::readBookmarks(bool *ok, bool *fromLegacy) const {
    if (ok)
        *ok = true;
    if (fromLegacy)
        *fromLegacy = false;
    QFile file(bookmarksPath());
    if (!file.exists()) {
        QFile legacy(legacyBookmarksPath());
        if (!legacy.exists())
            return {};
        if (!legacy.open(QIODevice::ReadOnly)) {
            if (ok)
                *ok = false;
            return {};
        }
        if (fromLegacy)
            *fromLegacy = true;
        QList<FolioBookmark> imported;
        const QStringList lines = QString::fromUtf8(legacy.readAll()).split('\n');
        for (const QString &line : lines) {
            const FolioBookmark entry = parseBookmarkLine(line);
            if (!entry.uri.isEmpty())
                imported << entry;
        }
        return imported;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        if (ok)
            *ok = false;
        return {};
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isArray()) {
        if (ok)
            *ok = false;
        return {};
    }
    QList<FolioBookmark> bookmarks;
    for (const QJsonValue &value : document.array()) {
        if (!value.isObject()) {
            if (ok)
                *ok = false;
            return {};
        }
        const QJsonObject object = value.toObject();
        const QJsonValue labelValue = object.value(QStringLiteral("label"));
        if (!labelValue.isUndefined() && !labelValue.isNull() && !labelValue.isString()) {
            if (ok)
                *ok = false;
            return {};
        }
        FolioBookmark entry = makeBookmark(object.value(QStringLiteral("uri")).toString(), labelValue.toString());
        if (object.value(QStringLiteral("kernel")).isObject() && entry.localPath.isEmpty())
            entry.kernel = object.value(QStringLiteral("kernel")).toObject().toVariantMap();
        if (entry.uri.isEmpty()) {
            if (ok)
                *ok = false;
            return {};
        }
        bookmarks << entry;
    }
    return bookmarks;
}

bool Places::writeBookmarks(const QList<FolioBookmark> &bookmarks) {
    QDir().mkpath(QFileInfo(bookmarksPath()).absolutePath());
    QSaveFile file(bookmarksPath());
    if (!file.open(QIODevice::WriteOnly))
        return false;
    QJsonArray array;
    for (const FolioBookmark &bookmark : bookmarks) {
        QJsonObject object{{QStringLiteral("uri"), bookmark.uri}, {QStringLiteral("label"), bookmark.label}};
        if (!bookmark.kernel.isEmpty())
            object.insert(QStringLiteral("kernel"), QJsonObject::fromVariantMap(bookmark.kernel));
        array << object;
    }
    file.write(QJsonDocument(array).toJson(QJsonDocument::Indented));
    return file.commit();
}

void Places::refreshPinned() {
    bool readable = false, imported = false;
    QList<FolioBookmark> bookmarks = readBookmarks(&readable, &imported);
    if (!readable)
        return;
    // The first successful write adopts existing legacy GTK bookmarks without
    // changing the source. Keep all valid URI entries, including remote ones
    // used by shell plugins.
    if (imported) {
        if (QFileInfo::exists(bookmarksPath())) {
            bookmarks = readBookmarks(&readable);
            if (!readable)
                return;
        } else if (!writeBookmarks(bookmarks)) {
            if (!m_bookmarkImportFailureReported) {
                m_bookmarkImportFailureReported = true;
                const QString path = bookmarksPath();
                QTimer::singleShot(0, this, [this, path] {
                    emit failed(tr("Couldn't import pins to %1.").arg(path));
                });
            }
            return;
        }
        m_bookmarkImportFailureReported = false;
    }
    m_pinned = parseBookmarks(bookmarks, m_home, m_hidden);
}

namespace {

// The servers Folio connects to: the addresses GVfs mounts and the sidebar
// keeps, by what they're called on screen.
QString serverKind(const QString &scheme) {
    if (scheme == "smb")
        return QStringLiteral("SMB");
    if (scheme == "sftp")
        return QStringLiteral("SFTP");
    if (scheme == "dav" || scheme == "davs")
        return QStringLiteral("WebDAV");
    if (scheme == "ftp" || scheme == "ftps")
        return QStringLiteral("FTP");
    if (scheme == "nfs")
        return QStringLiteral("NFS");
    return {};
}

// The same server and folder, however the address was written: a trailing
// slash, or the host's case, makes no difference; nor, on Windows and
// Samba, which name shares and folders in any case, the path's.
bool sameServer(const QString &a, const QString &b) {
    auto clean = [](const QString &address) {
        QUrl url(address);
        url.setHost(url.host().toLower());
        if (url.scheme() == "smb")
            url.setPath(url.path(QUrl::FullyDecoded).toLower(), QUrl::DecodedMode);
        return url.adjusted(QUrl::StripTrailingSlash | QUrl::NormalizePathSegments).toString(QUrl::FullyEncoded);
    };
    return clean(a) == clean(b);
}

} // namespace

QString Places::serverName(const QString &address) {
    const QUrl url(address);
    const QString last = url.path(QUrl::FullyDecoded).section('/', -1, -1, QString::SectionSkipEmpty);
    return last.isEmpty() ? url.host() : last;
}

void Places::refreshNetwork() {
    bool readable = false;
    const QList<FolioBookmark> bookmarks = readBookmarks(&readable);
    if (!readable)
        return;
    QStringList addresses;
    QList<FolioBookmark> servers;
    for (const FolioBookmark &entry : bookmarks) {
        const QUrl url(entry.uri);
        if (!entry.localPath.isEmpty() || url.host().isEmpty() || serverKind(url.scheme()).isEmpty())
            continue;
        if (std::any_of(servers.begin(), servers.end(), [&](const FolioBookmark &s) { return sameServer(s.uri, entry.uri); }))
            continue;
        servers << entry;
        addresses << entry.uri;
    }
    const QHash<QString, RemoteMounts::Found> mounted = m_remote.find(addresses);
    QVariantList network;
    for (const FolioBookmark &server : servers) {
        const QUrl url(server.uri);
        RemoteMounts::Found where = mounted.value(server.uri);
        QString kind = serverKind(url.scheme());
        QString channels;
        // A share the kernel mounts is lit when it's mounted, and opens
        // straight away when it's kept too (mounted on the way in).
        if (!server.kernel.isEmpty()) {
            kind = tr("SMB, kernel");
            const bool isMounted = KernelShares::isMounted(server.uri);
            where.root = isMounted ? KernelShares::mountPoint(server.uri) : QString();
            where.folder = isMounted || KernelShares::kept(server.uri) ? KernelShares::folderFor(server.uri) : QString();
            // Asked for more than one connection: how many the server gave.
            if (isMounted && server.kernel.value("channels").toInt() > 1) {
                if (const int got = KernelShares::channels(server.uri))
                    channels = tr("%Ln channels", nullptr, got);
            }
        }
        network << QVariantMap{{"name", server.label.isEmpty() ? serverName(server.uri) : server.label},
                               {"address", server.uri}, {"kind", kind},
                               {"host", url.host()}, {"icon", "server"},
                               {"mount", where.root}, {"path", where.folder}, {"kernel", server.kernel},
                               {"channels", channels}};
    }
    m_network = network;
}

void Places::keepServer(const QString &address, const QString &name, const QVariantMap &kernel) {
    const QUrl url(address);
    if (url.host().isEmpty() || serverKind(url.scheme()).isEmpty())
        return;
    bool readable = false;
    QList<FolioBookmark> bookmarks = readBookmarks(&readable);
    if (!readable) {
        emit failed(tr("Couldn't save the server to %1.").arg(bookmarksPath()));
        return;
    }
    const QString label = name.trimmed() == serverName(address) ? QString() : name.trimmed();
    auto kept = std::find_if(bookmarks.begin(), bookmarks.end(), [&](const FolioBookmark &b) {
        return b.localPath.isEmpty() && sameServer(b.uri, address);
    });
    if (kept != bookmarks.end()) {
        const bool relabel = !label.isEmpty() && kept->label != label;
        const bool rekernel = !kernel.isEmpty() && kept->kernel != kernel;
        if (!relabel && !rekernel) {
            // Kept as it was, but just mounted: its row is lit now, not when
            // the mount table is next looked at.
            const QVariantList network = m_network;
            refreshNetwork();
            if (m_network != network)
                emit changed();
            return;
        }
        if (relabel)
            kept->label = label;
        if (rekernel)
            kept->kernel = kernel;
    } else {
        bookmarks << FolioBookmark{address, {}, label, kernel};
    }
    if (!writeBookmarks(bookmarks)) {
        emit failed(tr("Couldn't save the server to %1.").arg(bookmarksPath()));
        return;
    }
    refreshNetwork();
    emit changed();
}

void Places::editServer(const QString &address, const QString &newAddress, const QString &name,
                        const QVariantMap &kernel) {
    const QUrl url(newAddress);
    if (url.host().isEmpty() || serverKind(url.scheme()).isEmpty())
        return;
    bool readable = false;
    QList<FolioBookmark> bookmarks = readBookmarks(&readable);
    if (!readable) {
        emit failed(tr("Couldn't save the server to %1.").arg(bookmarksPath()));
        return;
    }
    const auto server = [&](const FolioBookmark &b, const QString &a) { return b.localPath.isEmpty() && sameServer(b.uri, a); };
    const qsizetype at = std::find_if(bookmarks.cbegin(), bookmarks.cend(), [&](const FolioBookmark &b) { return server(b, address); })
                         - bookmarks.cbegin();
    if (at == bookmarks.size())
        return;
    // Its own name again is no name of its own.
    const QString label = name.trimmed() == serverName(newAddress) ? QString() : name.trimmed();
    bookmarks[at] = FolioBookmark{newAddress, {}, label, kernel};
    // Changed where it is in the list; any other entry for the old address
    // or the new one (another server kept already) goes.
    for (qsizetype i = bookmarks.size() - 1; i >= 0; --i)
        if (i != at && (server(bookmarks.at(i), address) || server(bookmarks.at(i), newAddress)))
            bookmarks.removeAt(i);
    if (!writeBookmarks(bookmarks)) {
        emit failed(tr("Couldn't save the server to %1.").arg(bookmarksPath()));
        return;
    }
    refreshNetwork();
    emit changed();
}

bool Places::sameSignIn(const QString &a, const QString &b) {
    const QUrl one(a), other(b);
    return one.scheme() == other.scheme() && one.host().compare(other.host(), Qt::CaseInsensitive) == 0;
}

void Places::removeServer(const QString &address) {
    forgetServerPassword(address);
    bool readable = false;
    QList<FolioBookmark> bookmarks = readBookmarks(&readable);
    if (!readable) {
        emit failed(tr("Couldn't save the server to %1.").arg(bookmarksPath()));
        return;
    }
    const qsizetype before = bookmarks.size();
    bookmarks.removeIf([&](const FolioBookmark &b) { return b.localPath.isEmpty() && sameServer(b.uri, address); });
    if (bookmarks.size() == before)
        return;
    if (!writeBookmarks(bookmarks)) {
        emit failed(tr("Couldn't save the server to %1.").arg(bookmarksPath()));
        return;
    }
    refreshNetwork();
    emit changed();
}

void Places::disconnectServer(const QString &address, const QJSValue &then) {
    letGo(address, false, [then](bool done) mutable {
        if (then.isCallable())
            then.call({QJSValue(done)});
    });
}

void Places::forgetServerPassword(const QString &address, const QJSValue &then) {
    letGo(address, true, [then](bool done) mutable {
        if (then.isCallable())
            then.call({QJSValue(done)});
    });
}

void Places::letGo(const QString &address, bool forget, std::function<void(bool)> then) {
    QVariantMap kernel;
    for (const QVariant &row : m_network) {
        const QVariantMap server = row.toMap();
        if (!sameServer(server.value("address").toString(), address))
            continue;
        if (!server.value("mount").toString().isEmpty())
            leave(server.value("mount").toString());
        kernel = server.value("kernel").toMap();
    }
    // A share the kernel mounted keeps its password, when not remembered,
    // where GVfs does: forgotten the same way, at once.
    if (!kernel.isEmpty() && forget)
        m_remote.forgetPassword(address);
    // It's let go of through folio-cifs, once what it's doing for another
    // share is done; `then` once this is, with whether it was.
    if (!kernel.isEmpty())
        letGoOfKernel(address, kernel, forget, std::move(then));
    else if (then)
        m_remote.disconnect(address, forget, [then = std::move(then)] { then(true); });
    else
        m_remote.disconnect(address, forget);
}

void Places::letGoOfKernel(const QString &address, const QVariantMap &kernel, bool forget,
                           std::function<void(bool)> then) {
    // One at a time: when it's free again, a turn each, in order.
    const auto whenFree = [this](std::function<void()> next) {
        auto *once = new QObject(this);
        connect(&m_kernel, &KernelShares::busyChanged, once, [this, once, next] {
            if (m_kernel.busy())
                return;
            once->deleteLater();
            next();
        });
    };
    if (m_kernel.busy()) {
        whenFree([this, address, kernel, forget, then]() mutable {
            letGoOfKernel(address, kernel, forget, std::move(then));
        });
        return;
    }
    // Whatever fails from here until it's free again is this, as it's
    // the only thing going.
    auto *watch = new QObject(this);
    auto done = std::make_shared<bool>(true);
    connect(&m_kernel, &KernelShares::failed, watch, [done] { *done = false; });
    if (forget)
        m_kernel.forget(address, kernel);
    else
        m_kernel.disconnect(address, kernel);
    const auto report = [watch, done, then = std::move(then)] {
        watch->deleteLater();
        if (then)
            then(*done);
    };
    if (!m_kernel.busy())
        report();
    else
        whenFree(report);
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
    bool readable = false;
    QList<FolioBookmark> bookmarks = readBookmarks(&readable);
    if (!readable)
        return tr("Couldn't save the pin to %1.").arg(bookmarksPath());
    bookmarks << FolioBookmark{QString::fromUtf8(QUrl::fromLocalFile(clean).toEncoded()), clean, {}};
    if (!writeBookmarks(bookmarks))
        return tr("Couldn't save the pin to %1.").arg(bookmarksPath());
    refreshPinned();
    emit changed();
    return {};
}

void Places::unpin(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    bool readable = false;
    QList<FolioBookmark> bookmarks = readBookmarks(&readable);
    if (!readable) {
        emit failed(tr("Couldn't save the pin to %1.").arg(bookmarksPath()));
        return;
    }
    const int before = bookmarks.size();
    bookmarks.erase(std::remove_if(bookmarks.begin(), bookmarks.end(), [&](const FolioBookmark &entry) {
        return !entry.localPath.isEmpty() && entry.localPath == clean;
    }), bookmarks.end());
    if (bookmarks.size() == before)
        return;
    if (!writeBookmarks(bookmarks)) {
        emit failed(tr("Couldn't save the pin to %1.").arg(bookmarksPath()));
        return;
    }
    refreshPinned();
    emit changed();
}

bool Places::movePin(const QString &path, const QString &destination) {
    const QString fromPath = QDir::cleanPath(path);
    const QString toPath = QDir::cleanPath(destination);
    auto isPin = [&](const QString &candidate) {
        return !candidate.isEmpty() && !listedUnderHome(candidate, m_home, m_hidden)
               && QFileInfo(candidate).isDir();
    };
    if (fromPath == toPath || !isPin(fromPath) || !isPin(toPath))
        return false;

    bool readable = false;
    const QList<FolioBookmark> bookmarks = readBookmarks(&readable);
    if (!readable) {
        emit failed(tr("Couldn't save the pin order to %1.").arg(bookmarksPath()));
        return false;
    }
    QList<FolioBookmark> moved, kept;
    qsizetype fromFirst = -1, toFirst = -1, toInKept = -1;
    for (qsizetype i = 0; i < bookmarks.size(); ++i) {
        const QString &localPath = bookmarks[i].localPath;
        if (localPath == fromPath) {
            if (fromFirst < 0)
                fromFirst = i;
            moved << bookmarks[i];
        } else {
            if (localPath == toPath && toFirst < 0) {
                toFirst = i;
                toInKept = kept.size();
            }
            kept << bookmarks[i];
        }
    }
    if (fromFirst < 0 || toFirst < 0)
        return false;

    // Keep duplicate bookmarks for the moved pin together and place them
    // right before or after the destination's first entry, leaving untouched
    // bookmarks where they are.
    const qsizetype insertAt = fromFirst < toFirst ? toInKept + 1 : toInKept;
    QList<FolioBookmark> reordered;
    reordered.reserve(bookmarks.size());
    for (qsizetype i = 0; i < insertAt; ++i)
        reordered << kept[i];
    reordered << moved;
    for (qsizetype i = insertAt; i < kept.size(); ++i)
        reordered << kept[i];

    if (!writeBookmarks(reordered)) {
        emit failed(tr("Couldn't save the pin order to %1.").arg(bookmarksPath()));
        return false;
    }
    refreshPinned();
    emit changed();
    return true;
}

QVariantList Places::physicalDrives(const QList<Mount> &mounts) {
    QVariantList drives;
    QStringList seenDevices;
    auto hasDevice = [&](const QString &device) {
        return std::any_of(seenDevices.begin(), seenDevices.end(),
                           [&](const QString &d) { return sameDevice(d, device); });
    };
    for (const Mount &m : mounts) {
        if (m.root.isEmpty())
            continue;
        // Keep each mounted partition as a sidebar row. One UDisks drive
        // may have several mounted partitions; repeated mount points for
        // the same partition still collapse to one row.
        if (!isPhysicalMount(m.root, m.device, m.type) || hasDevice(m.device))
            continue;
        seenDevices << m.device;
        const QString name = m.label.isEmpty() ? QFileInfo(m.root).fileName() : m.label;
        // UDisks powers down a removable drive when possible, or ejects its
        // media. Otherwise it can still unmount its filesystems.
        const QString release = m.canEject ? "eject" : m.canUnmount ? "unmount" : "";
        drives << QVariantMap{{"name", name.isEmpty() ? m.root : name}, {"path", m.root}, {"icon", "drive"},
                              {"release", release}, {"free", m.free}, {"identity", m.identity},
                              {"disk", m.disk}, {"filesystem", m.filesystem}, {"volumeKey", m.volumeKey},
                              {"mounts", m.mounts}};
    }
    // Unmounted filesystems follow the mounted ones, deduplicated against
    // already-mounted partitions so a drive never appears twice during
    // mount/unmount transitions.
    QSet<QString> seenVolumes;
    for (const Mount &m : mounts) {
        if (!m.root.isEmpty() || m.filesystem.isEmpty() || !isBlockDevice(m.device)
            || hasDevice(m.device) || seenVolumes.contains(m.filesystem))
            continue;
        seenDevices << m.device;
        seenVolumes.insert(m.filesystem);
        const QString name = m.label.isEmpty() ? QFileInfo(m.device).fileName() : m.label;
        drives << QVariantMap{{"name", name}, {"path", QString()}, {"icon", "drive"}, {"release", QString()},
                              {"free", qint64(-1)}, {"identity", m.identity}, {"disk", m.disk},
                              {"volume", m.filesystem}, {"volumeKey", m.volumeKey}};
    }
    return drives;
}

QList<Places::Mount> Places::mountsForDisks(const QList<Disk> &disks, const QList<Mount> &mounted,
                                            const QString &systemDevice) {
    // Later entries in /proc/self/mountinfo cover earlier ones at the same path.
    QHash<QString, Mount> byRoot;
    for (const Mount &m : mounted)
        byRoot.insert(QDir::cleanPath(m.root), m);
    auto isMountedDevice = [&](const QString &device) {
        return std::any_of(mounted.begin(), mounted.end(),
                           [&](const Mount &m) { return sameDevice(m.device, device); });
    };

    QList<std::pair<QString, QString>> handled;
    auto markHandled = [&](const QStringList &roots, const QString &device) {
        for (const QString &r : roots)
            handled.append({QDir::cleanPath(r), device});
    };
    auto isHandled = [&](const QString &root, const QString &device) {
        return std::any_of(handled.begin(), handled.end(), [&](const auto &entry) {
            return entry.first == root && (entry.second.isEmpty() || sameDevice(entry.second, device));
        });
    };

    QList<Mount> mounts;
    QList<Mount> unmounted;
    for (const Disk &disk : disks) {
        // Fall back to whole-disk mount lists when a test constructs a Disk
        // directly without per-volume metadata.
        const bool hasVolumes = !disk.volumes.isEmpty();
        QList<Disk::Volume> volumes = disk.volumes;
        if (!hasVolumes && !disk.mounts.isEmpty()) {
            Disk::Volume fallback;
            fallback.block = disk.filesystems.value(0);
            fallback.label = disk.label;
            fallback.mounts = disk.mounts;
            volumes << fallback;
        }
        const bool diskHoldsSystem = Disks::holdsSystem(disk);
        if (disk.hintIgnore || disk.device.isEmpty() || (!hasVolumes && diskHoldsSystem)) {
            for (const Disk::Volume &volume : volumes)
                markHandled(volume.mounts, volume.device);
            markHandled(disk.mounts, {});
            continue;
        }
        // A disk that holds the system (e.g. a dual-boot NVMe) may still list
        // its non-system partitions, but can never be ejected as a whole.
        const bool ejectable = !diskHoldsSystem && (disk.canPowerOff || disk.ejectable);

        int unlabeledCount = 0;
        for (const Disk::Volume &volume : volumes) {
            if (!volume.hintIgnore && !isSystemVolume(volume, systemDevice) && volume.label.isEmpty())
                ++unlabeledCount;
        }

        for (const Disk::Volume &volume : volumes) {
            if (volume.hintIgnore || isSystemVolume(volume, systemDevice)) {
                markHandled(volume.mounts, volume.device);
                continue;
            }
            if (volume.mounts.isEmpty()) {
                if (volume.block.isEmpty() || !isBlockDevice(volume.device) || isMountedDevice(volume.device))
                    continue;
                QString label = volume.label;
                if (label.isEmpty() && unlabeledCount == 1) {
                    const QString hardware = Disks::name(disk);
                    if (!disk.model.isEmpty()
                        || (!disk.vendor.isEmpty() && hardware != QFileInfo(disk.device).fileName()
                            && hardware != disk.label))
                        label = hardware;
                }
                Mount entry{QString(), volume.device, volume.type, label};
                entry.identity = disk.identity;
                entry.disk = Disks::activityKey(disk);
                entry.filesystem = volume.block;
                entry.volumeKey = volumeKeyFor(volume);
                unmounted << entry;
                continue;
            }
            QStringList candidates = volume.mounts;
            // Shortest path first, so a partition mounted twice is listed at its top.
            std::sort(candidates.begin(), candidates.end(),
                      [](const QString &a, const QString &b) { return a.size() < b.size(); });
            for (const QString &rawRoot : candidates) {
                const QString root = QDir::cleanPath(rawRoot);
                const auto it = byRoot.constFind(root);
                if (it == byRoot.cend())
                    continue;
                Mount mount = it.value();
                mount.root = root;
                if (mount.device.isEmpty())
                    mount.device = volume.device.isEmpty() ? disk.device : volume.device;
                // Do not attach this disk's release action when another block
                // device is mounted on top of the same path.
                if (!volume.device.isEmpty() && !sameDevice(volume.device, mount.device))
                    continue;
                if (!isPhysicalMount(root, mount.device, mount.type))
                    continue;
                // Prefer this partition's own filesystem label. When unlabeled,
                // keep human-named mount points (like /mnt/archive) as their
                // folder name, and replace udisks's UUID automount folder with
                // the drive's model name.
                QString label = !volume.label.isEmpty() ? volume.label : mount.label;
                if (label.isEmpty() && !volume.uuid.isEmpty()
                    && QFileInfo(root).fileName().compare(volume.uuid, Qt::CaseInsensitive) == 0)
                    label = Disks::name(disk);
                mount.label = label;
                mount.canEject = ejectable;
                mount.canUnmount = !volume.block.isEmpty() || (!diskHoldsSystem && !disk.filesystems.isEmpty());
                mount.identity = disk.identity;
                mount.disk = Disks::activityKey(disk);
                mount.filesystem = volume.block;
                mount.volumeKey = volumeKeyFor(volume);
                mount.mounts = ejectable ? disk.mounts : volume.mounts;
                mounts << mount;
                markHandled(volume.mounts, mount.device);
                break;
            }
        }
    }

    // Keep eligible local block mounts without a UDisks drive association
    // (e.g. LVM logical volumes or mdraid data arrays) as navigation-only rows.
    QList<Mount> extra = mounted;
    std::sort(extra.begin(), extra.end(),
              [](const Mount &a, const Mount &b) { return a.root.size() < b.root.size(); });
    for (Mount mount : extra) {
        const QString root = QDir::cleanPath(mount.root);
        mount.root = root;
        const auto top = byRoot.constFind(root);
        if (top == byRoot.cend() || !sameDevice(top->device, mount.device))
            continue;
        if (!isPhysicalMount(root, mount.device, mount.type)
            || (!systemDevice.isEmpty() && sameDevice(mount.device, systemDevice))
            || isHandled(root, mount.device))
            continue;
        mount.canEject = false;
        mount.canUnmount = false;
        mount.identity.clear();
        mount.disk.clear();
        mount.filesystem.clear();
        mount.volumeKey.clear();
        mount.mounts.clear();
        mounts << mount;
    }
    mounts.append(unmounted);
    return mounts;
}

QList<Places::Mount> Places::readMounts() {
    const QList<Disk> disks = Disks::instance()->list();
    const QString systemDevice = QString::fromUtf8(QStorageInfo::root().device());

    // Resolve stacked mounts from the full mount table first, so a covering
    // non-physical mount (tmpfs, network share) hides the block device beneath
    // it without calling statvfs() on the covering mount.
    const auto volumes = QStorageInfo::mountedVolumes();
    QHash<QString, qsizetype> topmost;
    for (qsizetype i = 0; i < volumes.size(); ++i)
        topmost.insert(QDir::cleanPath(volumes.at(i).rootPath()), i);

    QList<Mount> mounted;
    for (qsizetype i = 0; i < volumes.size(); ++i) {
        const QStorageInfo &v = volumes.at(i);
        const QString root = QDir::cleanPath(v.rootPath());
        if (topmost.value(root) != i)
            continue;
        const QString device = QString::fromUtf8(v.device());
        const QString type = QString::fromUtf8(v.fileSystemType());
        // Skip pseudo, non-block and system mounts before calling
        // isReady()/bytesAvailable(), so a network filesystem cannot
        // hold up the sidebar.
        if (!isPhysicalMount(root, device, type) || !v.isValid() || !v.isReady())
            continue;
        Mount mount{root, device, type, v.name()};
        // A read-only medium (an installer image, a DVD) has nothing
        // free to speak of; it says nothing rather than "0 B free".
        mount.free = v.isReadOnly() ? -1 : v.bytesAvailable();
        mounted << mount;
    }
    return mountsForDisks(disks, mounted, systemDevice);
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
    const QVariantList devices = physicalDrives(mounts);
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

void Places::eject(const QString &path, const QString &expectedIdentity) {
    QVariantMap drive;
    for (const QVariant &d : m_devices) {
        if (d.toMap().value("path").toString() == path) {
            drive = d.toMap();
            break;
        }
    }
    const QString release = drive.value("release").toString();
    const QString identity = drive.value("identity").toString();
    if (release.isEmpty() || identity.isEmpty() || identity != expectedIdentity
        || m_releasingRoots.contains(path) || m_releasingIdentities.contains(identity))
        return;
    const bool ejecting = release == "eject";
    const QString name = drive.value("name").toString();
    const QString selectedFilesystem = drive.value("filesystem").toString();
    const bool mountingDisk = std::any_of(m_mounting.cbegin(), m_mounting.cend(),
                                          [&](const MountingEntry &e) { return e.identity == identity; });
    if (ejecting ? mountingDisk : m_mounting.contains(selectedFilesystem))
        return;
    const QStringList roots = drive.value("mounts").toStringList().isEmpty() ? QStringList{path}
                                                                             : drive.value("mounts").toStringList();
    if (ejecting && std::any_of(roots.begin(), roots.end(), [&](const QString &r) { return m_releasingRoots.contains(r); }))
        return;
    for (const QString &root : roots)
        leave(root);
    if (ejecting)
        m_releasingIdentities.insert(identity);
    else
        m_releasingRoots.insert(path);

    const auto disks = Disks::instance();
    auto *watcher = new QFutureWatcher<QString>(this);
    // Keep the app alive until the release finishes, dropped on the UI thread.
    auto running = std::make_shared<QEventLoopLocker>();
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, path, identity, name, ejecting, running] {
        Q_UNUSED(running);
        const QString error = watcher->result();
        watcher->deleteLater();
        if (ejecting)
            m_releasingIdentities.remove(identity);
        else
            m_releasingRoots.remove(path);
        refresh();
        if (!error.isEmpty())
            emit failed(ejecting ? tr("Couldn't eject %1: %2").arg(name, error)
                                 : tr("Couldn't unmount %1: %2").arg(name, error));
    });
    watcher->setFuture(QtConcurrent::run([disks, path, identity, selectedFilesystem, ejecting] {
        auto currentDisk = [&](bool forbidSystem) -> std::optional<Disk> {
            const std::optional<Disk> fresh = disks->diskWithId(identity);
            if (!fresh || (forbidSystem && Disks::holdsSystem(*fresh)))
                return std::nullopt;
            return fresh;
        };
        const std::optional<Disk> disk = currentDisk(ejecting);
        if (!disk)
            return Places::tr("The drive was changed or removed.");
        if (ejecting) {
            // Unmount nested children before their parent mount points, and
            // re-verify identity and system-disk status before each step.
            QStringList filesystems = disk->filesystems;
            if (!disk->volumes.isEmpty()) {
                QHash<QString, qsizetype> depth;
                for (const Disk::Volume &v : disk->volumes) {
                    qsizetype longest = 0;
                    for (const QString &m : v.mounts)
                        longest = std::max(longest, QDir::cleanPath(m).size());
                    depth.insert(v.block, longest);
                }
                std::stable_sort(filesystems.begin(), filesystems.end(),
                                 [&](const QString &a, const QString &b) { return depth.value(a) > depth.value(b); });
            }
            for (qsizetype i = 0; i < filesystems.size(); ++i) {
                const QString &filesystem = filesystems.at(i);
                if (i > 0) {
                    const std::optional<Disk> fresh = currentDisk(true);
                    if (!fresh)
                        return Places::tr("The drive was changed or removed.");
                    if (!fresh->filesystems.contains(filesystem))
                        continue;
                }
                if (const QString error = disks->unmount(filesystem); !error.isEmpty())
                    return error;
            }
            for (const QString &encrypted : disk->unlocked) {
                const std::optional<Disk> fresh = currentDisk(true);
                if (!fresh)
                    return Places::tr("The drive was changed or removed.");
                if (!fresh->unlocked.contains(encrypted))
                    continue;
                if (const QString error = disks->lock(encrypted); !error.isEmpty())
                    return error;
            }
            const std::optional<Disk> ready = currentDisk(true);
            if (!ready)
                return Places::tr("The drive was changed or removed.");
            return disks->eject(*ready);
        }
        // Unmount only the filesystem selected by this row (never sibling
        // partitions on the same non-ejectable disk, and never a system mount).
        const QString clean = QDir::cleanPath(path);
        for (const Disk::Volume &volume : disk->volumes) {
            if (!selectedFilesystem.isEmpty() && volume.block != selectedFilesystem)
                continue;
            const bool matches = std::any_of(volume.mounts.begin(), volume.mounts.end(),
                                             [&](const QString &m) { return QDir::cleanPath(m) == clean; });
            if (matches && !volume.block.isEmpty()) {
                if (isSystemVolume(volume, {}))
                    return Places::tr("The drive was changed or removed.");
                return disks->unmount(volume.block);
            }
        }
        if (disk->volumes.isEmpty()) {
            if (Disks::holdsSystem(*disk))
                return Places::tr("The drive was changed or removed.");
            if (!selectedFilesystem.isEmpty() && disk->filesystems.contains(selectedFilesystem))
                return disks->unmount(selectedFilesystem);
            for (qsizetype i = 0; i < disk->mounts.size() && i < disk->filesystems.size(); ++i)
                if (QDir::cleanPath(disk->mounts.at(i)) == clean)
                    return disks->unmount(disk->filesystems.at(i));
            if (disk->filesystems.size() == 1)
                return disks->unmount(disk->filesystems.first());
        }
        return QString();
    }));
}

QVariantMap Places::mounting() const {
    QVariantMap map;
    for (auto it = m_mounting.cbegin(); it != m_mounting.cend(); ++it)
        map.insert(it.key(), QVariantMap{{"identity", it.value().identity}, {"volumeKey", it.value().volumeKey}});
    return map;
}

void Places::mount(const QString &volume, const QString &expectedIdentity, const QString &expectedVolumeKey) {
    if (volume.isEmpty())
        return;
    if (m_mounting.contains(volume)) {
        // Join an in-flight mount only for the same disk and filesystem; a
        // stale menu for a replaced disk or reused dm-N resolves empty.
        const MountingEntry active = m_mounting.value(volume);
        const bool sameIdentity = expectedIdentity.isEmpty() || active.identity == expectedIdentity;
        const bool sameVolume = expectedVolumeKey.isEmpty() || active.volumeKey == expectedVolumeKey;
        if (!sameIdentity || !sameVolume)
            emit mounted(volume, {}, expectedIdentity, expectedVolumeKey);
        return;
    }

    QVariantMap drive;
    QString alreadyAt;
    QString alreadyIdentity;
    QString alreadyVolumeKey;
    bool replaced = false;
    for (const QVariant &d : m_devices) {
        const QVariantMap row = d.toMap();
        if (row.value("volume").toString() == volume) {
            drive = row;
            break;
        }
        if (row.value("filesystem").toString() == volume && !row.value("path").toString().isEmpty()) {
            const QString rowIdentity = row.value("identity").toString();
            const QString rowVolumeKey = row.value("volumeKey").toString();
            const bool sameIdentity = expectedIdentity.isEmpty() || rowIdentity == expectedIdentity;
            const bool sameVolume = expectedVolumeKey.isEmpty() || rowVolumeKey == expectedVolumeKey;
            if (sameIdentity && sameVolume) {
                alreadyAt = row.value("path").toString();
                alreadyIdentity = rowIdentity;
                alreadyVolumeKey = rowVolumeKey;
            } else {
                replaced = true;
            }
        }
    }
    if (drive.isEmpty()) {
        if (!alreadyAt.isEmpty()) {
            emit mounted(volume, alreadyAt, expectedIdentity.isEmpty() ? alreadyIdentity : expectedIdentity,
                         expectedVolumeKey.isEmpty() ? alreadyVolumeKey : expectedVolumeKey);
            return;
        }
        if (replaced) {
            emit mounted(volume, {}, expectedIdentity, expectedVolumeKey);
            return;
        }
        emit failed(tr("%1 is no longer there.").arg(QFileInfo(volume).fileName()));
        emit mounted(volume, {}, expectedIdentity, expectedVolumeKey);
        refresh();
        return;
    }

    const QString identity = drive.value("identity").toString();
    const QString volumeKey = drive.value("volumeKey").toString();
    const QString activityKey = drive.value("disk").toString().isEmpty() ? identity : drive.value("disk").toString();
    const QString name = drive.value("name").toString().isEmpty()
                             ? QFileInfo(volume).fileName()
                             : drive.value("name").toString();
    if (identity.isEmpty()
        || (!expectedIdentity.isEmpty() && identity != expectedIdentity)
        || (!expectedVolumeKey.isEmpty() && volumeKey != expectedVolumeKey)
        || m_releasingIdentities.contains(identity)) {
        emit mounted(volume, {}, expectedIdentity.isEmpty() ? identity : expectedIdentity,
                     expectedVolumeKey.isEmpty() ? volumeKey : expectedVolumeKey);
        return;
    }

    // Serialize against exclusive disk writes (format / burn) on the same
    // physical disk using a whole-disk key that survives formatting.
    auto hold = std::make_shared<Disks::Hold>(Disks::acquire(activityKey, Disks::Activity::Mount));
    if (!*hold) {
        emit failed(tr("Couldn't mount %1: %2").arg(name, Disks::tr("Something is still using it.")));
        emit mounted(volume, {}, identity, volumeKey);
        return;
    }

    m_mounting.insert(volume, {identity, volumeKey});
    emit mountingChanged();

    struct MountResult {
        QString root;
        QString error;
    };

    const auto disks = Disks::instance();
    auto *watcher = new QFutureWatcher<MountResult>(this);
    // Keep the app alive until the mount finishes, dropped on the UI thread.
    auto running = std::make_shared<QEventLoopLocker>();
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, volume, identity, volumeKey, name, running, hold] {
        Q_UNUSED(running);
        Q_UNUSED(hold);
        const MountResult result = watcher->result();
        watcher->deleteLater();
        m_mounting.remove(volume);
        emit mountingChanged();
        refresh();
        if (!result.error.isEmpty()) {
            emit failed(tr("Couldn't mount %1: %2").arg(name, result.error));
            emit mounted(volume, {}, identity, volumeKey);
        } else {
            emit mounted(volume, result.root, identity, volumeKey);
        }
    });

    watcher->setFuture(QtConcurrent::run([disks, volume, identity, volumeKey]() -> MountResult {
        auto findVolume = [&](const Disk &disk) -> std::optional<Disk::Volume> {
            for (const Disk::Volume &v : disk.volumes)
                if (v.block == volume && (volumeKey.isEmpty() || volumeKeyFor(v) == volumeKey))
                    return v;
            return std::nullopt;
        };

        const std::optional<Disk> disk = disks->diskWithId(identity);
        if (!disk || disk->hintIgnore)
            return {{}, Places::tr("The drive was changed or removed.")};
        const std::optional<Disk::Volume> vol = findVolume(*disk);
        if (!vol || vol->hintIgnore)
            return {{}, Places::tr("The drive was changed or removed.")};
        // Already mounted since the last sidebar refresh: open it directly.
        if (!vol->mounts.isEmpty())
            return {shortestMount(vol->mounts), {}};

        QString mountPoint;
        if (const QString error = disks->mount(volume, &mountPoint); !error.isEmpty())
            return {{}, error};
        mountPoint = mountPoint.isEmpty() ? QString() : QDir::cleanPath(mountPoint);
        // If udisks answered AlreadyMounted without a path (or a fake didn't
        // populate mountPoint directly), read back where the volume landed.
        if (mountPoint.isEmpty()) {
            if (const std::optional<Disk> after = disks->diskWithId(identity)) {
                if (const std::optional<Disk::Volume> mountedVol = findVolume(*after))
                    mountPoint = shortestMount(mountedVol->mounts);
            }
        }
        return {mountPoint, {}};
    }));
}
