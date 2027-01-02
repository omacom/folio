#pragma once

#include "mounter.h"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QStringList>
#include <algorithm>
#include <limits.h>
#include <unistd.h>

namespace NetworkPaths {
inline bool isNetworkType(const QByteArray &type) {
    static const QList<QByteArray> types{
        "autofs", "cifs", "smb3", "smbfs", "nfs", "nfs4", "fuse",
        "9p", "ceph", "afs", "davfs", "glusterfs", "lustre", "coda", "ncpfs", "sshfs"
    };
    return type.startsWith("fuse.") || types.contains(type);
}

// Read kernel metadata only: never stat a mount just to paint the sidebar.
enum class Kind { Local, Network, Unknown };
using Roots = QHash<QString, Kind>;

inline Roots roots(const QByteArray &mounts) {
    static const QList<QByteArray> localTypes{
        "ext2", "ext3", "ext4", "btrfs", "xfs", "tmpfs", "vfat", "exfat", "ntfs3", "f2fs", "zfs", "overlay"
    };
    Roots result;
    for (const auto &line : mounts.split('\n')) {
        const auto fields = line.split(' ');
        if (fields.size() < 3) continue;
        const auto &type = fields.at(2);
        QByteArray path = fields.at(1);
        path.replace("\\040", " "); path.replace("\\011", "\t");
        path.replace("\\012", "\n"); path.replace("\\134", "\\");
        const QString root = QDir::cleanPath(QFile::decodeName(path));
        // A local filesystem can be mounted over an autofs trigger.
        if (localTypes.contains(type))
            result.remove(root);
        else
            result.insert(root, isNetworkType(type) ? Kind::Network : Kind::Unknown);
    }
    return result;
}
inline Roots roots() {
    QFile file(QStringLiteral("/proc/self/mounts"));
    Roots mounts = file.open(QIODevice::ReadOnly) ? roots(file.readAll()) : Roots{{"/", Kind::Unknown}};
    mounts.insert(Mounter::root(), Kind::Network);
    return mounts;
}

inline Kind classify(const QString &path, const Roots &mounts) {
    if (mounts.isEmpty() || !path.startsWith('/'))
        return Kind::Local;
    Kind kind = mounts.value("/", Kind::Local);
    if (kind == Kind::Network)
        return kind;

    auto todo = path.split('/', Qt::SkipEmptyParts);
    std::reverse(todo.begin(), todo.end());
    QString resolved;
    int links = 0;
    while (!todo.isEmpty()) {
        const QString part = todo.takeLast();
        if (part == ".")
            continue;
        if (part == "..") {
            resolved.truncate(qMax<qsizetype>(0, resolved.lastIndexOf('/')));
            continue;
        }
        const QString next = resolved + '/' + part;
        // Even readlink can trigger an automount. Under an unfamiliar mount
        // keep looking for known network roots by name alone.
        kind = mounts.value(next, kind);
        if (kind == Kind::Network)
            return kind;
        if (kind == Kind::Unknown) {
            resolved = next;
            continue;
        }
        char target[PATH_MAX];
        const QByteArray encoded = QFile::encodeName(next);
        const auto size = ::readlink(encoded.constData(), target, sizeof(target));
        if (size < 0) {
            resolved = next;
            continue;
        }
        if (++links > 40 || size == PATH_MAX)
            return Kind::Unknown;
        const QString link = QFile::decodeName(QByteArray(target, size));
        if (link.startsWith('/'))
            resolved.clear();
        auto parts = link.split('/', Qt::SkipEmptyParts);
        while (!parts.isEmpty())
            todo.append(parts.takeLast());
    }
    return kind;
}
inline bool contains(const QString &path, const Roots &mounts) {
    return classify(path, mounts) != Kind::Local;
}
}
