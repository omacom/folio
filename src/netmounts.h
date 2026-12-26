#pragma once

#include <QString>
#include <QStringList>

// Drives across the network (NFS, SMB, SSHFS, GVfs, rclone, KIO, 9p, or
// mounted only when opened), known from the kernel's list of mounts and
// never by asking a path: asking one whose server has gone can hang.
namespace NetMounts {

// Where they're mounted now, read again at most every few seconds.
QStringList points();

// Whether `path` (absolute, clean) is on one, or on GVfs's.
bool contains(const QString &path);
bool contains(const QString &path, const QStringList &points);

}
