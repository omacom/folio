#include "inspection.h"

#include "foldermodel.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHash>
#include <QMimeDatabase>
#include <QPromise>
#include <QSet>
#include <QThreadPool>
#include <QtConcurrent>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <optional>
#include <vector>

Inspection::Inspection(QObject *parent) : QObject(parent) {}

Inspection::~Inspection() {
    if (m_stop)
        *m_stop = true;
}

QString Inspection::octal(uint mode) {
    return QStringLiteral("%1").arg(mode & 07777, 4, 8, QLatin1Char('0'));
}

// As ls writes them, as the details column does: read, write and run for
// the owner, the group and everyone, with the setuid, setgid and sticky
// bits in the run places.
QString Inspection::symbolic(uint mode) {
    const auto run = [mode](uint x, uint special, char set, char setOnly) {
        return mode & special ? (mode & x ? set : setOnly) : (mode & x ? 'x' : '-');
    };
    const char text[] = {mode & S_IRUSR ? 'r' : '-', mode & S_IWUSR ? 'w' : '-', run(S_IXUSR, S_ISUID, 's', 'S'),
                         mode & S_IRGRP ? 'r' : '-', mode & S_IWGRP ? 'w' : '-', run(S_IXGRP, S_ISGID, 's', 'S'),
                         mode & S_IROTH ? 'r' : '-', mode & S_IWOTH ? 'w' : '-', run(S_IXOTH, S_ISVTX, 't', 'T'), 0};
    return QString::fromLatin1(text);
}

static QString userName(uid_t uid) {
    struct passwd entry{}, *found = nullptr;
    char buffer[4096];
    if (::getpwuid_r(uid, &entry, buffer, sizeof buffer, &found) == 0 && found)
        return QString::fromLocal8Bit(found->pw_name);
    return QString::number(uid);
}

static QString groupName(gid_t gid) {
    struct group entry{}, *found = nullptr;
    char buffer[4096];
    if (::getgrgid_r(gid, &entry, buffer, sizeof buffer, &found) == 0 && found)
        return QString::fromLocal8Bit(found->gr_name);
    return QString::number(gid);
}

static QDateTime stamp(const struct statx_timestamp &t) {
    return QDateTime::fromMSecsSinceEpoch(t.tv_sec * 1000LL + t.tv_nsec / 1000000LL);
}

QVariantMap Inspection::read(const QString &path) {
    QVariantMap facts;
    facts.insert("path", path);
    const QFileInfo info(path);
    facts.insert("name", info.fileName());
    facts.insert("location", info.absolutePath());
    const QByteArray encoded = QFile::encodeName(path);
    const unsigned wanted = STATX_TYPE | STATX_MODE | STATX_UID | STATX_GID | STATX_SIZE | STATX_ATIME
                            | STATX_MTIME | STATX_CTIME | STATX_BTIME;

    // A link is described by what it leads to, as the details column does,
    // and says where that is; one that leads nowhere by itself.
    struct statx link{};
    if (::statx(AT_FDCWD, encoded.constData(), AT_SYMLINK_NOFOLLOW, STATX_TYPE, &link) != 0) {
        facts.insert("missing", true);
        return facts;
    }
    if (S_ISLNK(link.stx_mode)) {
        facts.insert("isLink", true);
        facts.insert("linkTarget", info.symLinkTarget().isEmpty() ? info.readSymLink() : info.symLinkTarget());
    }
    struct statx stx{};
    if (::statx(AT_FDCWD, encoded.constData(), 0, wanted, &stx) != 0) {
        if (::statx(AT_FDCWD, encoded.constData(), AT_SYMLINK_NOFOLLOW, wanted, &stx) != 0)
            return facts;
        facts.insert("brokenLink", true);
    }
    const bool isDir = S_ISDIR(stx.stx_mode);
    facts.insert("isDir", isDir);
    facts.insert("mime", facts.value("brokenLink").toBool() ? QStringLiteral("inode/symlink")
                         : isDir ? QStringLiteral("inode/directory")
                                 : QMimeDatabase().mimeTypeForFile(path).name());
    // Its kind, for the icon the folder's views give it.
    facts.insert("kind", isDir ? QStringLiteral("folder")
                               : FolderModel::kindForMime(facts.value("mime").toString(), info.suffix().toLower()));
    if (!isDir)
        facts.insert("size", qint64(stx.stx_size));
    if (stx.stx_mask & STATX_MODE) {
        facts.insert("permissions", symbolic(stx.stx_mode));
        facts.insert("octal", octal(stx.stx_mode));
        facts.insert("mode", int(stx.stx_mode & 07777));
    }
    if (stx.stx_mask & STATX_UID)
        facts.insert("owner", userName(stx.stx_uid));
    if (stx.stx_mask & STATX_GID)
        facts.insert("group", groupName(stx.stx_gid));
    if (stx.stx_mask & STATX_BTIME)
        facts.insert("created", stamp(stx.stx_btime));
    if (stx.stx_mask & STATX_MTIME)
        facts.insert("modified", stamp(stx.stx_mtime));
    if (stx.stx_mask & STATX_ATIME)
        facts.insert("accessed", stamp(stx.stx_atime));
    // Whether the files in it, or it, could be changed by whoever's looking,
    // and who may use it, by whoever owns it.
    facts.insert("writable", ::access(encoded.constData(), W_OK) == 0);
    if (stx.stx_mask & STATX_UID)
        facts.insert("yours", stx.stx_uid == ::geteuid());
    return facts;
}

QVariantMap Inspection::readMode(const QString &path) {
    QVariantMap facts;
    const QByteArray encoded = QFile::encodeName(path);
    const unsigned wanted = STATX_MODE | STATX_UID | STATX_GID;
    struct statx stx{};
    if (::statx(AT_FDCWD, encoded.constData(), 0, wanted, &stx) != 0
        && ::statx(AT_FDCWD, encoded.constData(), AT_SYMLINK_NOFOLLOW, wanted, &stx) != 0)
        return facts;
    if (stx.stx_mask & STATX_MODE) {
        facts.insert("permissions", symbolic(stx.stx_mode));
        facts.insert("octal", octal(stx.stx_mode));
        facts.insert("mode", int(stx.stx_mode & 07777));
    }
    if (stx.stx_mask & STATX_UID) {
        facts.insert("owner", userName(stx.stx_uid));
        facts.insert("yours", stx.stx_uid == ::geteuid());
    }
    if (stx.stx_mask & STATX_GID)
        facts.insert("group", groupName(stx.stx_gid));
    return facts;
}

void Inspection::rereadMode() {
    if (m_paths.size() != 1)
        return;
    const QString path = m_paths.first();
    const int reading = ++m_modeReads;
    auto *watcher = new QFutureWatcher<QVariantMap>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, path, reading] {
        watcher->deleteLater();
        // Another item by now, or a later reading on its way.
        if (reading != m_modeReads || m_paths != QStringList{path})
            return;
        const QVariantMap now = watcher->result();
        for (const char *key : {"mode", "permissions", "octal", "owner", "group", "yours"}) {
            if (now.contains(key))
                m_facts.insert(key, now.value(key));
            else
                m_facts.remove(key);
        }
        emit factsChanged();
        emit modeReread();
    });
    // A thread of its own, as the count has: one stuck on a mount that
    // stopped answering holds up nothing else.
    static QThreadPool *const modes = [] {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(1);
        return pool;
    }();
    watcher->setFuture(QtConcurrent::run(modes, &Inspection::readMode, path));
}

namespace {
// Where an item is: its drive, and the mount it's on (0 where the kernel
// doesn't say, before Linux 5.8). An item that can't be read where it
// leads is placed by itself, as a link that leads nowhere is.
struct Place {
    dev_t drive = 0;
    quint64 mount = 0;
    bool operator==(const Place &other) const { return drive == other.drive && mount == other.mount; }
    bool operator!=(const Place &other) const { return !(*this == other); }
};

std::optional<Place> placeOf(int dirfd, const char *name, int flags) {
    struct statx sx{};
    if (::statx(dirfd, name, flags, STATX_MNT_ID, &sx) != 0
        && (flags & AT_SYMLINK_NOFOLLOW || ::statx(dirfd, name, flags | AT_SYMLINK_NOFOLLOW, STATX_MNT_ID, &sx) != 0))
        return std::nullopt;
    return Place{dev_t(makedev(sx.stx_dev_major, sx.stx_dev_minor)),
                 sx.stx_mask & STATX_MNT_ID ? quint64(sx.stx_mnt_id) : 0};
}
} // namespace

Inspection::Totals Inspection::measure(const QStringList &paths, const std::atomic<bool> &stop,
                                       const std::function<void(const Totals &)> &report) {
    Totals totals;
    // A file linked in twice (hard links) takes its room once.
    QSet<QPair<dev_t, ino_t>> seen;
    QElapsedTimer clock;
    clock.start();
    const auto add = [&](const struct stat &st, bool counted) {
        if (S_ISDIR(st.st_mode)) {
            if (counted)
                ++totals.folders;
            totals.onDisk += qint64(st.st_blocks) * 512;
            return;
        }
        if (counted)
            ++totals.files;
        if (st.st_nlink > 1) {
            const auto key = qMakePair(st.st_dev, st.st_ino);
            if (seen.contains(key))
                return;
            seen.insert(key);
        }
        totals.bytes += st.st_size;
        totals.onDisk += qint64(st.st_blocks) * 512;
    };

    // An item inside another one asked about (a folder and a file in it,
    // both found by a search) is counted with that one, not again, but only
    // when that one's count reaches it: not past a drive mounted between
    // them. Compared where links lead, as that's what's counted, each item
    // against the folders above it, so a long selection stays quick.
    QStringList where;
    QSet<QString> asked;
    for (const QString &path : paths) {
        if (stop)
            return totals;
        const QString real = QFileInfo(path).canonicalFilePath();
        where.append(real.isEmpty() ? QFileInfo(path).absoluteFilePath() : real);
        asked.insert(where.last());
    }
    // Each folder's drive and the mount it's on, read once however many
    // items are in it: a bind mount is on the drive of the folder it's in,
    // and the count stops at it all the same, so neither is crossed here.
    QHash<QString, Place> drives;
    const auto driveOf = [&](const QString &folder) -> std::optional<Place> {
        const auto known = drives.constFind(folder);
        if (known != drives.cend())
            return *known;
        // A link that leads nowhere is on the drive it's written on.
        const QByteArray encoded = QFile::encodeName(folder);
        const std::optional<Place> place = placeOf(AT_FDCWD, encoded.constData(), 0);
        if (place)
            drives.insert(folder, *place);
        return place;
    };
    QStringList tops;
    QSet<QString> taken;
    for (qsizetype i = 0; i < paths.size(); ++i) {
        if (stop)
            return totals;
        // The same item twice counts once.
        if (taken.contains(where[i]))
            continue;
        taken.insert(where[i]);
        // Up through the folders above it while they're all on the drive
        // of the folder it's in: a count started in any of them goes down
        // through the rest to it.
        bool reached = false;
        QString folder = where[i];
        const std::optional<Place> drive = driveOf(QFileInfo(folder).path());
        // A drive's own top folder is listed in the folder it's mounted
        // on, but a count there doesn't go into it.
        const bool mounted = driveOf(folder) != drive;
        while (drive && !mounted && folder != QStringLiteral("/") && !reached) {
            folder = QFileInfo(folder).path();
            if (driveOf(folder) != drive)
                break;
            reached = asked.contains(folder);
        }
        if (!reached)
            tops.append(paths[i]);
    }

    for (const QString &path : tops) {
        if (stop)
            break;
        const QByteArray top = QFile::encodeName(path);
        // An item asked about is counted as what it leads to, as Properties
        // describes it, a link to a folder with all it holds; a link that
        // leads nowhere as itself. Links inside are never followed.
        struct stat st{};
        if (::stat(top.constData(), &st) != 0 && ::lstat(top.constData(), &st) != 0) {
            ++totals.unreadable;
            continue;
        }
        // One folder asked about is what holds the rest, not one of them.
        add(st, tops.size() > 1 || !S_ISDIR(st.st_mode));
        if (!S_ISDIR(st.st_mode))
            continue;
        const dev_t drive = st.st_dev;
        // A bind mount is on the same drive as the folder it's mounted in,
        // so the drive alone doesn't stop the count at it; the mount it's
        // on does. And each folder once: a bind mount of a folder above
        // would lead back into it again and again.
        const std::optional<Place> start = placeOf(AT_FDCWD, top.constData(), 0);
        const quint64 mount = start ? start->mount : 0;
        QSet<QPair<dev_t, ino_t>> visited{qMakePair(st.st_dev, st.st_ino)};
        std::vector<QByteArray> folders{top};
        while (!folders.empty() && !stop) {
            const QByteArray folder = std::move(folders.back());
            folders.pop_back();
            DIR *dir = ::opendir(folder.constData());
            if (!dir) {
                ++totals.unreadable;
                continue;
            }
            const int fd = ::dirfd(dir);
            while (const dirent *entry = ::readdir(dir)) {
                if (stop)
                    break;
                const char *name = entry->d_name;
                if (name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0)))
                    continue;
                struct stat child{};
                if (::fstatat(fd, name, &child, AT_SYMLINK_NOFOLLOW) != 0) {
                    ++totals.unreadable;
                    continue;
                }
                add(child, true);
                if (S_ISDIR(child.st_mode) && child.st_dev == drive
                    && (!mount || [&] {
                           const std::optional<Place> place = placeOf(fd, name, AT_SYMLINK_NOFOLLOW);
                           return place && place->mount == mount;
                       }())
                    && !visited.contains(qMakePair(child.st_dev, child.st_ino))) {
                    visited.insert(qMakePair(child.st_dev, child.st_ino));
                    folders.push_back(folder + '/' + name);
                }
                // Within a folder too, so a big or slow one shows it's
                // getting somewhere.
                if (report && clock.elapsed() >= 150) {
                    report(totals);
                    clock.restart();
                }
            }
            ::closedir(dir);
        }
    }
    return totals;
}

void Inspection::setMeasuring(bool measuring) {
    if (measuring == m_measuring)
        return;
    m_measuring = measuring;
    emit measuringChanged();
}

void Inspection::apply(const Totals &totals, bool done) {
    m_facts.insert("bytes", totals.bytes);
    m_facts.insert("onDisk", totals.onDisk);
    m_facts.insert("files", totals.files);
    m_facts.insert("folders", totals.folders);
    m_facts.insert("unreadable", totals.unreadable);
    m_facts.insert("measured", done);
    emit factsChanged();
    if (done)
        setMeasuring(false);
}

void Inspection::setPaths(const QStringList &paths) {
    if (paths == m_paths)
        return;
    m_paths = paths;
    if (m_stop)
        *m_stop = true;
    m_stop = std::make_shared<std::atomic<bool>>(false);
    m_facts = {{"count", int(paths.size())}};
    emit pathsChanged();
    emit factsChanged();
    if (paths.isEmpty()) {
        setMeasuring(false);
        return;
    }
    setMeasuring(true);

    // What's read of the items first, then the totals as they grow, each a
    // result of its own: a stopped count's results never arrive, as its
    // watcher goes with the next one.
    struct Step {
        QVariantMap facts;
        Totals totals;
        bool done = false;
    };
    // A thread or two of their own: a count stuck on a mount that stopped
    // answering never holds up listing folders, and is never waited for on
    // quitting.
    static QThreadPool *const counting = [] {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(2);
        return pool;
    }();
    auto *watcher = new QFutureWatcher<Step>(this);
    connect(this, &Inspection::pathsChanged, watcher, &QObject::deleteLater);
    connect(watcher, &QFutureWatcherBase::resultReadyAt, this, [this, watcher](int index) {
        const Step step = watcher->resultAt(index);
        if (!step.facts.isEmpty()) {
            m_facts.insert(step.facts);
            emit factsChanged();
            return;
        }
        apply(step.totals, step.done);
    });
    connect(watcher, &QFutureWatcherBase::finished, watcher, &QObject::deleteLater);
    watcher->setFuture(QtConcurrent::run(counting, [paths, stop = m_stop](QPromise<Step> &promise) {
        QVariantMap facts;
        if (paths.size() == 1) {
            facts = read(paths.first());
        } else {
            // Several share a location only when they're all in one folder.
            QString location = QFileInfo(paths.first()).absolutePath();
            for (const QString &path : paths)
                if (QFileInfo(path).absolutePath() != location)
                    location.clear();
            facts.insert("location", location);
        }
        facts.insert("count", int(paths.size()));
        promise.addResult(Step{facts, {}, false});
        const Totals totals = measure(paths, *stop, [&](const Totals &sofar) {
            promise.addResult(Step{{}, sofar, false});
        });
        if (!*stop)
            promise.addResult(Step{{}, totals, true});
    }));
}
