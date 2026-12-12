#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

// What's mounted, read from the kernel's mount table (/proc/self/mountinfo
// by default) and nothing else: no folder is looked at. QStorageInfo::
// mountedVolumes() asks each mount for its size, and asking an automount's
// folder mounts what it stands for: a kept network share, say, mounted
// again moments after it was disconnected, by a look for the drives' own
// trash folders.
struct MountEntry {
    QString root;      // where it's mounted
    QByteArray device; // what's mounted: /dev/…, //server/share, systemd-1…
    QByteArray type;   // ext4, cifs, autofs…
};

// In the table's order, a later mount at the same place covering an
// earlier one; `topmost` keeps only those.
QList<MountEntry> mountTable(bool topmost = false,
                             const QString &table = QStringLiteral("/proc/self/mountinfo"));
