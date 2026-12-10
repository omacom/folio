#include "netmounts.h"

#include <QDateTime>
#include <QFile>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>

namespace {

// A mount point as the kernel writes it, with a space, tab, newline or
// backslash as a backslash and three octal digits.
QByteArray unescaped(const QByteArray &field) {
    QByteArray out;
    for (qsizetype i = 0; i < field.size(); ++i) {
        if (field.at(i) == '\\' && i + 3 < field.size()) {
            bool ok = false;
            const int c = field.mid(i + 1, 3).toInt(&ok, 8);
            if (ok) {
                out += char(c);
                i += 3;
                continue;
            }
        }
        out += field.at(i);
    }
    return out;
}

QStringList read() {
    static const QStringList types{"nfs", "nfs4", "cifs", "smb3", "smbfs", "fuse.sshfs", "fuse.gvfsd-fuse",
                                    "fuse.rclone", "fuse.kio-fuse", "9p", "ceph", "glusterfs", "fuse.glusterfs",
                                    "davfs", "fuse.davfs2", "fuse.s3fs", "fuse.smbnetfs", "fuse.curlftpfs", "afs",
                                    "lustre", "ncpfs"};
    // What a drive mounted only when opened must turn out to be to count as
    // on this computer; anything else mounted there is taken for across
    // the network.
    static const QStringList local{"ext2", "ext3", "ext4", "xfs", "btrfs", "vfat", "exfat", "ntfs", "ntfs3",
                                    "fuseblk", "f2fs", "iso9660", "udf", "tmpfs", "zfs", "bcachefs", "squashfs",
                                    "overlay", "nilfs2", "jfs", "hfsplus", "ecryptfs", "fuse.mergerfs",
                                    "fuse.gocryptfs"};
    QStringList points;
    // A drive mounted only when opened (autofs) may be across the network:
    // opening it is what could hang. Once mounted, a local filesystem
    // there says it isn't.
    QHash<QString, int> automounts;
    QFile mounts(QStringLiteral("/proc/self/mounts"));
    if (!mounts.open(QIODevice::ReadOnly))
        return points;
    for (const QByteArray &line : mounts.readAll().split('\n')) {
        const QList<QByteArray> fields = line.split(' ');
        if (fields.size() <= 2)
            continue;
        const QString point = QFile::decodeName(unescaped(fields.at(1)));
        const QString type = QString::fromLatin1(fields.at(2));
        if (type == QLatin1String("autofs"))
            automounts[point] += 1;
        else if (automounts.contains(point) && local.contains(type))
            automounts[point] = -1;
        if (types.contains(type))
            points << point;
    }
    for (auto it = automounts.cbegin(); it != automounts.cend(); ++it)
        if (it.value() > 0)
            points << it.key();
    return points;
}

} // namespace

namespace NetMounts {

QStringList points() {
    static QMutex lock;
    static QStringList cached;
    static qint64 readAt = 0;
    QMutexLocker locker(&lock);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (readAt == 0 || now - readAt > 3000) {
        cached = read();
        readAt = now;
    }
    return cached;
}

bool contains(const QString &path, const QStringList &points) {
    if (path.contains(QLatin1String("/gvfs/")))
        return true;
    for (const QString &point : points)
        if (point != QLatin1String("/") && (path == point || path.startsWith(point + '/')))
            return true;
    return false;
}

bool contains(const QString &path) { return contains(path, points()); }

}
