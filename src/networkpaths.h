#pragma once
#include <QDir>
#include <QFile>
#include <QStringList>

namespace NetworkPaths {
// Read kernel metadata only: never stat a mount just to paint the sidebar.
inline QStringList roots(const QByteArray &mounts) {
    QStringList result;
    for (const auto &line : mounts.split('\n')) {
        const auto fields = line.split(' ');
        if (fields.size() < 3) continue;
        const auto type = fields.at(2);
        if (type != "autofs" && type != "cifs" && type != "smb3" && type != "nfs"
            && type != "nfs4" && !type.startsWith("fuse.")) continue;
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
    return file.open(QIODevice::ReadOnly) ? roots(file.readAll()) : QStringList{};
}
inline bool contains(const QString &path, const QStringList &mounts) {
    const QString clean = QDir::cleanPath(path);
    for (const auto &root : mounts)
        if (clean == root || clean.startsWith(root == "/" ? root : root + '/')) return true;
    return false;
}
inline bool contains(const QString &path) { return contains(path, roots()); }
}
