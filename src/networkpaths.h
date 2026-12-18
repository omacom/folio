#pragma once

#include "mounter.h"

#include <QDir>
#include <QFile>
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
inline QStringList roots(const QByteArray &mounts) {
    QStringList result;
    for (const auto &line : mounts.split('\n')) {
        const auto fields = line.split(' ');
        if (fields.size() < 3) continue;
        if (!isNetworkType(fields.at(2))) continue;
        QByteArray path = fields.at(1);
        path.replace("\\040", " "); path.replace("\\011", "\t");
        path.replace("\\012", "\n"); path.replace("\\134", "\\");
        result << QDir::cleanPath(QString::fromUtf8(path));
    }
    result.removeDuplicates();
    return result;
}
inline QStringList roots() {
    QFile file(QStringLiteral("/proc/self/mounts"));
    QStringList mounts = file.open(QIODevice::ReadOnly) ? roots(file.readAll()) : QStringList{};
    mounts << Mounter::root();
    return mounts;
}

inline bool contains(const QString &path, const QStringList &mounts) {
    if (mounts.isEmpty() || !path.startsWith('/'))
        return false;
    if (mounts.contains("/"))
        return true;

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
        // Resolve only local components. Even readlink can trigger an automount.
        if (mounts.contains(next))
            return true;
        char target[PATH_MAX];
        const QByteArray encoded = QFile::encodeName(next);
        const auto size = ::readlink(encoded.constData(), target, sizeof(target));
        if (size < 0) {
            resolved = next;
            continue;
        }
        if (++links > 40 || size == PATH_MAX)
            return false;
        const QString link = QFile::decodeName(QByteArray(target, size));
        if (link.startsWith('/'))
            resolved.clear();
        auto parts = link.split('/', Qt::SkipEmptyParts);
        while (!parts.isEmpty())
            todo.append(parts.takeLast());
    }
    return false;
}
inline bool contains(const QString &path) { return contains(path, roots()); }
}
