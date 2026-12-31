#include "labels.h"
#include "pathwatch.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QPointer>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <utility>

QString Labels::s_storageFile;

namespace {
QPointer<Labels> &singleton() {
    static QPointer<Labels> instance;
    return instance;
}
} // namespace

Labels::Labels(QObject *parent) : QObject(parent) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_debounce.start(); });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_debounce.start(); });
    connect(&m_debounce, &QTimer::timeout, this, &Labels::reload);
}

Labels *Labels::instance() {
    auto &inst = singleton();
    if (!inst)
        inst = new Labels(QCoreApplication::instance());
    return inst;
}

const QStringList &Labels::validIds() {
    static const QStringList ids{
        QStringLiteral("red"),
        QStringLiteral("orange"),
        QStringLiteral("yellow"),
        QStringLiteral("green"),
        QStringLiteral("blue"),
        QStringLiteral("purple"),
        QStringLiteral("gray"),
    };
    return ids;
}

bool Labels::isValid(const QString &label) {
    return validIds().contains(label);
}

QString Labels::nameFor(const QString &label) {
    if (label == QLatin1String("red")) return tr("Red");
    if (label == QLatin1String("orange")) return tr("Orange");
    if (label == QLatin1String("yellow")) return tr("Yellow");
    if (label == QLatin1String("green")) return tr("Green");
    if (label == QLatin1String("blue")) return tr("Blue");
    if (label == QLatin1String("purple")) return tr("Purple");
    if (label == QLatin1String("gray")) return tr("Gray");
    return {};
}

QVariantList Labels::availableLabels() {
    QVariantList list;
    const QStringList &ids = validIds();
    list.reserve(ids.size());
    for (const QString &id : ids)
        list << QVariantMap{{QStringLiteral("id"), id}, {QStringLiteral("name"), nameFor(id)}};
    return list;
}

void Labels::setStorageFile(const QString &file) {
    s_storageFile = file;
    if (auto *inst = singleton().data())
        inst->loadFrom(storageFile(), true);
}

QString Labels::storageFile() {
    if (!s_storageFile.isEmpty())
        return s_storageFile;
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
        + QStringLiteral("/folio/labels.json");
}

QString Labels::normalizePath(const QString &path) {
    if (!path.startsWith(QLatin1Char('/')))
        return {};
    return QDir::cleanPath(path);
}

QHash<QString, QString> Labels::readFile(const QString &filePath, bool *existed, bool *ok) {
    if (existed)
        *existed = false;
    if (ok)
        *ok = true;
    QFile file(filePath);
    if (!file.exists())
        return {};
    if (existed)
        *existed = true;
    if (!file.open(QIODevice::ReadOnly)) {
        if (ok)
            *ok = false;
        return {};
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        if (ok)
            *ok = false;
        return {};
    }
    const QJsonObject obj = doc.object();
    QHash<QString, QString> result;
    result.reserve(obj.size());
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        const QString path = normalizePath(it.key());
        const QString label = it.value().toString();
        if (!path.isEmpty() && isValid(label))
            result.insert(path, label);
    }
    return result;
}

bool Labels::writeFile(const QString &filePath, const QHash<QString, QString> &labels) {
    QDir().mkpath(QFileInfo(filePath).absolutePath());
    QJsonObject obj;
    for (auto it = labels.cbegin(); it != labels.cend(); ++it)
        obj.insert(it.key(), it.value());
    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
    return file.commit();
}

QStringList Labels::diffPaths(const QHash<QString, QString> &before, const QHash<QString, QString> &after) {
    QSet<QString> changed;
    for (auto it = before.cbegin(); it != before.cend(); ++it)
        if (after.value(it.key()) != it.value())
            changed.insert(it.key());
    for (auto it = after.cbegin(); it != after.cend(); ++it)
        if (before.value(it.key()) != it.value())
            changed.insert(it.key());
    return QStringList(changed.cbegin(), changed.cend());
}

void Labels::watchStorage(const QString &filePath) {
    if (filePath.isEmpty())
        return;
    armPathWatch(m_watcher, {filePath}, false);
}

void Labels::loadFrom(const QString &filePath, bool notify) {
    m_debounce.stop();
    const bool switched = m_loaded && m_loadedPath != filePath;
    bool ok = false;
    QHash<QString, QString> loaded = readFile(filePath, nullptr, &ok);
    m_loadedPath = filePath;
    m_loaded = true;
    watchStorage(filePath);
    if (!ok && !switched)
        return;
    const QHash<QString, QString> previous = std::move(m_labels);
    m_labels = std::move(loaded);
    if (!notify)
        return;
    if (switched) {
        if (!previous.isEmpty() || !m_labels.isEmpty())
            emit changed({});
        return;
    }
    const QStringList diff = diffPaths(previous, m_labels);
    if (!diff.isEmpty())
        emit changed(diff);
}

void Labels::ensureLoaded() {
    const QString wanted = storageFile();
    if (m_loaded && m_loadedPath == wanted)
        return;
    loadFrom(wanted, false);
}

void Labels::reload() {
    loadFrom(storageFile(), true);
}

QString Labels::labelFor(const QString &path) {
    ensureLoaded();
    const QString clean = normalizePath(path);
    return clean.isEmpty() ? QString() : m_labels.value(clean);
}

QString Labels::commonLabel(const QStringList &paths) {
    ensureLoaded();
    QString common;
    bool any = false;
    for (const QString &raw : paths) {
        const QString clean = normalizePath(raw);
        if (clean.isEmpty())
            return {};
        const QString label = m_labels.value(clean);
        if (label.isEmpty())
            return {};
        if (!any) {
            common = label;
            any = true;
        } else if (label != common) {
            return {};
        }
    }
    return common;
}

bool Labels::hasAnyLabel(const QStringList &paths) {
    ensureLoaded();
    for (const QString &raw : paths) {
        const QString clean = normalizePath(raw);
        if (!clean.isEmpty() && m_labels.contains(clean))
            return true;
    }
    return false;
}

bool Labels::setLabel(const QStringList &paths, const QString &label) {
    if (!label.isEmpty() && !isValid(label))
        return false;
    ensureLoaded();
    QStringList cleanPaths;
    cleanPaths.reserve(paths.size());
    for (const QString &raw : paths) {
        const QString clean = normalizePath(raw);
        if (!clean.isEmpty() && !cleanPaths.contains(clean))
            cleanPaths << clean;
    }
    if (cleanPaths.isEmpty())
        return true;

    const QString filePath = storageFile();
    QDir().mkpath(QFileInfo(filePath).absolutePath());
    QLockFile lock(filePath + QStringLiteral(".lock"));
    lock.setStaleLockTime(5000);
    if (!lock.lock())
        return false;

    bool existed = false;
    bool ok = false;
    QHash<QString, QString> disk = readFile(filePath, &existed, &ok);
    if (!ok)
        return false;
    QHash<QString, QString> merged = disk;
    for (const QString &p : std::as_const(cleanPaths)) {
        if (label.isEmpty())
            merged.remove(p);
        else
            merged.insert(p, label);
    }

    if (merged != disk || (!existed && !merged.isEmpty())) {
        if (!writeFile(filePath, merged))
            return false;
    }

    const QHash<QString, QString> previous = std::move(m_labels);
    m_labels = std::move(merged);
    m_loadedPath = filePath;
    m_loaded = true;
    watchStorage(filePath);

    const QStringList affected = diffPaths(previous, m_labels);
    if (!affected.isEmpty())
        emit changed(affected);
    return true;
}

bool Labels::applyChanges(const QList<Change> &changes) {
    for (const Change &c : changes)
        if (c.kind == Change::Set && !c.target.isEmpty() && !isValid(c.target))
            return false;

    struct Op {
        Change::Kind kind;
        QString path;
        QString pathPrefix;
        QString target;
        QString targetPrefix;
        QString *captured = nullptr;
    };

    QList<Op> ops;
    ops.reserve(changes.size());
    QList<QString *> emptyCaptures;
    bool hasNonEmptySet = false;
    for (const Change &c : changes) {
        const QString clean = normalizePath(c.path);
        switch (c.kind) {
        case Change::Rename: {
            const QString after = normalizePath(c.target);
            if (clean.isEmpty() || after.isEmpty() || clean == after)
                continue;
            ops.append({
                Change::Rename,
                clean,
                clean.endsWith(QLatin1Char('/')) ? clean : clean + QLatin1Char('/'),
                after,
                after.endsWith(QLatin1Char('/')) ? after : after + QLatin1Char('/'),
                nullptr,
            });
            break;
        }
        case Change::Remove:
            if (clean.isEmpty()) {
                if (c.captured)
                    emptyCaptures.append(c.captured);
                continue;
            }
            ops.append({
                Change::Remove,
                clean,
                clean.endsWith(QLatin1Char('/')) ? clean : clean + QLatin1Char('/'),
                {},
                {},
                c.captured,
            });
            break;
        case Change::Set:
            if (clean.isEmpty())
                continue;
            if (!c.target.isEmpty())
                hasNonEmptySet = true;
            ops.append({Change::Set, clean, {}, c.target, {}, nullptr});
            break;
        }
    }
    if (ops.isEmpty()) {
        for (QString *out : std::as_const(emptyCaptures))
            out->clear();
        return true;
    }

    ensureLoaded();

    bool touched = hasNonEmptySet;
    for (auto it = m_labels.cbegin(); it != m_labels.cend() && !touched; ++it) {
        const QString &k = it.key();
        for (const Op &op : std::as_const(ops)) {
            if (op.kind == Change::Rename) {
                if (k == op.path || k.startsWith(op.pathPrefix) || k == op.target || k.startsWith(op.targetPrefix)) {
                    touched = true;
                    break;
                }
            } else if (op.kind == Change::Remove) {
                if (k == op.path || k.startsWith(op.pathPrefix)) {
                    touched = true;
                    break;
                }
            } else if (k == op.path) {
                touched = true;
                break;
            }
        }
    }
    if (!touched) {
        for (QString *out : std::as_const(emptyCaptures))
            out->clear();
        for (const Op &op : std::as_const(ops))
            if (op.captured)
                op.captured->clear();
        return true;
    }

    const QString filePath = storageFile();
    QDir().mkpath(QFileInfo(filePath).absolutePath());
    QLockFile lock(filePath + QStringLiteral(".lock"));
    lock.setStaleLockTime(5000);
    if (!lock.lock())
        return false;

    bool existed = false;
    bool ok = false;
    const QHash<QString, QString> disk = readFile(filePath, &existed, &ok);
    if (!ok)
        return false;

    QHash<QString, QString> updated = disk;
    QList<QPair<QString *, QString>> captures;
    for (const Op &op : std::as_const(ops)) {
        switch (op.kind) {
        case Change::Rename: {
            if (updated.isEmpty())
                break;
            QHash<QString, QString> next;
            next.reserve(updated.size());
            for (auto it = updated.cbegin(); it != updated.cend(); ++it) {
                const QString &k = it.key();
                if (k == op.path)
                    next.insert(op.target, it.value());
                else if (k.startsWith(op.pathPrefix))
                    next.insert(op.targetPrefix + k.mid(op.pathPrefix.size()), it.value());
                else if (k == op.target || k.startsWith(op.targetPrefix))
                    continue;
                else
                    next.insert(k, it.value());
            }
            updated = std::move(next);
            break;
        }
        case Change::Remove:
            if (op.captured)
                captures.append({op.captured, updated.value(op.path)});
            for (auto it = updated.begin(); it != updated.end();) {
                const QString &k = it.key();
                if (k == op.path || k.startsWith(op.pathPrefix))
                    it = updated.erase(it);
                else
                    ++it;
            }
            break;
        case Change::Set:
            if (op.target.isEmpty())
                updated.remove(op.path);
            else
                updated.insert(op.path, op.target);
            break;
        }
    }

    if (updated != disk || (!existed && !updated.isEmpty())) {
        if (!writeFile(filePath, updated))
            return false;
    }

    for (QString *out : std::as_const(emptyCaptures))
        out->clear();
    for (const auto &[out, value] : std::as_const(captures))
        *out = value;

    const QHash<QString, QString> previous = std::move(m_labels);
    m_labels = std::move(updated);
    m_loadedPath = filePath;
    m_loaded = true;
    watchStorage(filePath);

    const QStringList affected = diffPaths(previous, m_labels);
    if (!affected.isEmpty())
        emit changed(affected);
    return true;
}

void Labels::renamed(const QString &from, const QString &to) {
    applyChanges({{Change::Rename, from, to}});
}

void Labels::renamed(const QList<QPair<QString, QString>> &moves) {
    QList<Change> changes;
    changes.reserve(moves.size());
    for (const auto &[from, to] : moves)
        changes.append({Change::Rename, from, to});
    applyChanges(changes);
}

void Labels::removed(const QStringList &paths) {
    QList<Change> changes;
    changes.reserve(paths.size());
    for (const QString &path : paths)
        changes.append({Change::Remove, path, {}});
    applyChanges(changes);
}
