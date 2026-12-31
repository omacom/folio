#include "folderorder.h"

#include "pathwatch.h"

#include <algorithm>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QMutex>
#include <QSaveFile>
#include <QSettings>
#include <utility>

namespace {
using Orders = QHash<QString, QStringList>;

QMutex s_mutex;
QString s_file;
struct {
    QString file;
    QDateTime modified;
    qint64 size = 0;
    // Whether the file was read, or isn't there yet. One that's damaged or
    // can't be read isn't empty, so it's never written over.
    bool sound = false;
    Orders orders;
    std::shared_ptr<const QHash<QString, int>> ranks = std::make_shared<QHash<QString, int>>();
} s_cache;

QString filePath() {
    return s_file.isEmpty() ? QFileInfo(QSettings().fileName()).absolutePath() + "/order.json" : s_file;
}

QString joined(const QString &folder, const QString &name) {
    return folder.endsWith('/') ? folder + name : folder + '/' + name;
}

bool read(const QString &file, Orders &orders) {
    QFile in(file);
    if (!in.exists())
        return true;
    if (!in.open(QIODevice::ReadOnly))
        return false;
    QJsonParseError error;
    const QJsonDocument saved = QJsonDocument::fromJson(in.readAll(), &error);
    if (in.error() != QFileDevice::NoError || error.error != QJsonParseError::NoError || !saved.isObject())
        return false;
    const QJsonObject root = saved.object();
    for (auto it = root.begin(); it != root.end(); ++it)
        orders.insert(it.key(), it.value().toVariant().toStringList());
    return true;
}

// Read again only when the file changed, as another Folio may have done.
// While it can't be read, the orders last known stay in use.
void refresh() {
    const QString file = filePath();
    const QFileInfo info(file);
    const QDateTime modified = info.lastModified();
    const qint64 size = info.size();
    if (s_cache.sound && s_cache.file == file && s_cache.modified == modified && s_cache.size == size)
        return;
    Orders orders;
    const bool sound = read(file, orders);
    if (!sound && s_cache.file == file) {
        s_cache.sound = false;
        return;
    }
    auto ranks = std::make_shared<QHash<QString, int>>();
    for (auto it = orders.cbegin(); it != orders.cend(); ++it)
        for (int i = 0; i < it->size(); ++i)
            ranks->insert(joined(it.key(), it->at(i)), i);
    s_cache = {file, modified, size, sound, std::move(orders), std::move(ranks)};
}

QString currentFile() {
    QMutexLocker locker(&s_mutex);
    return filePath();
}

Orders currentOrders() {
    QMutexLocker locker(&s_mutex);
    refresh();
    return s_cache.orders;
}

// Reads, changes and writes the orders under a lock, so another Folio doing
// the same at once loses nothing. The wait is short, as the window waits too,
// and is over before the mutex is held, as listings read under that.
template <typename Change>
bool update(Change &&change) {
    const QString file = currentFile();
    QDir().mkpath(QFileInfo(file).absolutePath());
    QLockFile lock(file + ".lock");
    if (!lock.tryLock(1000))
        return false;
    QMutexLocker locker(&s_mutex);
    refresh();
    if (!s_cache.sound)
        return false;
    Orders orders = s_cache.orders;
    change(orders);
    QJsonObject root;
    for (auto it = orders.cbegin(); it != orders.cend(); ++it)
        root.insert(it.key(), QJsonArray::fromStringList(*it));
    const QByteArray json = QJsonDocument(root).toJson();
    QSaveFile out(file);
    if (!out.open(QIODevice::WriteOnly) || out.write(json) != json.size() || !out.commit())
        return false;
    s_cache.sound = false;
    refresh();
    return true;
}

QString problem() {
    return FolderOrder::tr("Couldn't save the custom order to %1.").arg(QDir::toNativeSeparators(currentFile()));
}
}

FolderOrder::FolderOrder() : m_announced(currentOrders()) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_debounce.start(); });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_debounce.start(); });
    connect(&m_debounce, &QTimer::timeout, this, &FolderOrder::announce);
    armPathWatch(m_watcher, {currentFile()}, true);
}

FolderOrder &FolderOrder::instance() {
    static FolderOrder order;
    return order;
}

// Tells of each folder whose order isn't the one last told of.
void FolderOrder::announce() {
    armPathWatch(m_watcher, {currentFile()}, true);
    const Orders before = std::exchange(m_announced, currentOrders());
    const Orders now = m_announced;
    QStringList folders = now.keys();
    for (auto it = before.cbegin(); it != before.cend(); ++it)
        if (!now.contains(it.key()))
            folders << it.key();
    for (const QString &folder : std::as_const(folders))
        if (before.value(folder) != now.value(folder))
            emit changed(folder);
}

std::shared_ptr<const QHash<QString, int>> FolderOrder::ranks() {
    QMutexLocker locker(&s_mutex);
    refresh();
    return s_cache.ranks;
}

QStringList FolderOrder::names(const QString &folder) {
    return currentOrders().value(folder);
}

QString FolderOrder::set(const QString &folder, const QStringList &names) {
    if (!update([&](Orders &orders) { orders.insert(folder, names); }))
        return problem();
    instance().announce();
    return {};
}

QString FolderOrder::insert(const QString &folder, const QStringList &shown, const QStringList &arrived,
                            const QString &anchor, bool after, bool foldersFirst) {
    const bool saved = update([&](Orders &orders) {
        const QStringList placed = orders.value(folder);
        QStringList all;
        for (const QString &name : shown)
            if (!placed.contains(name))
                all << name;
        all << placed;
        // Where it was dropped is judged in the order shown, which with folders
        // first isn't the order saved: grouping mustn't be written down.
        const auto group = [&](const QString &name) { return foldersFirst && QFileInfo(QDir(folder).filePath(name)).isDir(); };
        QStringList view = all;
        if (foldersFirst)
            std::stable_partition(view.begin(), view.end(), group);
        QStringList before, behind;
        bool found = false;
        for (const QString &name : std::as_const(view)) {
            const bool moving = arrived.contains(name);
            const bool here = name == anchor;
            if (here)
                found = true;
            if (!moving)
                (!found || (here && after) ? before : behind) << name;
        }
        if (!found)
            return;
        QStringList names = all;
        for (const QString &name : arrived)
            names.removeAll(name);
        // Each lands beside the nearest of its own kind, as only those show
        // next to it while folders are first.
        for (const bool dirs : {true, false}) {
            QStringList kind;
            for (const QString &name : arrived)
                if (group(name) == dirs)
                    kind << name;
            if (kind.isEmpty())
                continue;
            int at = int(names.size());
            const auto next = std::find_if(behind.cbegin(), behind.cend(), [&](const QString &n) { return group(n) == dirs; });
            const auto last = std::find_if(before.crbegin(), before.crend(), [&](const QString &n) { return group(n) == dirs; });
            if (next != behind.cend())
                at = int(names.indexOf(*next));
            else if (last != before.crend())
                at = int(names.indexOf(*last)) + 1;
            for (const QString &name : std::as_const(kind))
                names.insert(at++, name);
        }
        orders.insert(folder, names);
    });
    if (!saved)
        return problem();
    instance().announce();
    return {};
}

QString FolderOrder::renamed(const QString &from, const QString &to) {
    const QFileInfo before(from), after(to);
    const QString folder = before.absolutePath();
    if (folder != after.absolutePath())
        return {};
    const auto under = [&](const QString &key) { return key == from || key.startsWith(from + '/'); };
    const Orders orders = currentOrders();
    bool placed = orders.value(folder).contains(before.fileName());
    for (auto it = orders.cbegin(); !placed && it != orders.cend(); ++it)
        placed = under(it.key());
    if (!placed)
        return {};
    const bool saved = update([&](Orders &orders) {
        if (const auto it = orders.find(folder); it != orders.end() && it->contains(before.fileName())) {
            it->removeAll(after.fileName());
            it->replace(it->indexOf(before.fileName()), after.fileName());
        }
        for (const QString &key : orders.keys())
            if (under(key))
                orders.insert(to + key.mid(from.size()), orders.take(key));
    });
    if (!saved)
        return problem();
    instance().announce();
    return {};
}

void FolderOrder::setFile(const QString &file) {
    {
        QMutexLocker locker(&s_mutex);
        s_file = file;
        s_cache = {};
        s_cache.ranks = std::make_shared<QHash<QString, int>>();
    }
    instance().announce();
}
