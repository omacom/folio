#include "restorecli.h"
#include "fileops.h"

#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QUrl>
#include <algorithm>
#include <limits>
#include <vector>

namespace RestoreCli {

namespace {

bool isOption(const QString &arg) {
    return arg.size() > 1 && arg.startsWith(QLatin1Char('-'));
}

bool isHelp(const QString &arg) {
    return arg == QLatin1String("-h") || arg == QLatin1String("--help");
}

bool existsOrSymLink(const QString &path) {
    const QFileInfo info(path);
    return info.exists() || info.isSymLink();
}

int pathDepth(const QString &cleanPath) {
    if (cleanPath.isEmpty() || cleanPath == QLatin1String("/"))
        return 0;
    int depth = 0;
    bool inComponent = false;
    for (const QChar c : cleanPath) {
        if (c == QLatin1Char('/')) {
            inComponent = false;
        } else if (!inComponent) {
            inComponent = true;
            ++depth;
        }
    }
    return depth;
}

bool isTopLevelTrashPath(const QString &cleanCandidate, const QStringList &trashDirs) {
    const QString parent = QDir::cleanPath(QFileInfo(cleanCandidate).absolutePath());
    for (const QString &dir : trashDirs) {
        if (parent == QDir::cleanPath(dir + QLatin1String("/files")))
            return true;
    }
    return false;
}

QString resolveByName(const QString &name, const QString &displaySpec,
                      const QStringList &trashDirs, QString *error) {
    if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String("..")
        || name.contains(QLatin1Char('/'))) {
        if (error)
            *error = QStringLiteral("not found in trash: %1").arg(displaySpec);
        return {};
    }
    QStringList matches;
    QSet<QString> seen;
    for (const QString &dir : trashDirs) {
        const QString candidate = QDir::cleanPath(dir + QLatin1String("/files/") + name);
        if (seen.contains(candidate))
            continue;
        if (existsOrSymLink(candidate)) {
            seen.insert(candidate);
            matches << candidate;
        }
    }
    if (matches.isEmpty()) {
        if (error)
            *error = QStringLiteral("not found in trash: %1").arg(displaySpec);
        return {};
    }
    if (matches.size() > 1) {
        if (error)
            *error = QStringLiteral("ambiguous trash item '%1' (matches: %2)")
                         .arg(displaySpec, matches.join(QStringLiteral(", ")));
        return {};
    }
    return matches.first();
}

} // namespace

void printUsage(FILE *out) {
    fprintf(out,
            "usage: %s\n"
            "\n"
            "Restore items from the trash to their original paths without overwriting\n"
            "existing files.\n"
            "\n"
            "Options:\n"
            "  --all         Restore every item in the trash\n"
            "  -h, --help    Show this help and exit\n",
            synopsis);
}

QStringList listTrashedItems(const QStringList &trashDirs) {
    QStringList items;
    QSet<QString> seen;
    for (const QString &dir : trashDirs) {
        const QDir filesDir(dir + QLatin1String("/files"));
        if (!filesDir.exists())
            continue;
        const auto entries = filesDir.entryInfoList(
            QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
        for (const QFileInfo &entry : entries) {
            const QString clean = QDir::cleanPath(entry.absoluteFilePath());
            if (!seen.contains(clean)) {
                seen.insert(clean);
                items << clean;
            }
        }
    }
    return items;
}

QString resolveItem(const QString &spec, const QStringList &trashDirs, QString *error) {
    if (spec.isEmpty()) {
        if (error)
            *error = QStringLiteral("invalid trash item: empty name");
        return {};
    }

    if (spec.startsWith(QLatin1String("trash://"), Qt::CaseInsensitive)) {
        const QUrl url(spec);
        QString name = url.path(QUrl::FullyDecoded);
        if (name.startsWith(QLatin1Char('/')))
            name.remove(0, 1);
        if (name.endsWith(QLatin1Char('/')))
            name.chop(1);
        if (!url.isValid() || !url.host().isEmpty()
            || url.hasQuery() || url.hasFragment() || !url.userInfo().isEmpty() || url.port() != -1
            || name.isEmpty() || name.contains(QLatin1Char('/'))) {
            if (error)
                *error = QStringLiteral("invalid trash URI: %1").arg(spec);
            return {};
        }
        return resolveByName(name, spec, trashDirs, error);
    }

    QString path = spec;
    if (spec.startsWith(QLatin1String("file://"), Qt::CaseInsensitive)) {
        const QUrl url(spec);
        const QString host = url.host();
        if (!url.isValid() || !url.isLocalFile()
            || url.hasQuery() || url.hasFragment() || !url.userInfo().isEmpty() || url.port() != -1
            || (!host.isEmpty() && host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) != 0)) {
            if (error)
                *error = QStringLiteral("invalid file URI: %1").arg(spec);
            return {};
        }
        QUrl localUrl(url);
        localUrl.setHost(QString());
        path = localUrl.toLocalFile();
        if (path.isEmpty()) {
            if (error)
                *error = QStringLiteral("invalid file URI: %1").arg(spec);
            return {};
        }
    }

    if (path.contains(QLatin1Char('/'))) {
        const QString candidate = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
        if (!isTopLevelTrashPath(candidate, trashDirs)) {
            if (error)
                *error = QStringLiteral("not a top-level trash item: %1").arg(spec);
            return {};
        }
        if (!existsOrSymLink(candidate)) {
            if (error)
                *error = QStringLiteral("not found in trash: %1").arg(spec);
            return {};
        }
        return candidate;
    }

    return resolveByName(path, spec, trashDirs, error);
}

QStringList sortParentBeforeChild(const QStringList &trashedPaths) {
    struct Key {
        QString trashedPath;
        QString originalClean;
        int depth;
        bool hasOriginal;
    };
    std::vector<Key> keyed;
    keyed.reserve(size_t(trashedPaths.size()));
    for (const QString &path : trashedPaths) {
        const QString orig = FileOps::originalPath(path);
        const QString clean = orig.isEmpty() ? QString() : QDir::cleanPath(orig);
        keyed.push_back({
            path,
            clean,
            clean.isEmpty() ? std::numeric_limits<int>::max() : pathDepth(clean),
            !clean.isEmpty(),
        });
    }
    std::sort(keyed.begin(), keyed.end(), [](const Key &a, const Key &b) {
        if (a.hasOriginal != b.hasOriginal)
            return a.hasOriginal;
        if (a.depth != b.depth)
            return a.depth < b.depth;
        if (a.originalClean != b.originalClean)
            return a.originalClean < b.originalClean;
        return a.trashedPath < b.trashedPath;
    });
    QStringList sorted;
    sorted.reserve(trashedPaths.size());
    for (const Key &k : keyed)
        sorted << k.trashedPath;
    return sorted;
}

int run(const QStringList &args, FILE *out, FILE *err, const QStringList &trashDirs) {
    bool all = false;
    bool endOfOptions = false;
    QStringList specs;

    for (const QString &arg : args) {
        if (!endOfOptions) {
            if (arg == QLatin1String("--")) {
                endOfOptions = true;
                continue;
            }
            if (isHelp(arg)) {
                printUsage(out);
                return 0;
            }
            if (arg == QLatin1String("--all")) {
                all = true;
                continue;
            }
            if (isOption(arg)) {
                fprintf(err, "folio restore: unknown option: %s\n", qPrintable(arg));
                printUsage(err);
                return 2;
            }
        }
        specs << arg;
    }

    if (all && !specs.isEmpty()) {
        fprintf(err, "folio restore: --all cannot be combined with ITEM arguments\n");
        printUsage(err);
        return 2;
    }
    if (!all && specs.isEmpty()) {
        fprintf(err, "folio restore: specify --all or at least one ITEM\n");
        printUsage(err);
        return 2;
    }

    const QStringList dirs = trashDirs.isEmpty() ? FileOps::trashDirs() : trashDirs;
    QStringList targets;
    bool hadFailure = false;

    if (all) {
        targets = listTrashedItems(dirs);
    } else {
        QSet<QString> seen;
        for (const QString &spec : specs) {
            QString resolveError;
            const QString resolved = resolveItem(spec, dirs, &resolveError);
            if (resolved.isEmpty()) {
                fprintf(err, "folio restore: %s\n", qPrintable(resolveError));
                hadFailure = true;
                continue;
            }
            if (!seen.contains(resolved)) {
                seen.insert(resolved);
                targets << resolved;
            }
        }
    }

    const QStringList ordered = sortParentBeforeChild(targets);
    for (const QString &trashedPath : ordered) {
        const QString name = QFileInfo(trashedPath).fileName();
        QString restoreError;
        const QString destination = FileOps::restoreOne(trashedPath, &restoreError);
        if (destination.isEmpty()) {
            if (restoreError.isEmpty())
                restoreError = QStringLiteral("failed to restore %1").arg(name);
            fprintf(err, "folio restore: %s\n", qPrintable(restoreError));
            hadFailure = true;
            continue;
        }
        fprintf(out, "%s -> %s\n", qPrintable(name), qPrintable(destination));
    }

    return hadFailure ? 1 : 0;
}

} // namespace RestoreCli
