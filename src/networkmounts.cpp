#include "networkmounts.h"

#include <QDir>
#include <QFile>
#include <QSet>

#include <algorithm>
#include <climits>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <unistd.h>

namespace NetworkMounts {

namespace {

// Decodes the table's octal escapes (\040 for a space, \134 for a
// backslash) in one pass, so an escaped backslash is never decoded twice.
QString unescape(const QByteArray &raw) {
    QByteArray out;
    out.reserve(raw.size());
    for (qsizetype i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 3 < raw.size() && raw[i + 1] >= '0' && raw[i + 1] <= '3'
            && raw[i + 2] >= '0' && raw[i + 2] <= '7' && raw[i + 3] >= '0' && raw[i + 3] <= '7') {
            out.append(char((raw[i + 1] - '0') * 64 + (raw[i + 2] - '0') * 8 + (raw[i + 3] - '0')));
            i += 3;
            continue;
        }
        out.append(raw[i]);
    }
    return QString::fromUtf8(out);
}

struct Table {
    std::mutex mutex;
    QString file = QStringLiteral("/proc/self/mountinfo");
    // Kept open: the kernel flags it (POLLPRI) when anything is mounted or
    // unmounted, so the table is read again only then.
    int fd = -1;
    bool read = false;
    QList<Mount> mounts;
};

Table &table() {
    static Table t;
    return t;
}

// Whether the table must be read (again). A file that isn't the kernel's
// never flags a change, so a test's is read every time.
bool stale(Table &t) {
    if (!t.read || t.fd < 0 || t.file != QLatin1String("/proc/self/mountinfo"))
        return true;
    pollfd watch{t.fd, POLLPRI, 0};
    return ::poll(&watch, 1, 0) > 0 && (watch.revents & (POLLPRI | POLLERR));
}

void reread(Table &t) {
    if (t.fd < 0)
        t.fd = ::open(QFile::encodeName(t.file).constData(), O_RDONLY | O_CLOEXEC);
    QByteArray text;
    if (t.fd >= 0 && ::lseek(t.fd, 0, SEEK_SET) == 0) {
        char buffer[16384];
        ssize_t n;
        while ((n = ::read(t.fd, buffer, sizeof buffer)) > 0)
            text.append(buffer, n);
    }
    t.mounts = parse(text);
    t.read = true;
}

// As many links as the kernel follows in one path before giving up (ELOOP).
constexpr int maxLinks = 40;

// Whether `path`, its links followed, ends up on a network mount. Each
// part is checked against the table before its link (if any) is read, so
// only links on local disks are read, and readlink() reads the link
// itself, never what it points to. A part on a share is taken as it is,
// so a local disk mounted deeper inside the share still counts as local;
// the deepest mount holding where the path ends decides. A chain too long
// to follow counts as remote, since where it ends can't be told.
bool reachesNetwork(const QList<Mount> &mounts, const QString &path) {
    if (contains(mounts, path))
        return true;
    // Split as given: tidying `link/..` away as text first would skip the
    // link, which may lead onto a share. The walk below takes `..` in order.
    QStringList todo = path.split('/', Qt::SkipEmptyParts);
    std::reverse(todo.begin(), todo.end());
    // The part followed so far, with no links left in it; empty is the root.
    QString done;
    int links = 0;
    // Whether `done` holds a part on a share whose link, if it is one, wasn't
    // read: going up from there can't be told as text, so it counts as remote.
    bool unread = false;
    while (!todo.isEmpty()) {
        const QString part = todo.takeLast();
        if (part == QLatin1String("."))
            continue;
        // Links are already gone from `done`, so going up is plain text.
        if (part == QLatin1String("..")) {
            if (unread)
                return true;
            done.truncate(qMax(0, done.lastIndexOf('/')));
            continue;
        }
        const QString next = done + '/' + part;
        if (contains(mounts, next)) {
            done = next;
            unread = true;
            continue;
        }
        // On a local disk again (one mounted inside a share), where going up
        // from here leads is known.
        unread = false;
        char target[PATH_MAX];
        const ssize_t n = ::readlink(QFile::encodeName(next).constData(), target, sizeof target);
        if (n <= 0) {
            done = next;
            continue;
        }
        if (++links > maxLinks || n == ssize_t(sizeof target))
            return true;
        const QString to = QFile::decodeName(QByteArray(target, n));
        // A relative target goes on from the link's own folder.
        if (to.startsWith('/')) {
            done.clear();
            unread = false;
        }
        const QStringList parts = to.split('/', Qt::SkipEmptyParts);
        for (auto it = parts.crbegin(); it != parts.crend(); ++it)
            todo << *it;
    }
    return contains(mounts, done.isEmpty() ? QStringLiteral("/") : done);
}

} // namespace

bool isNetworkType(const QString &type) {
    static const QSet<QString> remote{
        // In the kernel.
        "nfs", "nfs4", "cifs", "smb3", "smbfs", "ncpfs", "9p", "ceph", "afs", "coda", "lustre", "orangefs",
        "davfs",
        // Through FUSE: GVfs (SFTP, SMB, FTP, WebDAV, phones), sshfs, rclone, cloud buckets.
        "fuse.gvfsd-fuse", "fuse.sshfs", "fuse.rclone", "fuse.curlftpfs", "fuse.smbnetfs", "fuse.s3fs",
        "fuse.gcsfuse", "fuse.goofys", "fuse.blobfuse2", "fuse.juicefs", "fuse.glusterfs", "fuse.ceph-fuse",
        "fuse.kio-fuse", "fuse.onedriver"};
    return remote.contains(type);
}

QList<Mount> parse(const QByteArray &mountInfo) {
    QList<Mount> mounts;
    for (const QByteArray &line : mountInfo.split('\n')) {
        // id parent major:minor root mount-point options [optional...] - type source super-options
        const QList<QByteArray> fields = line.split(' ');
        const qsizetype dash = fields.indexOf(QByteArray("-"), 6);
        if (fields.size() < 10 || dash < 0 || dash + 1 >= fields.size())
            continue;
        const QString root = unescape(fields.at(4));
        if (!root.startsWith('/'))
            continue;
        mounts << Mount{QDir::cleanPath(root), isNetworkType(unescape(fields.at(dash + 1)))};
    }
    return mounts;
}

bool contains(const QList<Mount> &mounts, const QString &path) {
    const QString clean = QDir::cleanPath(path);
    qsizetype deepest = -1;
    bool network = false;
    // Later lines are mounted over earlier ones at the same point.
    for (const Mount &m : mounts) {
        const bool holds = clean == m.root || m.root == QLatin1String("/")
                           || clean.startsWith(m.root + QLatin1Char('/'));
        if (holds && m.root.size() >= deepest) {
            deepest = m.root.size();
            network = m.network;
        }
    }
    return network;
}

bool contains(const QString &path) {
    if (!path.startsWith('/'))
        return false;
    QList<Mount> mounts;
    {
        Table &t = table();
        std::lock_guard lock(t.mutex);
        if (stale(t))
            reread(t);
        mounts = t.mounts;
    }
    // Links are read outside the lock: a slow disk holds up this check alone.
    return reachesNetwork(mounts, path);
}

void useTable(const QString &file) {
    Table &t = table();
    std::lock_guard lock(t.mutex);
    if (t.fd >= 0)
        ::close(t.fd);
    t.fd = -1;
    t.read = false;
    t.file = file.isEmpty() ? QStringLiteral("/proc/self/mountinfo") : file;
}

} // namespace NetworkMounts
