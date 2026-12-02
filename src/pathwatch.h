#pragma once

#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QStringList>

// Re-arms `watcher` for atomic-replace config files and directories that may
// not exist yet: adds each existing target and the nearest existing ancestor
// of any missing target (plus its parent when `watchAncestorParent` is true,
// so symlink/dir replacement is caught), and re-checks in a bounded loop
// against a creation race before addPath(). When `rearmPrefix` is set, only
// obsolete paths and paths under that prefix are removed and re-added, so
// unrelated watched trees on the same watcher stay continuously armed.
inline void armPathWatch(QFileSystemWatcher &watcher, const QStringList &targets,
                         bool watchAncestorParent = false, const QString &rearmPrefix = {}) {
    const auto nearestAncestor = [](QString path) {
        while (!path.isEmpty() && !QFileInfo::exists(path)) {
            const QString parent = QFileInfo(path).absolutePath();
            if (parent == path)
                break;
            path = parent;
        }
        return path;
    };
    const auto compute = [&] {
        QStringList watch;
        for (const QString &target : targets) {
            if (QFileInfo::exists(target)) {
                watch << target;
                if (watchAncestorParent)
                    watch << QFileInfo(target).absolutePath();
            } else if (const QString ancestor = nearestAncestor(target); !ancestor.isEmpty()) {
                watch << ancestor;
                if (watchAncestorParent)
                    watch << QFileInfo(ancestor).absolutePath();
            }
        }
        watch.removeDuplicates();
        return watch;
    };
    const auto shouldRearm = [&](const QString &path) {
        return rearmPrefix.isEmpty() || path == rearmPrefix || path.startsWith(rearmPrefix + '/');
    };

    for (int attempt = 0; attempt < 8; ++attempt) {
        const QStringList candidates = compute();
        QStringList toRemove;
        for (const QString &path : watcher.files() + watcher.directories())
            if (shouldRearm(path) || !candidates.contains(path))
                toRemove << path;
        if (!toRemove.isEmpty())
            watcher.removePaths(toRemove);

        const QStringList armed = watcher.files() + watcher.directories();
        for (const QString &path : candidates)
            if (QFileInfo::exists(path) && !armed.contains(path))
                watcher.addPath(path);

        if (compute() == candidates)
            break;
    }
}
