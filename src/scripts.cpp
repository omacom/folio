#include "scripts.h"

#include <QCollator>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMap>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>
#include <QUrl>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

namespace {

constexpr int maxScriptDepth = 32;

struct DevIno {
    dev_t dev = 0;
    ino_t ino = 0;
    bool operator==(const DevIno &other) const { return dev == other.dev && ino == other.ino; }
};

size_t qHash(const DevIno &key, size_t seed = 0) {
    return qHashMulti(seed, key.dev, key.ino);
}

struct Node {
    QString name;
    QString scriptPath;
    QMap<QString, Node> children;
    bool isScript() const { return !scriptPath.isEmpty(); }
};

bool isExecutableFile(const QString &path) {
    const QByteArray encoded = QFile::encodeName(path);
    struct stat st{};
    if (::stat(encoded.constData(), &st) != 0 || !S_ISREG(st.st_mode))
        return false;
    if ((st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0)
        return false;
    return ::access(encoded.constData(), X_OK) == 0;
}

bool isShebanglessTextScript(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray head = file.read(512);
    if (file.error() != QFileDevice::NoError)
        return false;
    return !head.startsWith("#!") && !head.startsWith("\x7f" "ELF") && !head.contains('\0');
}

void insertScript(Node &root, const QStringList &dirParts, const QString &fileName, const QString &fullPath) {
    // Check before mutating so a skipped entry never creates empty folders.
    const Node *probe = &root;
    for (const QString &part : dirParts) {
        const auto it = probe->children.constFind(part);
        if (it == probe->children.constEnd()) {
            probe = nullptr;
            break;
        }
        if (it->isScript())
            return;
        probe = &*it;
    }
    if (probe && probe->children.contains(fileName))
        return;

    Node *curr = &root;
    for (const QString &part : dirParts) {
        Node &next = curr->children[part];
        if (next.name.isEmpty())
            next.name = part;
        curr = &next;
    }
    curr->children.insert(fileName, Node{fileName, fullPath, {}});
}

void scanDir(const QString &dirPath, QStringList &relParts, QSet<DevIno> &ancestors, int depth, Node &root) {
    const QDir dir(dirPath);
    const QStringList names = dir.entryList(QDir::AllEntries | QDir::NoDotAndDotDot, QDir::NoSort);
    for (const QString &name : names) {
        if (name.startsWith(QLatin1Char('.')))
            continue;
        const QString fullPath = dir.filePath(name);
        const QByteArray encoded = QFile::encodeName(fullPath);
        struct stat st{};
        if (::stat(encoded.constData(), &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth >= maxScriptDepth)
                continue;
            const DevIno id{st.st_dev, st.st_ino};
            if (ancestors.contains(id))
                continue;
            ancestors.insert(id);
            relParts.append(name);
            scanDir(fullPath, relParts, ancestors, depth + 1, root);
            relParts.removeLast();
            ancestors.remove(id);
        } else if (S_ISREG(st.st_mode)) {
            if ((st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0 && ::access(encoded.constData(), X_OK) == 0)
                insertScript(root, relParts, name, fullPath);
        }
    }
}

QList<Scripts::Entry> toEntries(const Node &node, const QCollator &collator) {
    QList<Scripts::Entry> out;
    out.reserve(node.children.size());
    for (auto it = node.children.cbegin(); it != node.children.cend(); ++it) {
        if (it->isScript())
            out << Scripts::Entry{it->name, it->scriptPath, {}};
        else
            out << Scripts::Entry{it->name, {}, toEntries(*it, collator)};
    }
    std::sort(out.begin(), out.end(), [&](const Scripts::Entry &a, const Scripts::Entry &b) {
        const int cmp = collator.compare(a.name, b.name);
        return cmp != 0 ? cmp < 0 : a.name < b.name;
    });
    return out;
}

std::pair<QStringList, QString> resolveContext(const QStringList &paths, const QString &folder) {
    QStringList localPaths;
    localPaths.reserve(paths.size());
    for (const QString &path : paths) {
        if (path.startsWith(QLatin1Char('/')))
            localPaths << QDir::cleanPath(path);
    }
    QString workingDir;
    if (folder.startsWith(QLatin1Char('/')))
        workingDir = QDir::cleanPath(folder);
    else if (!localPaths.isEmpty())
        workingDir = QFileInfo(localPaths.first()).absolutePath();
    return {localPaths, workingDir};
}

QString relativeIfDescendant(const QDir &baseDir, const QString &path) {
    const QString rel = baseDir.relativeFilePath(path);
    if (rel.isEmpty() || rel == QLatin1String(".") || rel == QLatin1String("..")
        || rel.startsWith(QLatin1String("../")) || QDir::isAbsolutePath(rel))
        return {};
    return rel;
}

QStringList scriptArguments(const QStringList &localPaths, const QString &workingDir) {
    if (workingDir.isEmpty())
        return localPaths;

    const QDir baseDir(workingDir);
    QString canonicalWorkingDir;
    bool canonicalChecked = false;

    QStringList args;
    args.reserve(localPaths.size());
    for (const QString &path : localPaths) {
        QString rel = relativeIfDescendant(baseDir, path);
        if (rel.isEmpty()) {
            if (!canonicalChecked) {
                canonicalChecked = true;
                canonicalWorkingDir = QFileInfo(workingDir).canonicalFilePath();
            }
            if (!canonicalWorkingDir.isEmpty()) {
                const QFileInfo info(path);
                const QString name = info.fileName();
                if (!name.isEmpty()) {
                    const QString canonicalParent = QFileInfo(info.absolutePath()).canonicalFilePath();
                    if (!canonicalParent.isEmpty())
                        rel = relativeIfDescendant(QDir(canonicalWorkingDir),
                                                   QDir::cleanPath(QDir(canonicalParent).filePath(name)));
                }
            }
        }
        args << (rel.isEmpty() ? path : rel);
    }
    return args;
}

} // namespace

QStringList Scripts::defaultFolders() {
    const QString data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    return {QDir::cleanPath(data + QStringLiteral("/folio/scripts")),
            QDir::cleanPath(data + QStringLiteral("/nautilus/scripts"))};
}

QList<Scripts::Entry> Scripts::discover(const QStringList &folders) {
    const QStringList roots = folders.isEmpty() ? defaultFolders() : folders;
    Node tree;
    QSet<DevIno> visitedRoots;
    for (const QString &folder : roots) {
        if (folder.isEmpty())
            continue;
        const QString absFolder = QDir(folder).absolutePath();
        struct stat st{};
        if (::stat(QFile::encodeName(absFolder).constData(), &st) != 0 || !S_ISDIR(st.st_mode))
            continue;
        const DevIno rootId{st.st_dev, st.st_ino};
        if (visitedRoots.contains(rootId))
            continue;
        visitedRoots.insert(rootId);
        QSet<DevIno> ancestors{rootId};
        QStringList relParts;
        scanDir(absFolder, relParts, ancestors, 0, tree);
    }
    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    return toEntries(tree, collator);
}

QVariantList Scripts::toVariantList(const QList<Entry> &entries) {
    QVariantList out;
    out.reserve(entries.size());
    for (const Entry &entry : entries) {
        if (entry.isFolder())
            out << QVariantMap{{QStringLiteral("name"), entry.name},
                               {QStringLiteral("children"), toVariantList(entry.children)}};
        else
            out << QVariantMap{{QStringLiteral("name"), entry.name}, {QStringLiteral("path"), entry.path}};
    }
    return out;
}

QProcessEnvironment Scripts::environment(const QStringList &paths, const QString &folder,
                                         const QProcessEnvironment &base) {
    const auto [localPaths, workingDir] = resolveContext(paths, folder);
    QStringList uris;
    uris.reserve(localPaths.size());
    for (const QString &path : localPaths)
        uris << QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded);

    QProcessEnvironment env = base;
    env.insert(QStringLiteral("NAUTILUS_SCRIPT_SELECTED_FILE_PATHS"),
               localPaths.isEmpty() ? QString() : localPaths.join(QLatin1Char('\n')) + QLatin1Char('\n'));
    env.insert(QStringLiteral("NAUTILUS_SCRIPT_SELECTED_URIS"),
               uris.isEmpty() ? QString() : uris.join(QLatin1Char('\n')) + QLatin1Char('\n'));
    env.insert(QStringLiteral("NAUTILUS_SCRIPT_CURRENT_URI"),
               workingDir.isEmpty() ? QString() : QUrl::fromLocalFile(workingDir).toString(QUrl::FullyEncoded));
    return env;
}

bool Scripts::run(const QString &scriptPath, const QStringList &paths, const QString &folder, QString *error) {
    if (error)
        error->clear();
    const QString label = QFileInfo(scriptPath).fileName();
    const QString display = label.isEmpty() ? scriptPath : label;
    if (scriptPath.isEmpty() || !isExecutableFile(scriptPath)) {
        if (error)
            *error = tr("%1 couldn't be started.").arg(display);
        return false;
    }

    const auto [localPaths, workingDir] = resolveContext(paths, folder);
    if (workingDir.isEmpty() || !QFileInfo(workingDir).isDir()) {
        if (error)
            *error = tr("%1 couldn't be started.").arg(display);
        return false;
    }

    QStringList args = scriptArguments(localPaths, workingDir);
    QProcess process;
    process.setProgram(scriptPath);
    process.setArguments(args);
    process.setWorkingDirectory(workingDir);
    process.setProcessEnvironment(environment(localPaths, workingDir));
    process.setStandardInputFile(QProcess::nullDevice());
    if (!process.startDetached()) {
        const QString enoexec = QString::fromLocal8Bit(std::strerror(ENOEXEC));
        if (!enoexec.isEmpty() && process.errorString().contains(enoexec)
            && isShebanglessTextScript(scriptPath)) {
            args.prepend(scriptPath);
            process.setProgram(QStringLiteral("/bin/sh"));
            process.setArguments(args);
            if (process.startDetached())
                return true;
        }
        if (error)
            *error = tr("%1 couldn't be started: %2").arg(display, process.errorString());
        return false;
    }
    return true;
}
