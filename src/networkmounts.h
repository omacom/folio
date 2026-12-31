#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

// Which folders live on another machine: NFS and SMB shares, sshfs, rclone,
// GVfs's FUSE mount and the like. Opening a file there waits on the network,
// and a server that never answers leaves the thread that asked stuck in the
// kernel for good, so browsing reads nothing from such files and leaves that
// to opening or previewing one. Told from the mount table alone: asking the
// mount itself (statfs) is what hangs on a dead one.
namespace NetworkMounts {

struct Mount {
    QString root;
    bool network = false;
};

// Whether a filesystem type (as /proc/self/mountinfo names it) is remote.
bool isNetworkType(const QString &type);
// Every mount point in a /proc/self/mountinfo table, in the table's order.
QList<Mount> parse(const QByteArray &mountInfo);
// Whether `path` is on a network filesystem in `mounts`: the deepest mount
// holding it decides, so a local disk mounted inside a share is local.
bool contains(const QList<Mount> &mounts, const QString &path);
// The same for this process's own mount table, read again only when the
// kernel says it changed, and for where `path` leads: a local link to a
// file on a share is on the share. Links are followed only while the path
// is still local, read from the link alone.
bool contains(const QString &path);
// Tests read a table of their own, read again on every check; empty goes
// back to /proc/self/mountinfo.
void useTable(const QString &file);

} // namespace NetworkMounts
