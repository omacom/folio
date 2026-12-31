#include "foldermodel.h"
#include "fileops.h"

#include <QCache>
#include <QCollator>
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QRegularExpression>
#include <QStringConverter>
#include <QTimeZone>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>
#include <QUrl>
#include <QStandardPaths>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QMimeDatabase>
#include <QLockFile>
#include <QMutex>
#include <QPair>
#include <QSaveFile>
#include <QScopeGuard>
#include <QtConcurrent>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <deque>
#include <numeric>
#include <optional>
#include <set>
#include <utility>
#include <vector>
#include <tuple>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/vfs.h>

static QString desktopRecentFile() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
        + QStringLiteral("/recently-used.xbel");
}

FolderModel::FolderModel(QObject *parent) : QAbstractListModel(parent) {
    // Copies, saves and downloads change a folder in bursts; wait for the
    // burst to settle instead of relisting on every event.
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(250);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString &dir) {
        // A folder holding recent files changes for much else (a download,
        // a shell's history): Recents are read again only when one of
        // their files there did. A folder dropped from the watch can still
        // have an event on its way.
        if (m_path == recentPath() && dir != QFileInfo(recentFile()).absolutePath()) {
            const auto it = m_recentFolders.constFind(dir);
            if (it == m_recentFolders.cend())
                return;
            for (const QString &path : *it)
                m_recentPending.insert(path);
            // Not put off again by each event: a busy folder would never let
            // the look happen.
            if (!m_recentCheck.isActive())
                m_recentCheck.start();
            return;
        }
        if (m_path == recentPath()) {
            const QString file = recentFile();
            // Ignore migration lock churn when Folio's file still doesn't exist.
            if (!QFileInfo::exists(file))
                return;
            if (!m_watcher.files().contains(file))
                m_watcher.addPath(file);
            const QString desktop = desktopRecentFile();
            if (m_watcher.files().contains(desktop))
                m_watcher.removePath(desktop);
        }
        m_debounce.start();
    });
    m_recentCheck.setSingleShot(true);
    m_recentCheck.setInterval(250);
    connect(&m_recentCheck, &QTimer::timeout, this, [this] {
        const QStringList paths(m_recentPending.begin(), m_recentPending.end());
        m_recentPending.clear();
        checkRecent(paths);
    });
    // Recents' file is replaced atomically on update, so it's watched again
    // after each change.
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this](const QString &file) {
        m_debounce.start();
        if (!m_watcher.files().contains(file) && QFileInfo::exists(file))
            m_watcher.addPath(file);
    });
    connect(&m_debounce, &QTimer::timeout, this, &FolderModel::reload);
    m_staleClear.setSingleShot(true);
    m_staleClear.setInterval(150);
    connect(&m_staleClear, &QTimer::timeout, this, &FolderModel::clearEntries);
    connect(this, &FolderModel::pathChanged, this, &FolderModel::expandableChanged);
    connect(this, &FolderModel::queryChanged, this, &FolderModel::expandableChanged);
    connect(this, &FolderModel::narrowChanged, this, &FolderModel::expandableChanged);
}

// Generations start at 1, so 0 stops any search or folder count still
// running for this model.
FolderModel::~FolderModel() {
    *m_latest = 0;
    *m_latestCount = 0;
}

// Never deleted, like Places', so a dead mount can't stop Folio quitting: a listing
// gets a second to finish, and one stuck longer may still meet destroyed statics.
QThreadPool &FolderModel::listingPool() {
    static QThreadPool *const pool = [] {
        qAddPostRoutine([] { listingPool().waitForDone(1000); });
        auto *p = new QThreadPool;
        // Eight, not the CPU count, so a few folders stuck on dead mounts leave others listing.
        p->setMaxThreadCount(8);
        return p;
    }();
    return *pool;
}

// Recent listings, shared by every model (the window's folder and each
// column), so stepping back and forth or opening a column for a folder just
// seen shows it in the same frame instead of an old or empty one. Each is
// re-read in the background and only replaced when something changed.
static QCache<QString, QVector<FolderModel::Entry>> &recentListings() {
    static QCache<QString, QVector<FolderModel::Entry>> cache(64);
    return cache;
}

// The language is part of it: names sort by its alphabet.
QString FolderModel::cacheKey() const {
    return m_path + '\n' + (m_showHidden ? "h" : "") + '\n' + m_sort + '\n' + (m_foldersFirst ? "f" : "") + '\n'
           + QLocale().name() + '\n' + m_filter.join('\n');
}

void FolderModel::remember() {
    // Search results are a moment's question, and Recents can be cleared or
    // updated from another pane/process, so neither is cached across visits.
    if (!m_query.isEmpty() || m_path == recentPath())
        return;
    // The folder's own items: what's opened in place is closed on coming
    // back.
    auto *own = new QVector<Entry>;
    for (const Entry &e : m_narrow.isEmpty() ? m_entries : m_listed)
        if (e.depth == 0)
            own->push_back(e);
    recentListings().insert(cacheKey(), own);
}

// Track existence and link targets so replacing a link moves its watch.
// Changes to size or modification time leave the Recents list alone.
QString FolderModel::recentState(const QString &path, bool follow) {
    const QByteArray name = QFile::encodeName(path);
    struct stat st;
    if (::lstat(name.constData(), &st) != 0)
        return {};
    if (S_ISDIR(st.st_mode))
        return QStringLiteral("folder");
    if (!S_ISLNK(st.st_mode))
        return QStringLiteral("file");
    const QString targetPath = QFile::symLinkTarget(path);
    if (!follow)
        return QStringLiteral("link: ") + targetPath;
    struct stat target;
    return (::stat(name.constData(), &target) == 0
                ? QStringLiteral("link -> there: ") : QStringLiteral("link -> gone: ")) + targetPath;
}

// Recents watch the folders their files are in (as well as the list of
// them), so a file trashed, renamed or brought back shows at once.
void FolderModel::watchRecentFolders(const RecentWatch &watch) {
    // The paths not watched for till now: an event for one, during the
    // listing, went by. And those whose state the listing read differently:
    // a look made meanwhile (an undo, say) compared against the old state,
    // and may have found nothing changed that's changed now.
    QSet<QString> fresh;
    for (auto it = watch.states.begin(); it != watch.states.end(); ++it)
        if (auto old = m_recentStates.constFind(it.key()); old == m_recentStates.cend() || *old != it.value())
            fresh.insert(it.key());
    m_recentFolders = watch.folders;
    m_recentStates = watch.states;
    const QStringList watchedList = m_watcher.directories();
    const QSet<QString> watched(watchedList.begin(), watchedList.end());
    // The folder of Recents' own list is watched for it, not for a file.
    const QString own = QFileInfo(recentFile()).absolutePath();
    QStringList gone, added;
    for (const QString &dir : watched)
        if (!watch.folders.contains(dir) && dir != own)
            gone << dir;
    for (auto it = watch.folders.begin(); it != watch.folders.end(); ++it)
        if (!watched.contains(it.key()))
            added << it.key();
    if (!gone.isEmpty())
        m_watcher.removePaths(gone);
    // One that can't be watched (gone since, or no watches left) isn't
    // tried again until a listing finds it anew.
    if (!added.isEmpty())
        for (const QString &failed : m_watcher.addPaths(added)) {
            m_recentFolders.remove(failed);
            added.removeAll(failed);
        }
    // The states were taken before the listing, and a folder only watched
    // from now on told nothing done since: its files are looked at again,
    // with those new to a folder watched before.
    for (const QString &dir : std::as_const(added))
        for (const QString &path : watch.folders.value(dir))
            fresh.insert(path);
    for (const QString &path : std::as_const(fresh))
        m_recentPending.insert(path);
    if (!m_recentPending.isEmpty() && !m_recentCheck.isActive())
        m_recentCheck.start();
}

// Looks at `paths` off the window's thread (a link can point to a drive
// that's stopped answering), and reads Recents again if any changed.
void FolderModel::checkRecent(const QStringList &paths) {
    // One look at a time: what's told meanwhile waits for it.
    if (m_recentChecking) {
        for (const QString &path : paths)
            m_recentPending.insert(path);
        return;
    }
    // A path no longer watched for (a listing since let it go) is passed over.
    QHash<QString, QString> known;
    for (const QString &path : paths)
        if (const auto it = m_recentStates.constFind(path); it != m_recentStates.cend())
            known.insert(path, *it);
    if (known.isEmpty())
        return;
    const quint64 generation = m_generation;
    m_recentChecking = true;
    auto *watcher = new QFutureWatcher<bool>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, generation] {
        watcher->deleteLater();
        m_recentChecking = false;
        // A listing since took the states afresh.
        if (watcher->result() && generation == m_generation && m_path == recentPath())
            reload();
        else if (!m_recentPending.isEmpty() && !m_recentCheck.isActive())
            m_recentCheck.start();
    });
    watcher->setFuture(QtConcurrent::run(&FolderModel::listingPool(), [known] {
        // A link is followed only where it was when watched: on this
        // machine's own drive.
        for (auto it = known.begin(); it != known.end(); ++it)
            if (recentState(it.key(), it.value().startsWith(QLatin1String("link -> "))) != it.value())
                return true;
        return false;
    }));
}

bool FolderModel::sameListing(const QVector<Entry> &a, const QVector<Entry> &b) {
    if (a.size() != b.size())
        return false;
    // By path, not name: a folder copied with cp -a or rsync lists the same
    // names, sizes and times as the one it came from.
    for (int i = 0; i < a.size(); ++i)
        // Name, subtitle, icon and details too: a plugin's item keeps its
        // path (its id) when they change.
        if (a[i].path != b[i].path || a[i].size != b[i].size || a[i].modified != b[i].modified
            || a[i].isDir != b[i].isDir || a[i].kind != b[i].kind || a[i].mime != b[i].mime
            || a[i].name != b[i].name || a[i].extension != b[i].extension
            || a[i].icon != b[i].icon || a[i].details != b[i].details || a[i].depth != b[i].depth)
            return false;
    return true;
}

void FolderModel::setEntries(const QVector<Entry> &entries) {
    beginResetModel();
    if (m_narrow.isEmpty()) {
        m_entries = entries;
        m_listed.clear();
    } else {
        m_listed = entries;
        m_entries = narrowed(entries, m_narrow);
    }
    m_pathIndexDirty = true;
    endResetModel();
    emit countChanged();
}

void FolderModel::ensurePathIndex() const {
    if (!m_pathIndexDirty)
        return;
    m_pathIndex.clear();
    m_pathIndex.reserve(m_entries.size());
    for (int row = 0; row < m_entries.size(); ++row)
        m_pathIndex.insert(m_entries[row].path, row);
    m_pathIndexDirty = false;
}

void FolderModel::clearEntries() {
    m_staleClear.stop();
    if (!m_entries.isEmpty() || !m_listed.isEmpty())
        setEntries({});
}

int FolderModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_entries.size();
}

QVariant FolderModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() >= m_entries.size())
        return {};
    const Entry &e = m_entries.at(index.row());
    switch (role) {
    case NameRole: return e.name;
    case PathRole: return e.path;
    case IsDirRole: return e.isDir;
    case SizeRole: return e.size;
    case ModifiedRole: return e.modified;
    case KindRole: return e.kind;
    case MimeRole: return e.mime;
    case ExtensionRole: return e.extension;
    case ItemCountRole: return e.itemCount;
    case SelectedRole: return m_selected.contains(e.path);
    case IconRole: return e.icon;
    case DepthRole: return e.depth;
    case ExpandedRole: return m_expanded.contains(e.path);
    }
    return {};
}

QHash<int, QByteArray> FolderModel::roleNames() const {
    return {
        {NameRole, "name"}, {PathRole, "path"}, {IsDirRole, "isDir"}, {SizeRole, "size"},
        {ModifiedRole, "modified"}, {KindRole, "kind"}, {MimeRole, "mime"},
        {ExtensionRole, "extension"}, {ItemCountRole, "itemCount"}, {SelectedRole, "selected"},
        {IconRole, "icon"}, {DepthRole, "depth"}, {ExpandedRole, "expanded"},
    };
}

void FolderModel::classBegin() {
    m_parsing = true;
}

void FolderModel::componentComplete() {
    m_parsing = false;
    if (!m_path.isEmpty())
        loadPath();
}

void FolderModel::setShowHidden(bool show) {
    if (show == m_showHidden)
        return;
    m_showHidden = show;
    emit showHiddenChanged();
    if (!m_parsing)
        reload();
}

void FolderModel::setSortMode(const QString &sort) {
    if (sort == m_sort || !sortModes().contains(sort))
        return;
    m_sort = sort;
    emit sortModeChanged();
    if (!m_parsing)
        reload();
}

void FolderModel::setFoldersFirst(bool foldersFirst) {
    if (foldersFirst == m_foldersFirst)
        return;
    m_foldersFirst = foldersFirst;
    emit foldersFirstChanged();
    if (!m_parsing)
        reload();
}

void FolderModel::setPath(const QString &path, const QString &sort, bool foldersFirst) {
    const bool resort = sort != m_sort && sortModes().contains(sort);
    if (resort) {
        m_sort = sort;
        emit sortModeChanged();
    }
    const bool groupChanged = foldersFirst != m_foldersFirst;
    if (groupChanged) {
        m_foldersFirst = foldersFirst;
        emit foldersFirstChanged();
    }
    const QString clean = path.isEmpty() || isView(path) ? path : QDir::cleanPath(path);
    if (clean != m_path)
        setPath(clean);
    else if ((resort || groupChanged) && !m_parsing)
        reload();
}

void FolderModel::setQuery(const QString &query) {
    if (query == m_query)
        return;
    m_query = query;
    // A search lists matches of its own, from every folder below.
    const bool clearedNarrow = !m_query.isEmpty() && !m_narrow.isEmpty();
    if (clearedNarrow) {
        m_narrow.clear();
        m_listed.clear();
    }
    // Search results are a flat list.
    if (!m_query.isEmpty())
        forgetExpanded();
    if (clearedNarrow)
        emit narrowChanged();
    emit queryChanged();
    setSelected({});
    if (m_parsing)
        return;
    // Back to the folder: its remembered listing shows at once.
    if (m_query.isEmpty()) {
        if (const auto *cached = recentListings().object(cacheKey()))
            setEntries(*cached);
    }
    reload();
}

bool FolderModel::startsNarrowing(const QString &text) {
    if (text.isEmpty())
        return false;
    // One character, which outside the Basic Multilingual Plane is two
    // UTF-16 units.
    const QList<uint> chars = text.toUcs4();
    return chars.size() == 1 && QChar::isLetterOrNumber(chars.first());
}

void FolderModel::setNarrow(const QString &narrow) {
    if (narrow == m_narrow)
        return;
    // A search's matches aren't narrowed: its query is typed instead.
    if (!narrow.isEmpty() && !m_query.isEmpty())
        return;
    if (m_narrow.isEmpty()) {
        // Narrowing starts from the folder as it's shown, its folder counts
        // included; folders opened in place close, as for a search. If the
        // previous folder is still on screen while a new one loads, don't
        // carry its stale rows into the filter.
        m_listed.clear();
        if (m_staleClear.isActive()) {
            m_staleClear.stop();
        } else {
            for (const Entry &e : std::as_const(m_entries))
                if (e.depth == 0)
                    m_listed.push_back(e);
        }
        forgetExpanded();
    }
    m_narrow = narrow;
    beginResetModel();
    if (m_narrow.isEmpty()) {
        m_entries = std::move(m_listed);
        m_listed.clear();
    } else {
        m_entries = narrowed(m_listed, m_narrow);
    }
    m_pathIndexDirty = true;
    endResetModel();
    emit countChanged();
    // What's no longer shown is no longer selected, so nothing out of sight
    // is copied, moved or deleted.
    pruneSelection();
    emit narrowChanged();
    // Folders counted while out of sight are counted again.
    if (m_narrow.isEmpty() && !m_loading)
        countFolders(m_generation);
}

void FolderModel::setItems(const QVariantList &items) {
    if (items == m_items)
        return;
    m_items = items;
    emit itemsChanged();
    // A plugin's view follows its polls.
    if (!m_parsing && isPluginView(m_path))
        reload();
}

void FolderModel::setFilter(const QStringList &filter) {
    if (filter == m_filter)
        return;
    m_filter = filter;
    emit filterChanged();
    if (!m_parsing)
        reload();
}

void FolderModel::setPath(const QString &path) {
    const QString clean = path.isEmpty() || isView(path) ? path : QDir::cleanPath(path);
    if (clean == m_path)
        return;
    if (!m_watcher.directories().isEmpty())
        m_watcher.removePaths(m_watcher.directories());
    if (!m_watcher.files().isEmpty())
        m_watcher.removePaths(m_watcher.files());
    m_path = clean;
    m_recountAll = false;
    m_recentFolders.clear();
    m_recentStates.clear();
    m_recentPending.clear();
    m_recentCheck.stop();
    m_expanded.clear();
    m_open.clear();
    // Narrowing is of one folder's items; going elsewhere ends it.
    const bool narrowed = !m_narrow.isEmpty();
    m_narrow.clear();
    m_listed.clear();
    emit pathChanged();
    if (narrowed)
        emit narrowChanged();
    // A search is of one folder; going elsewhere ends it.
    if (!m_parsing && !m_query.isEmpty()) {
        m_query.clear();
        emit queryChanged();
    }
    setSelected({});
    if (!m_parsing)
        loadPath();
}

void FolderModel::loadPath() {
    // The old folder stays up while the new one is read, which locally takes
    // a few milliseconds: swapping straight from one to the other avoids an
    // empty frame between them. A slow listing (another machine's) clears it
    // after a moment, so the old folder never lingers under the new path.
    // An empty path is a column with nothing to show yet.
    if (m_path.isEmpty()) {
        // What's still being read is for the folder left behind.
        ++m_generation;
        *m_latest = m_generation;
        ++m_countGeneration;
        *m_latestCount = m_countGeneration;
        m_recountAll = false;
        setLoading(false);
        setError({});
        clearEntries();
        return;
    }
    if (m_query.isEmpty()) {
        if (const auto *cached = recentListings().object(cacheKey())) {
            m_staleClear.stop();
            setEntries(*cached);
            setError({});
            emit loaded();
        } else {
            m_staleClear.start();
        }
    }
    // Plugins' views have nothing to watch: their plugins are polled. Recents
    // also watches its parent because its first listing may create the file,
    // and QSaveFile replaces it by renaming a temporary file into place.
    if (!isPluginView(m_path)) {
        if (m_path == recentPath()) {
            const QString file = recentFile();
            const QString directory = QFileInfo(file).absolutePath();
            QDir().mkpath(directory);
            m_watcher.addPath(directory);
            if (QFileInfo::exists(file))
                m_watcher.addPath(file);
            else if (const QString desktop = desktopRecentFile(); QFileInfo::exists(desktop))
                m_watcher.addPath(desktop);
        } else {
            m_watcher.addPath(m_path);
        }
    }
    reload();
}

namespace {

// Pre-compiled representation of a file chooser filter so filtering a folder
// of thousands of files compiles each glob once and checks MIME inheritance
// at most once per unique MIME type.
struct CompiledFilter {
    bool empty = true;
    bool matchAll = false;
    bool needsMime = false;
    QList<QRegularExpression> nameGlobs;
    QStringList mimeGroups;
    QStringList mimeTypes;
    mutable QHash<QString, bool> mimeCache;

    explicit CompiledFilter(const QStringList &filter) : empty(filter.isEmpty()) {
        for (const QString &pattern : filter) {
            if (!pattern.contains(QLatin1Char('/'))) {
                nameGlobs.push_back(QRegularExpression::fromWildcard(pattern, Qt::CaseInsensitive));
            } else if (pattern == QLatin1String("*/*")) {
                matchAll = true;
            } else if (pattern.endsWith(QLatin1String("/*"))) {
                mimeGroups.push_back(pattern.chopped(1));
                needsMime = true;
            } else {
                mimeTypes.push_back(pattern);
                needsMime = true;
            }
        }
    }

    bool matches(const FolderModel::Entry &entry) const {
        if (empty || matchAll || entry.isDir)
            return true;
        if (!nameGlobs.isEmpty()) {
            const qsizetype slash = entry.path.lastIndexOf(QLatin1Char('/'));
            const QStringView name = slash >= 0 ? QStringView(entry.path).mid(slash + 1) : QStringView(entry.path);
            for (const QRegularExpression &re : nameGlobs)
                if (re.matchView(name).hasMatch())
                    return true;
        }
        if (!needsMime)
            return false;
        if (const auto it = mimeCache.constFind(entry.mime); it != mimeCache.cend())
            return *it;
        bool ok = false;
        for (const QString &group : mimeGroups) {
            if (entry.mime.startsWith(group)) {
                ok = true;
                break;
            }
        }
        if (!ok) {
            const QMimeType type = QMimeDatabase().mimeTypeForName(entry.mime);
            for (const QString &group : mimeGroups) {
                for (const QString &parent : type.allAncestors()) {
                    if (parent.startsWith(group)) {
                        ok = true;
                        break;
                    }
                }
                if (ok)
                    break;
            }
            if (!ok) {
                for (const QString &pattern : mimeTypes) {
                    if (type.inherits(pattern)) {
                        ok = true;
                        break;
                    }
                }
            }
        }
        mimeCache.insert(entry.mime, ok);
        return ok;
    }
};

// Reads shared-mime-info's globs2 files once so simple single-extension
// filenames (like photo.jpg or main.cpp) can be resolved from a per-thread
// extension cache without calling QMimeDatabase's glob matcher on every file,
// while literal names (CMakeLists.txt, Makefile), compound extensions
// (*.tar.gz) and special wildcard globs still fall through to QMimeDatabase.
struct SpecialGlobs {
    bool available = false;
    QSet<QString> literals;
    QStringList prefixes;
    QSet<QString> wildcardExts;
    QList<QRegularExpression> extraRegexes;

    SpecialGlobs() {
        const QStringList files = QStandardPaths::locateAll(QStandardPaths::GenericDataLocation,
                                                            QStringLiteral("mime/globs2"));
        for (const QString &filePath : files) {
            QFile file(filePath);
            if (!file.open(QIODevice::ReadOnly))
                continue;
            available = true;
            while (!file.atEnd()) {
                const QByteArray raw = file.readLine().trimmed();
                if (raw.isEmpty() || raw.startsWith('#'))
                    continue;
                const QList<QByteArray> fields = raw.split(':');
                if (fields.size() < 3)
                    continue;
                const QString pattern = QString::fromUtf8(fields.at(2));
                if (pattern.isEmpty())
                    continue;
                // Simple *.ext pattern (single dot, no extra wildcards).
                if (pattern.startsWith(QLatin1String("*."))) {
                    const QStringView ext = QStringView(pattern).mid(2);
                    const bool plainExt = !ext.isEmpty() && !ext.contains(QLatin1Char('.'))
                                          && !ext.contains(QLatin1Char('*')) && !ext.contains(QLatin1Char('?'))
                                          && !ext.contains(QLatin1Char('['));
                    if (plainExt)
                        continue;
                    // Compound extension like *.tar.gz is already excluded by the single-dot check.
                    if (ext.contains(QLatin1Char('.')))
                        continue;
                    extraRegexes.push_back(QRegularExpression::fromWildcard(pattern, Qt::CaseInsensitive));
                    continue;
                }
                const bool hasWildcard = pattern.contains(QLatin1Char('*')) || pattern.contains(QLatin1Char('?'))
                                         || pattern.contains(QLatin1Char('['));
                if (!hasWildcard) {
                    literals.insert(pattern.toLower());
                } else if (pattern.endsWith(QLatin1Char('*')) && pattern.indexOf(QLatin1Char('*')) == pattern.size() - 1
                           && !pattern.contains(QLatin1Char('?')) && !pattern.contains(QLatin1Char('['))) {
                    prefixes.push_back(pattern.chopped(1).toLower());
                } else {
                    const qsizetype dot = pattern.lastIndexOf(QLatin1Char('.'));
                    if (dot >= 0) {
                        const QString ext = pattern.mid(dot + 1);
                        if (!ext.isEmpty() && !ext.contains(QLatin1Char('*')) && !ext.contains(QLatin1Char('?'))
                            && !ext.contains(QLatin1Char('['))) {
                            wildcardExts.insert(ext.toLower());
                            continue;
                        }
                    }
                    // Patterns like *~, *%, *,v only match non-alphanumeric tails.
                    extraRegexes.push_back(QRegularExpression::fromWildcard(pattern, Qt::CaseInsensitive));
                }
            }
        }
    }
};

const SpecialGlobs &specialGlobs() {
    static const SpecialGlobs globs;
    return globs;
}

bool isSimpleExtCandidate(const QString &name, qsizetype dot, const QString &ext, const SpecialGlobs &globs) {
    if (!globs.available || dot <= 0 || ext.isEmpty())
        return false;
    // Any earlier dot could match a compound glob (*.tar.gz, *.d.ts).
    if (QStringView(name).left(dot).contains(QLatin1Char('.')))
        return false;
    for (const QChar c : ext)
        if (!((c >= QLatin1Char('a') && c <= QLatin1Char('z')) || (c >= QLatin1Char('A') && c <= QLatin1Char('Z'))
              || (c >= QLatin1Char('0') && c <= QLatin1Char('9'))))
            return false;
    const QString lowerExt = ext.toLower();
    if (globs.wildcardExts.contains(lowerExt))
        return false;
    const QString lower = name.toLower();
    if (globs.literals.contains(lower))
        return false;
    for (const QString &prefix : globs.prefixes)
        if (lower.startsWith(prefix))
            return false;
    for (const QRegularExpression &re : globs.extraRegexes)
        if (re.match(name).hasMatch())
            return false;
    return true;
}

std::pair<QString, QString> mimeAndKindForName(const QString &name, const QMimeDatabase &mimes,
                                               qsizetype dot, const QString &ext) {
    const SpecialGlobs &globs = specialGlobs();
    if (isSimpleExtCandidate(name, dot, ext, globs)) {
        thread_local QHash<QString, std::pair<QString, QString>> extCache;
        if (const auto it = extCache.constFind(ext); it != extCache.cend())
            return *it;
        const QString mime = mimes.mimeTypeForFile(QLatin1String("x.") + ext, QMimeDatabase::MatchExtension).name();
        const QString kind = FolderModel::kindForMime(mime, ext);
        const std::pair<QString, QString> result{mime, kind};
        if (extCache.size() > 4096)
            extCache.clear();
        extCache.insert(ext, result);
        return result;
    }
    const QString mime = mimes.mimeTypeForFile(name, QMimeDatabase::MatchExtension).name();
    return {mime, FolderModel::kindForMime(mime, ext)};
}

inline bool skipDotEntry(const char *name, bool showHidden) {
    if (name[0] != '.')
        return false;
    return !showHidden || name[1] == '\0' || (name[1] == '.' && name[2] == '\0');
}

bool statEntry(int dfd, const char *name, struct stat *st, int *linkError) {
    *linkError = 0;
    if (::fstatat(dfd, name, st, 0) == 0)
        return true;
    *linkError = errno;
    return ::fstatat(dfd, name, st, AT_SYMLINK_NOFOLLOW) == 0;
}

FolderModel::Entry entryFromStat(const QString &name, const QString &fullPath, const struct stat *st,
                                 const QMimeDatabase &mimes, int linkError = 0) {
    FolderModel::Entry e;
    e.name = name;
    e.path = fullPath;
    const bool brokenLink = st && S_ISLNK(st->st_mode);
    e.isDir = st && S_ISDIR(st->st_mode);
    e.size = brokenLink ? -1 : (!st || e.isDir) ? 0 : qint64(st->st_size);
    if (st)
        e.modified = QDateTime::fromMSecsSinceEpoch(qint64(st->st_mtim.tv_sec) * 1000LL
                                                    + qint64(st->st_mtim.tv_nsec) / 1000000LL,
                                                    QTimeZone::UTC);
    if (e.isDir) {
        e.mime = QStringLiteral("inode/directory");
        e.kind = QStringLiteral("folder");
    } else if (brokenLink) {
        e.mime = QStringLiteral("inode/symlink");
        e.kind = FolderModel::linkKindForError(linkError);
    } else {
        const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
        const QString ext = dot >= 0 ? name.mid(dot + 1) : QString();
        auto [mime, kind] = mimeAndKindForName(name, mimes, dot, ext);
        e.mime = std::move(mime);
        e.kind = std::move(kind);
        e.extension = ext.toUpper();
    }
    return e;
}

} // namespace

QString FolderModel::linkKindForError(int err) {
    if (err == ELOOP)
        return QStringLiteral("loop");
    if (err == EACCES || err == EPERM)
        return QStringLiteral("unreadable");
    return QStringLiteral("broken");
}

bool FolderModel::isInvalidLinkKind(const QString &kind) {
    return kind == QLatin1String("broken")
        || kind == QLatin1String("loop")
        || kind == QLatin1String("unreadable");
}

bool FolderModel::fits(const QStringList &filter, const Entry &entry) {
    if (filter.isEmpty() || entry.isDir)
        return true;
    thread_local QStringList lastFilter;
    thread_local std::optional<CompiledFilter> compiled;
    if (!compiled || lastFilter != filter) {
        lastFilter = filter;
        compiled.emplace(filter);
    }
    return compiled->matches(entry);
}

static QString kindForExtension(const QString &extension) {
    const QString ext = extension.toLower();
    // Extensions that shared-mime-info leaves as application/octet-stream.
    static const QHash<QString, QString> byExt{
        {"zig", QStringLiteral("code")},       {"jsx", QStringLiteral("code")},
        {"vue", QStringLiteral("code")},       {"svelte", QStringLiteral("code")},
        {"swift", QStringLiteral("code")},     {"bash", QStringLiteral("code")},
        {"zsh", QStringLiteral("code")},       {"ini", QStringLiteral("code")},
        {"conf", QStringLiteral("code")},      {"cfg", QStringLiteral("code")},
        {"env", QStringLiteral("code")},
        {"sqlite", QStringLiteral("database")},{"db", QStringLiteral("database")},
        {"accdb", QStringLiteral("database")},
        {"otf", QStringLiteral("font")},       {"pcf", QStringLiteral("font")},
        {"vhd", QStringLiteral("disc")},
    };
    return byExt.value(ext, QStringLiteral("other"));
}

QString FolderModel::kindForMime(const QString &mime, const QString &extension) {
    if (mime == "inode/directory") return QStringLiteral("folder");
    if (mime == "application/pdf") return QStringLiteral("pdf");
    if (mime.startsWith("image/")) return QStringLiteral("image");
    if (mime.startsWith("video/")) return QStringLiteral("video");
    if (mime.startsWith("audio/")) return QStringLiteral("audio");
    if (mime.startsWith("font/")) return QStringLiteral("font");
    if (mime == "application/octet-stream" || mime == "application/x-zerosize")
        return extension.isEmpty() ? QStringLiteral("other") : kindForExtension(extension);
    // Per-thread cache avoids taking QMimeDatabase's global lock on every file
    // in a large folder across concurrent listing threads.
    thread_local QHash<QString, QString> cache;
    if (const auto it = cache.constFind(mime); it != cache.cend())
        return *it;

    static const QHash<QString, QString> byMime{
        // Spreadsheets.
        {"text/csv", QStringLiteral("spreadsheet")},
        {"text/tab-separated-values", QStringLiteral("spreadsheet")},
        {"application/vnd.oasis.opendocument.spreadsheet", QStringLiteral("spreadsheet")},
        {"application/vnd.oasis.opendocument.spreadsheet-flat-xml", QStringLiteral("spreadsheet")},
        {"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", QStringLiteral("spreadsheet")},
        {"application/vnd.ms-excel", QStringLiteral("spreadsheet")},
        {"application/vnd.ms-excel.sheet.macroEnabled.12", QStringLiteral("spreadsheet")},
        {"application/vnd.apple.numbers", QStringLiteral("spreadsheet")},
        {"application/x-gnumeric", QStringLiteral("spreadsheet")},
        // Presentations.
        {"application/vnd.oasis.opendocument.presentation", QStringLiteral("presentation")},
        {"application/vnd.oasis.opendocument.presentation-flat-xml", QStringLiteral("presentation")},
        {"application/vnd.openxmlformats-officedocument.presentationml.presentation", QStringLiteral("presentation")},
        {"application/vnd.ms-powerpoint", QStringLiteral("presentation")},
        {"application/vnd.ms-powerpoint.presentation.macroEnabled.12", QStringLiteral("presentation")},
        {"application/vnd.apple.keynote", QStringLiteral("presentation")},
        // Rich documents and ebooks.
        {"application/vnd.oasis.opendocument.text", QStringLiteral("document")},
        {"application/vnd.oasis.opendocument.text-flat-xml", QStringLiteral("document")},
        {"application/vnd.openxmlformats-officedocument.wordprocessingml.document", QStringLiteral("document")},
        {"application/msword", QStringLiteral("document")},
        {"application/vnd.ms-word", QStringLiteral("document")},
        {"application/rtf", QStringLiteral("document")},
        {"text/rtf", QStringLiteral("document")},
        {"application/epub+zip", QStringLiteral("document")},
        {"application/vnd.apple.pages", QStringLiteral("document")},
        {"application/x-abiword", QStringLiteral("document")},
        {"application/x-fictionbook+xml", QStringLiteral("document")},
        // Fonts.
        {"application/vnd.ms-fontobject", QStringLiteral("font")},
        // Databases.
        {"application/vnd.sqlite3", QStringLiteral("database")},
        {"application/x-sqlite3", QStringLiteral("database")},
        {"application/x-sqlite2", QStringLiteral("database")},
        {"application/vnd.ms-access", QStringLiteral("database")},
        {"application/x-msaccess", QStringLiteral("database")},
        {"application/x-dbf", QStringLiteral("database")},
        {"application/x-lmdb", QStringLiteral("database")},
        // Installable packages.
        {"application/vnd.debian.binary-package", QStringLiteral("package")},
        {"application/x-rpm", QStringLiteral("package")},
        {"application/vnd.appimage", QStringLiteral("package")},
        {"application/x-iso9660-appimage", QStringLiteral("package")},
        {"application/vnd.flatpak", QStringLiteral("package")},
        {"application/vnd.flatpak.ref", QStringLiteral("package")},
        {"application/vnd.flatpak.repo", QStringLiteral("package")},
        {"application/vnd.android.package-archive", QStringLiteral("package")},
        {"application/x-alpine-package-keeper-package", QStringLiteral("package")},
        {"application/x-msi", QStringLiteral("package")},
        {"application/vnd.snap", QStringLiteral("package")},
        // Optical discs and disk images.
        {"application/x-iso9660-image", QStringLiteral("disc")},
        {"application/x-cd-image", QStringLiteral("disc")},
        {"application/x-raw-disk-image", QStringLiteral("disc")},
        {"application/vnd.efi.img", QStringLiteral("disc")},
        {"application/vnd.efi.iso", QStringLiteral("disc")},
        {"application/x-apple-diskimage", QStringLiteral("disc")},
        {"application/x-qemu-disk", QStringLiteral("disc")},
        {"application/x-vmdk-disk", QStringLiteral("disc")},
        {"application/x-vhdx-disk", QStringLiteral("disc")},
        {"application/x-vhd-disk", QStringLiteral("disc")},
        {"application/x-nrg", QStringLiteral("disc")},
        {"application/x-cue", QStringLiteral("disc")},
        // Archives (compressed tars are matched by suffix below).
        {"application/zip", QStringLiteral("archive")},
        {"application/x-tar", QStringLiteral("archive")},
        {"application/gzip", QStringLiteral("archive")},
        {"application/x-xz", QStringLiteral("archive")},
        {"application/x-bzip2", QStringLiteral("archive")},
        {"application/zstd", QStringLiteral("archive")},
        {"application/x-lz4", QStringLiteral("archive")},
        {"application/x-lzip", QStringLiteral("archive")},
        {"application/x-lzma", QStringLiteral("archive")},
        {"application/x-7z-compressed", QStringLiteral("archive")},
        {"application/vnd.rar", QStringLiteral("archive")},
        {"application/x-rar", QStringLiteral("archive")},
        {"application/vnd.ms-cab-compressed", QStringLiteral("archive")},
        {"application/x-cpio", QStringLiteral("archive")},
        // Binary executables and shared libraries.
        {"application/x-executable", QStringLiteral("executable")},
        {"application/x-pie-executable", QStringLiteral("executable")},
        {"application/x-sharedlib", QStringLiteral("executable")},
        {"application/x-ms-dos-executable", QStringLiteral("executable")},
        {"application/vnd.microsoft.portable-executable", QStringLiteral("executable")},
        {"application/x-msdownload", QStringLiteral("executable")},
        {"application/x-dosexec", QStringLiteral("executable")},
        {"application/x-mach-binary", QStringLiteral("executable")},
        {"application/x-object", QStringLiteral("executable")},
        // Binary formats misnamed under text/x-* (Qt implicitly makes all text/* inherit text/plain).
        {"text/x-devicetree-binary", QStringLiteral("other")},
        {"text/x-gcode-gx", QStringLiteral("other")},
        // Plain-text prose under text/x-* (overrides the text/x-* -> code fallback).
        {"text/x-log", QStringLiteral("text")},
        {"text/x-readme", QStringLiteral("text")},
        {"text/x-rst", QStringLiteral("text")},
        {"text/x-authors", QStringLiteral("text")},
        {"text/x-changelog", QStringLiteral("text")},
        {"text/x-copying", QStringLiteral("text")},
        {"text/x-credits", QStringLiteral("text")},
        {"text/x-install", QStringLiteral("text")},
        {"text/x-todo-txt", QStringLiteral("text")},
        {"text/x-nfo", QStringLiteral("text")},
        {"text/x-setext", QStringLiteral("text")},
        {"text/x-txt2tags", QStringLiteral("text")},
        {"text/x-uri", QStringLiteral("text")},
        {"text/x-lrc", QStringLiteral("text")},
        {"text/x-microdvd", QStringLiteral("text")},
        {"text/x-mpl2", QStringLiteral("text")},
        {"text/x-mpsub", QStringLiteral("text")},
        {"text/x-ssa", QStringLiteral("text")},
        {"text/x-subviewer", QStringLiteral("text")},
        // Code, scripts, markup and structured config/data.
        {"text/css", QStringLiteral("code")},
        {"text/html", QStringLiteral("code")},
        {"text/javascript", QStringLiteral("code")},
        {"text/jscript", QStringLiteral("code")},
        {"text/julia", QStringLiteral("code")},
        {"text/rust", QStringLiteral("code")},
        {"text/sgml", QStringLiteral("code")},
        {"text/slint", QStringLiteral("code")},
        {"text/tcl", QStringLiteral("code")},
        {"text/vbscript", QStringLiteral("code")},
        {"text/vnd.trolltech.linguist", QStringLiteral("code")},
        {"text/xml", QStringLiteral("code")},
        {"text/yaml", QStringLiteral("code")},
        // Scripts whose shared-mime-info entries inherit application/x-executable rather than text/plain.
        {"text/x-shellscript", QStringLiteral("code")},
        {"text/x-sh", QStringLiteral("code")},
        {"text/x-csh", QStringLiteral("code")},
        {"text/x-awk", QStringLiteral("code")},
        {"text/x-gawk", QStringLiteral("code")},
        {"text/x-nawk", QStringLiteral("code")},
        {"text/x-sed", QStringLiteral("code")},
        {"text/x-gradle", QStringLiteral("code")},
        {"application/json", QStringLiteral("code")},
        {"application/json5", QStringLiteral("code")},
        {"application/toml", QStringLiteral("code")},
        {"application/yaml", QStringLiteral("code")},
        {"application/x-yaml", QStringLiteral("code")},
        {"application/xml", QStringLiteral("code")},
        {"application/javascript", QStringLiteral("code")},
        {"application/x-javascript", QStringLiteral("code")},
        {"application/ecmascript", QStringLiteral("code")},
        {"application/typescript", QStringLiteral("code")},
        {"application/x-shellscript", QStringLiteral("code")},
        {"application/x-ruby", QStringLiteral("code")},
        {"application/x-perl", QStringLiteral("code")},
        {"application/x-php", QStringLiteral("code")},
        {"application/sql", QStringLiteral("code")},
        {"application/x-bat", QStringLiteral("code")},
        {"application/x-powershell", QStringLiteral("code")},
        {"application/x-fishscript", QStringLiteral("code")},
        {"application/x-nuscript", QStringLiteral("code")},
        {"application/x-gdscript", QStringLiteral("code")},
        {"application/x-godot-shader", QStringLiteral("code")},
        {"application/vnd.dart", QStringLiteral("code")},
        {"application/vnd.coffeescript", QStringLiteral("code")},
        {"application/x-desktop", QStringLiteral("code")},
        {"application/x-m4", QStringLiteral("code")},
        {"application/x-asp", QStringLiteral("code")},
        {"application/xsd", QStringLiteral("code")},
    };

    QString kind;
    if (const auto it = byMime.constFind(mime); it != byMime.cend()) {
        kind = *it;
    } else if (mime.startsWith("application/font-") || mime.startsWith("application/x-font-")) {
        kind = QStringLiteral("font");
    } else if (mime.endsWith("-compressed-tar")) {
        kind = QStringLiteral("archive");
    } else {
        // Gate text/x-* and +json/+xml/+yaml on text/plain inheritance so binary
        // formats like .dtb (text/x-devicetree-binary) or Visio .vsdx stay "other".
        static const QMimeDatabase types;
        const bool isPlainText = mime == "text/plain" || types.mimeTypeForName(mime).inherits("text/plain");
        if (isPlainText && (mime.startsWith("text/x-") || mime.endsWith("+json")
                            || mime.endsWith("+xml") || mime.endsWith("+yaml"))) {
            kind = QStringLiteral("code");
        } else if (isPlainText || (mime.startsWith("text/") && !mime.startsWith("text/x-"))) {
            kind = QStringLiteral("text");
        } else {
            kind = QStringLiteral("other");
        }
    }
    cache.insert(mime, kind);
    return kind;
}

static QString exactFilename(const char *raw) {
    // A lossy decode could give this entry another file's path. A leading
    // U+FEFF is part of a filename, not an encoding marker (QFile::decodeName
    // strips it on Qt 6, so decode with ConvertInitialBom).
    using Flag = QStringConverter::Flag;
    QStringDecoder decode(QStringDecoder::Utf8, Flag::Stateless | Flag::ConvertInitialBom);
    const QString name = decode(QByteArrayView(raw));
    return decode.hasError() ? QString() : name;
}

static bool isExactFilename(const char *raw) {
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(raw); *p; ++p)
        if (*p >= 0x80)
            return !exactFilename(raw).isNull();
    return true;
}

QString FolderModel::refinedKind(const QString &currentKind, const QString &sniffedMime, const QString &extension) {
    const QString sniffedKind = kindForMime(sniffedMime, extension);
    if (currentKind.isEmpty() || currentKind == QLatin1String("other") || currentKind == QLatin1String("text")
        || (sniffedKind != QLatin1String("other") && sniffedKind != QLatin1String("text")))
        return sniffedKind;
    return currentKind;
}

QString FolderModel::typeName(const QString &mime) {
    static QString cachedLocale;
    static QHash<QString, QString> cache;
    const QString locale = QLocale().name();
    if (locale != cachedLocale) {
        cachedLocale = locale;
        cache.clear();
    }
    if (const auto it = cache.constFind(mime); it != cache.cend())
        return *it;
    const QString comment = QMimeDatabase().mimeTypeForName(mime).comment();
    cache.insert(mime, comment);
    return comment;
}

QVector<FolderModel::Entry> FolderModel::list(const QString &path, bool showHidden, const QString &sort,
                                              QString *error, const std::function<bool()> &stop,
                                              const QLocale &locale, bool foldersFirst) {
    if (path == recentPath()) {
        // Recents are always most recently used first; that's what they're for.
        return listRecent(recentFile(), showHidden, 200, stop);
    }
    QVector<Entry> entries;
    const QString absPath = QFileInfo(path).absoluteFilePath();
    DIR *dir = ::opendir(QFile::encodeName(absPath).constData());
    if (!dir) {
        if (error) {
            if (errno == EACCES || errno == EPERM)
                *error = QObject::tr("You don't have permission to open this folder.");
            else
                *error = QObject::tr("This folder no longer exists.");
        }
        return entries;
    }

    const int dfd = ::dirfd(dir);
    const QString prefix = absPath.endsWith(QLatin1Char('/')) ? absPath : absPath + QLatin1Char('/');
    // Extension-only matching: reading every file's header would make large
    // folders and network mounts crawl.
    QMimeDatabase mimes;
    while (dirent *ent = ::readdir(dir)) {
        const char *raw = ent->d_name;
        if (skipDotEntry(raw, showHidden))
            continue;
        if (stop && stop()) {
            ::closedir(dir);
            return {};
        }
        const QString name = exactFilename(raw);
        if (name.isNull())
            continue;
        struct stat st;
        int linkError = 0;
        const bool ok = statEntry(dfd, raw, &st, &linkError);
        entries.push_back(entryFromStat(name, prefix + name, ok ? &st : nullptr, mimes, linkError));
    }
    ::closedir(dir);
    sortEntries(entries, sort, locale, foldersFirst);
    return entries;
}

bool FolderModel::isTrash(const QString &path) {
    return path == QDir::cleanPath(FileOps::homeTrash() + "/files");
}

QVector<FolderModel::Entry> FolderModel::listTrash(const QStringList &trashDirs, const QString &query, bool showHidden,
                                                   const QString &sort, const std::function<bool()> &stop,
                                                   int limit, const QLocale &locale, const QStringList &filter,
                                                   bool foldersFirst) {
    // A search's limit is for every trash together, and a listing left
    // behind stops before it reads another drive.
    QVector<Entry> entries;
    for (const QString &dir : trashDirs) {
        if (stop && stop())
            return {};
        if (!query.isEmpty() && entries.size() >= limit)
            break;
        entries += query.isEmpty() ? list(dir + "/files", showHidden, sort, nullptr, stop, locale, foldersFirst)
                                   : search(dir + "/files", query, showHidden, sort, stop, limit - entries.size(), locale, filter, {}, foldersFirst);
    }
    sortEntries(entries, sort, locale, foldersFirst);
    return entries;
}

QString FolderModel::typeByContent(const QString &path, const QString &mime) {
    if (mime != "application/octet-stream")
        return mime;
    return QMimeDatabase().mimeTypeForFile(path, QMimeDatabase::MatchContent).name();
}

FolderModel::Entry FolderModel::entryFor(const QFileInfo &info, const QMimeDatabase &mimes) {
    const QString path = info.absoluteFilePath();
    if (info.isSymLink() && !info.exists()) {
        const QByteArray encoded = QFile::encodeName(path);
        struct stat st{};
        int linkError = 0;
        const bool ok = statEntry(AT_FDCWD, encoded.constData(), &st, &linkError);
        return entryFromStat(info.fileName(), path, ok ? &st : nullptr, mimes, linkError);
    }
    Entry e;
    e.name = info.fileName();
    e.path = path;
    e.isDir = info.isDir();
    e.size = e.isDir ? 0 : info.size();
    e.modified = info.lastModified();
    e.mime = e.isDir ? QStringLiteral("inode/directory")
                     : mimes.mimeTypeForFile(info, QMimeDatabase::MatchExtension).name();
    e.kind = kindForMime(e.mime, e.isDir ? QString() : info.suffix());
    e.extension = e.isDir ? QString() : info.suffix().toUpper();
    return e;
}

// What a search query asks for: a name containing some text, with one of
// some extensions if it names them ("beach ext:jpg,png", "ext:pdf").
struct SearchFilter {
    QString text;
    QStringList extensions;

    explicit SearchFilter(const QString &query) {
        const QString q = query.trimmed();
        // Split keeping the empty words between repeated spaces, so the text
        // left once the ext: words are taken out is as it was typed.
        QStringList words;
        for (const QString &word : q.split(QLatin1Char(' '))) {
            if (word.startsWith(QLatin1String("ext:"), Qt::CaseInsensitive)) {
                for (QString ext : word.mid(4).split(QLatin1Char(','), Qt::SkipEmptyParts)) {
                    if (ext.startsWith(QLatin1Char('.')))
                        ext.remove(0, 1);
                    if (!ext.isEmpty())
                        extensions << ext.toLower();
                }
            } else {
                words << word;
            }
        }
        text = words.join(QLatin1Char(' ')).trimmed();
    }

    bool matchesName(const QString &name, bool isDir) const {
        if (!extensions.isEmpty()) {
            if (isDir)
                return false;
            const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
            if (dot < 0 || !extensions.contains(name.mid(dot + 1).toLower()))
                return false;
        }
        return name.contains(text, Qt::CaseInsensitive);
    }
};

QVector<FolderModel::Entry> FolderModel::narrowed(const QVector<Entry> &entries, const QString &narrow) {
    const SearchFilter wanted(narrow);
    QVector<Entry> rows;
    for (const Entry &e : entries)
        if (e.depth == 0 && wanted.matchesName(e.name, e.isDir))
            rows.push_back(e);
    return rows;
}

QVector<FolderModel::Entry> FolderModel::search(const QString &root, const QString &query, bool showHidden,
                                                const QString &sort, const std::function<bool()> &stop,
                                                int limit, const QLocale &locale, const QStringList &filter,
                                                const std::function<void(const QVector<Entry> &)> &found,
                                                bool foldersFirst) {
    QVector<Entry> entries;
    // What's been found since `found` was last told.
    qsizetype told = 0;
    QElapsedTimer since;
    since.start();
    const auto tell = [&](bool all) {
        if (found && entries.size() > told && (all || since.elapsed() >= 100)) {
            found(entries.mid(told));
            told = entries.size();
            since.restart();
        }
    };
    const QString absRoot = QFileInfo(root).absoluteFilePath();
    struct stat top;
    if (::stat(QFile::encodeName(absRoot).constData(), &top) != 0)
        return entries;
    const SearchFilter wanted(query);
    const CompiledFilter compiledFilter(filter);

    // Breadth first, so what's near comes before what's deep when there are
    // more matches than the limit.
    QMimeDatabase mimes;
    const QString rootPrefix = absRoot.endsWith(QLatin1Char('/')) ? absRoot : absRoot + QLatin1Char('/');
    std::deque<QString> folders{absRoot};
    while (!folders.empty() && entries.size() < limit) {
        if (stop && stop())
            return {};
        const QString currentDir = std::move(folders.front());
        folders.pop_front();
        DIR *dir = ::opendir(QFile::encodeName(currentDir).constData());
        if (!dir)
            continue;
        const int dfd = ::dirfd(dir);
        const QString dirPrefix = currentDir.endsWith(QLatin1Char('/')) ? currentDir : currentDir + QLatin1Char('/');
        while (dirent *ent = ::readdir(dir)) {
            const char *raw = ent->d_name;
            if (skipDotEntry(raw, showHidden))
                continue;
            if (stop && stop()) {
                ::closedir(dir);
                return {};
            }
            // Fast path: use d_type to skip stat() on every non-matching file.
            const unsigned char dtype = ent->d_type;
            const bool definitelyDir = dtype == DT_DIR;
            const bool definitelyNonDir = dtype != DT_DIR && dtype != DT_LNK && dtype != DT_UNKNOWN;
            const QString name = exactFilename(raw);
            if (name.isNull())
                continue;

            // Check name match before stating, when we know it's not a dir (or no ext: filter).
            bool statLoaded = false;
            bool lstatLoaded = false;
            int linkError = 0;
            struct stat st{};
            struct stat lst{};
            const auto loadStat = [&] {
                if (!statLoaded)
                    statLoaded = statEntry(dfd, raw, &st, &linkError);
                return statLoaded;
            };
            const auto loadLstat = [&] {
                if (!lstatLoaded)
                    lstatLoaded = ::fstatat(dfd, raw, &lst, AT_SYMLINK_NOFOLLOW) == 0;
                return lstatLoaded;
            };

            if (entries.size() < limit) {
                bool candidate = false;
                if (definitelyNonDir) {
                    candidate = wanted.matchesName(name, false);
                } else if (definitelyDir) {
                    candidate = wanted.matchesName(name, true);
                } else {
                    const bool isDir = loadStat() && S_ISDIR(st.st_mode);
                    candidate = wanted.matchesName(name, isDir);
                }
                if (candidate) {
                    const QString fullPath = dirPrefix + name;
                    const bool ok = loadStat();
                    Entry e = entryFromStat(name, fullPath, ok ? &st : nullptr, mimes, linkError);
                    e.name = fullPath.startsWith(rootPrefix) ? fullPath.mid(rootPrefix.size()) : fullPath;
                    // Only what fits a file chooser's filter uses up the limit.
                    if (compiledFilter.matches(e))
                        entries.push_back(std::move(e));
                }
            }
            // At every entry, not just at matches: a match found early isn't
            // held back by a long stretch of folders with none.
            if (entries.size() > told)
                tell(false);
            // Other filesystems (a mounted drive, another machine, /proc
            // from /) and symlinked folders aren't walked into.
            if (definitelyDir || dtype == DT_UNKNOWN) {
                if (loadLstat() && S_ISDIR(lst.st_mode) && !S_ISLNK(lst.st_mode) && lst.st_dev == top.st_dev)
                    folders.push_back(dirPrefix + name);
            }
        }
        ::closedir(dir);
    }
    tell(true);
    sortEntries(entries, sort, locale, foldersFirst);
    return entries;
}

QStringList FolderModel::sortModes() {
    // "modified" is newest first; it keeps its name so saved settings
    // from before "oldest" existed still read right.
    return {"name", "kind", "modified", "oldest", "size"};
}

static QCollator collatorFor(const QLocale &locale) {
    QCollator collator(locale);
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    return collator;
}

// The order a sort mode names, read once rather than on every compare.
struct Order {
    explicit Order(const QString &sort, bool foldersFirst = false)
        : newest(sort == "modified"), oldest(sort == "oldest"), size(sort == "size"), kind(sort == "kind"),
          foldersFirst(foldersFirst) {}
    bool newest, oldest, size, kind, foldersFirst;

    // Whether `a` comes before `b`, `collate` comparing their names (or,
    // given true, their extensions) as a collator does.
    template <typename Collate>
    bool operator()(const FolderModel::Entry &a, const FolderModel::Entry &b, const Collate &collate) const {
        if (foldersFirst && a.isDir != b.isDir)
            return a.isDir;
        if (newest && a.modified != b.modified)
            return a.modified > b.modified;
        if (oldest && a.modified != b.modified)
            return a.modified < b.modified;
        // Biggest first; folders have no size of their own, so when mixed with
        // files they sort after them by name.
        if (size) {
            if (a.isDir != b.isDir)
                return !a.isDir;
            if (!a.isDir && a.size != b.size)
                return a.size > b.size;
        }
        if (kind) {
            if (a.kind != b.kind)
                return a.kind < b.kind;
            if (!a.isDir && !b.isDir && a.extension != b.extension)
                return collate(true) < 0;
        }
        return collate(false) < 0;
    }
};

void FolderModel::sortEntries(QVector<Entry> &entries, const QString &sort, const QLocale &locale, bool foldersFirst) {
    if (entries.size() <= 1)
        return;
    // The C locale's keys keep the case its compare ignores.
    if (locale.language() == QLocale::C) {
        std::stable_sort(entries.begin(), entries.end(), before(sort, locale, foldersFirst));
        return;
    }
    const QCollator collator = collatorFor(locale);
    const Order comesBefore(sort, foldersFirst);
    const bool byNameOnly = !comesBefore.newest && !comesBefore.oldest && !comesBefore.size && !comesBefore.kind;
    // By name, every entry's key is needed up front. By date, size or kind,
    // compute name keys lazily on ties so sorting a large folder by date or
    // size skips generating thousands of unused ICU sort keys, while still
    // computing each key at most once when many entries tie.
    std::vector<std::optional<QCollatorSortKey>> names(entries.size());
    if (byNameOnly) {
        for (qsizetype i = 0; i < entries.size(); ++i)
            names[i].emplace(collator.sortKey(entries.at(i).name));
    }
    QHash<QString, QCollatorSortKey> extKeys;
    if (comesBefore.kind) {
        for (const Entry &e : std::as_const(entries))
            if (!e.isDir && !extKeys.contains(e.extension))
                extKeys.insert(e.extension, collator.sortKey(e.extension));
    }
    const auto nameKey = [&](qsizetype idx) -> const QCollatorSortKey & {
        if (!names[idx].has_value())
            names[idx].emplace(collator.sortKey(entries.at(idx).name));
        return *names[idx];
    };
    std::vector<qsizetype> order(entries.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](qsizetype i, qsizetype j) {
        return comesBefore(entries.at(i), entries.at(j), [&](bool extension) {
            return extension ? extKeys.find(entries.at(i).extension)->compare(*extKeys.find(entries.at(j).extension))
                             : nameKey(i).compare(nameKey(j));
        });
    });
    QVector<Entry> sorted;
    sorted.reserve(entries.size());
    for (qsizetype i : order)
        sorted.push_back(std::move(entries[i]));
    entries = std::move(sorted);
}

std::function<bool(const FolderModel::Entry &, const FolderModel::Entry &)> FolderModel::before(const QString &sort, const QLocale &locale, bool foldersFirst) {
    auto collator = std::make_shared<QCollator>(collatorFor(locale));
    return [collator, order = Order(sort, foldersFirst)](const Entry &a, const Entry &b) {
        return order(a, b, [&](bool extension) {
            return extension ? collator->compare(a.extension, b.extension) : collator->compare(a.name, b.name);
        });
    };
}

struct RecentBookmark {
    QString path;
    QDateTime when;
};

// Bounded separately from the 200-row view limit so older visible entries
// survive runs of missing, offline, or hidden bookmarks without unbounded growth.
static constexpr qsizetype maxStoredRecentBookmarks = 2000;

static void sortRecentBookmarks(QVector<RecentBookmark> &bookmarks) {
    std::stable_sort(bookmarks.begin(), bookmarks.end(), [](const RecentBookmark &a, const RecentBookmark &b) {
        if (a.when.isValid() != b.when.isValid())
            return a.when.isValid();
        return a.when > b.when;
    });
}

// Reading saved bookmarks does not stat their paths. recordRecent() uses
// this on the writer thread, where checking an old network or unplugged drive
// can block or silently discard history.
static QVector<RecentBookmark> readRecentBookmarks(const QString &xbel, bool *opened = nullptr,
                                                   quint64 *generation = nullptr) {
    QVector<RecentBookmark> bookmarks;
    if (generation)
        *generation = 0;
    QFile file(xbel);
    const bool ok = file.open(QIODevice::ReadOnly);
    if (opened)
        *opened = ok;
    if (ok) {
        QXmlStreamReader xml(&file);
        while (!xml.atEnd()) {
            if (xml.readNext() != QXmlStreamReader::StartElement)
                continue;
            if (xml.name() == QLatin1String("xbel")) {
                if (generation)
                    *generation = xml.attributes().value("generation").toULongLong();
                continue;
            }
            if (xml.name() == QLatin1String("bookmark")) {
                const auto attrs = xml.attributes();
                const QUrl url(attrs.value("href").toString());
                QDateTime when = QDateTime::fromString(attrs.value("visited").toString(), Qt::ISODate);
                const QDateTime modified = QDateTime::fromString(attrs.value("modified").toString(), Qt::ISODate);
                if (!when.isValid() || (modified.isValid() && modified > when))
                    when = modified;
                if (url.isLocalFile()) {
                    // Fully decoded URLs can replace invalid percent-encoded
                    // bytes with U+FFFD, pointing Recents at another item.
                    const QString host = url.host();
                    const QString path = url.path(QUrl::FullyDecoded);
                    const QByteArray raw = QByteArray::fromPercentEncoding(url.path(QUrl::FullyEncoded).toLatin1());
                    if ((host.isEmpty() || host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0)
                        && path.startsWith(QLatin1Char('/')) && !raw.contains('\0') && QFile::encodeName(path) == raw)
                        bookmarks.push_back({path, when});
                }
            }
        }
    }
    sortRecentBookmarks(bookmarks);
    return bookmarks;
}

static quint64 readRecentGeneration(const QString &xbel) {
    QFile file(xbel);
    if (!file.open(QIODevice::ReadOnly))
        return 0;
    QXmlStreamReader xml(&file);
    while (!xml.atEnd()) {
        if (xml.readNext() == QXmlStreamReader::StartElement)
            return xml.name() == QLatin1String("xbel") ? xml.attributes().value("generation").toULongLong() : 0;
    }
    return 0;
}

static QVector<RecentBookmark> uniqueRecentBookmarks(const QVector<RecentBookmark> &bookmarks, qsizetype limit = 0) {
    QVector<RecentBookmark> unique;
    unique.reserve(limit > 0 ? qMin(bookmarks.size(), limit) : bookmarks.size());
    QSet<QString> seen;
    for (const RecentBookmark &bookmark : bookmarks) {
        if (limit > 0 && unique.size() >= limit)
            break;
        if (seen.contains(bookmark.path))
            continue;
        seen.insert(bookmark.path);
        unique.push_back(bookmark);
    }
    return unique;
}

static bool writeRecentBookmarks(const QString &destination, const QVector<RecentBookmark> &bookmarks,
                                 quint64 generation = 0) {
    QSaveFile output(destination);
    output.setDirectWriteFallback(false);
    if (!output.open(QIODevice::WriteOnly))
        return false;
    output.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    QXmlStreamWriter xml(&output);
    xml.setAutoFormatting(true);
    xml.writeStartDocument();
    xml.writeStartElement(QStringLiteral("xbel"));
    xml.writeAttribute(QStringLiteral("version"), QStringLiteral("1.0"));
    if (generation > 0)
        xml.writeAttribute(QStringLiteral("generation"), QString::number(generation));
    for (const RecentBookmark &bookmark : bookmarks) {
        xml.writeStartElement(QStringLiteral("bookmark"));
        xml.writeAttribute(QStringLiteral("href"), QUrl::fromLocalFile(bookmark.path).toString(QUrl::FullyEncoded));
        if (bookmark.when.isValid()) {
            const QString stamp = bookmark.when.toUTC().toString(Qt::ISODateWithMs);
            xml.writeAttribute(QStringLiteral("modified"), stamp);
            xml.writeAttribute(QStringLiteral("visited"), stamp);
        }
        xml.writeEndElement();
    }
    xml.writeEndElement();
    xml.writeEndDocument();
    return !xml.hasError() && output.commit();
}

static bool lockRecentFile(const QString &filePath, QLockFile &lock) {
    if (!QDir().mkpath(QFileInfo(filePath).absolutePath()))
        return false;
    lock.setStaleLockTime(30000);
    return lock.tryLock(1000);
}

static QMutex &recentWriteMutex() {
    static QMutex mutex;
    return mutex;
}

static QMutex &recentQueueMutex() {
    static QMutex mutex;
    return mutex;
}

static quint64 nextRecentOpSeq() {
    static std::atomic<quint64> seq{0};
    return seq.fetch_add(1, std::memory_order_acq_rel) + 1;
}

static std::atomic<quint64> &committedClearSeq() {
    static std::atomic<quint64> seq{0};
    return seq;
}

static std::atomic<int> &pendingLocalClears() {
    static std::atomic<int> count{0};
    return count;
}

// Guarded by recentQueueMutex(). Tracks the generation committed by the latest
// in-flight local clear so opens queued immediately after it bind to that
// clear's generation rather than a later cross-process clear's generation.
static QPair<QString, std::shared_ptr<std::optional<quint64>>> &latestPendingClear() {
    static QPair<QString, std::shared_ptr<std::optional<quint64>>> clear;
    return clear;
}

// Guarded by recentQueueMutex(). Sequence numbers of active recordRecent /
// recordRecentAsync operations so committedRecentPathSeqs() can retire entries
// as soon as no older operation can still commit.
static std::set<quint64> &inFlightRecordSeqs() {
    static std::set<quint64> seqs;
    return seqs;
}

struct InFlightRecordOp {
    quint64 seq = 0;
    explicit InFlightRecordOp(quint64 s) : seq(s) {}
    ~InFlightRecordOp() {
        if (seq == 0)
            return;
        QMutexLocker queueLocker(&recentQueueMutex());
        inFlightRecordSeqs().erase(seq);
    }
};

// Guarded by recentWriteMutex(). Tracks the latest committed op seq per
// (xbelFile, targetFile) so out-of-order background path checks cannot replace
// a newer open of the same file with an older openedAt timestamp.
static QHash<QPair<QString, QString>, quint64> &committedRecentPathSeqs() {
    static QHash<QPair<QString, QString>, quint64> seqs;
    return seqs;
}

// Caller must hold recentWriteMutex() and must not hold recentQueueMutex().
static void pruneCommittedRecentPathSeqs(quint64 finishingSeq) {
    auto &pathSeqs = committedRecentPathSeqs();
    if (pathSeqs.isEmpty())
        return;
    std::optional<quint64> minOther;
    {
        QMutexLocker queueLocker(&recentQueueMutex());
        for (quint64 active : inFlightRecordSeqs()) {
            if (active != finishingSeq) {
                minOther = active;
                break;
            }
        }
    }
    if (!minOther) {
        pathSeqs.clear();
        return;
    }
    for (auto it = pathSeqs.begin(); it != pathSeqs.end(); ) {
        if (it.value() <= *minOther)
            it = pathSeqs.erase(it);
        else
            ++it;
    }
}

static void markClearCommitted(quint64 clearSeq) {
    quint64 prev = committedClearSeq().load(std::memory_order_relaxed);
    while (clearSeq > prev
           && !committedClearSeq().compare_exchange_weak(prev, clearSeq, std::memory_order_acq_rel)) {
    }
}

static QThreadPool &recentWriterPool() {
    static QThreadPool *const pool = [] {
        qAddPostRoutine([] {
            // Drain generation snapshots, then path validations, then their writes.
            recentWriterPool().waitForDone(500);
            FolderModel::listingPool().waitForDone(500);
            recentWriterPool().waitForDone(1000);
        });
        auto *p = new QThreadPool;
        p->setMaxThreadCount(1);
        return p;
    }();
    return *pool;
}

// Recents are stored in Folio's own XBEL file. On first use, existing
// desktop history is imported without changing its source.
QVector<FolderModel::Entry> FolderModel::listRecent(const QString &xbel, bool showHidden, int limit,
                                                    const std::function<bool()> &stop) {
    // Adopt the desktop's existing history once, then keep Folio's history
    // independent. The source remains untouched for other applications.
    QString source = xbel;
    if (xbel == recentFile() && !QFileInfo::exists(xbel)) {
        if (stop && stop())
            return {};
        QLockFile lock(xbel + QStringLiteral(".lock"));
        if (lockRecentFile(xbel, lock) && !QFileInfo::exists(xbel))
            writeRecentBookmarks(xbel, uniqueRecentBookmarks(readRecentBookmarks(desktopRecentFile()),
                                                             maxStoredRecentBookmarks));
        // If Folio's data directory isn't writable, still show the desktop history.
        if (!QFileInfo::exists(xbel))
            source = desktopRecentFile();
    }
    const QVector<RecentBookmark> bookmarks = readRecentBookmarks(source);

    QVector<Entry> entries;
    QSet<QString> seen;
    QMimeDatabase mimes;
    for (const RecentBookmark &bookmark : bookmarks) {
        // Each check can wait on a slow drive, so leaving Recents stops it.
        if (stop && stop())
            break;
        const QFileInfo info(bookmark.path);
        if (seen.contains(bookmark.path) || !info.exists() || (!showHidden && info.fileName().startsWith('.')))
            continue;
        seen.insert(bookmark.path);
        entries.push_back(entryFor(info, mimes));
        if (entries.size() == limit)
            break;
    }
    return entries;
}

QVector<FolderModel::Entry> FolderModel::listItems(const QVariantList &items, const QString &query) {
    QVector<Entry> entries;
    for (const QVariant &item : items) {
        const QVariantMap map = item.toMap();
        Entry e;
        e.name = map.value("name").toString();
        if (!e.name.contains(query, Qt::CaseInsensitive))
            continue;
        e.path = map.value("path").toString();
        e.kind = QStringLiteral("item");
        e.icon = map.value("icon").toString();
        e.extension = map.value("subtitle").toString();
        e.details = map.value("details").toList();
        entries.push_back(e);
    }
    return entries;
}

QString FolderModel::recentFile() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
        + QStringLiteral("/folio/recently-used.xbel");
}

// Only folders on drives known to be this machine's own are watched: a
// network or FUSE drive (NFS, SMB, sshfs, GVfs, rclone) or an automount can
// stop answering, and watching it would wait on the window's thread. Told
// by the folder's own drive, not the list of every drive (reading which
// looks at each, a dead one too).
bool FolderModel::watchable(const QString &folder) {
    struct statfs fs;
    if (::statfs(QFile::encodeName(folder).constData(), &fs) != 0)
        return false;
    static const QList<unsigned long> local{
        0xEF53,     // ext2, ext3, ext4
        0x9123683E, // btrfs
        0x58465342, // xfs
        0xF2F52010, // f2fs
        0x2FC12FC1, // zfs
        0xCA451A4E, // bcachefs
        0x3153464A, // jfs
        0x52654973, // reiserfs
        0x3434,     // nilfs2
        0x01021994, // tmpfs
        0x858458F6, // ramfs
        0x794C7630, // overlay
        0x4D44,     // vfat, msdos
        0x2011BAB0, // exfat
        0x5346544E, // ntfs
        0x7366746E, // ntfs3
        0x482B,     // hfsplus
        0x4244,     // hfs
        0xF15F,     // ecryptfs
        0x73717368, // squashfs
        0xE0F5E1E2, // erofs
        0x9660,     // iso9660
        0x15013346, // udf
    };
    return local.contains((unsigned long)(fs.f_type) & 0xFFFFFFFFul);
}

FolderModel::RecentWatch FolderModel::recentFolders(const QString &xbel, bool showHidden,
                                                    const std::function<bool()> &stop, int limit, int missing) {
    // The files Recents show (by listRecent's rules), and of those missing
    // now (trashed) among them, which may be brought back, the most recent.
    // Read as listRecent reads it: Folio's own list, or the desktop's until
    // that's been taken in.
    const QVector<RecentBookmark> used =
        readRecentBookmarks(QFileInfo::exists(xbel) || xbel != recentFile() ? xbel : desktopRecentFile());
    QHash<QString, bool> canWatch;
    const auto watchable = [&](const QString &dir) {
        auto it = canWatch.constFind(dir);
        if (it == canWatch.cend())
            it = canWatch.insert(dir, FolderModel::watchable(dir));
        return *it;
    };
    QHash<QString, bool> follow; // Links whose targets are on a watched drive.
    RecentWatch watch;
    const auto watchFor = [&](const QString &dir, const QString &path) {
        if (!watchable(dir))
            return;
        QStringList &paths = watch.folders[dir];
        if (!paths.contains(path))
            paths << path;
        if (!watch.states.contains(path))
            watch.states.insert(path, recentState(path, follow.value(path)));
    };
    // A file is watched for in its folder, and in the folder that's in, where
    // trashing, moving or bringing back its folder is told. A folder that's
    // gone is watched for through the nearest one still there, by the one
    // below it that the file's folder would come back in.
    const auto nearest = [](QString dir) {
        while (dir != QLatin1String("/") && !QFileInfo(dir).isDir())
            dir = QFileInfo(dir).absolutePath();
        return dir;
    };
    const auto watchFolderOf = [&](const QString &folder, const QString &path) {
        if (QFileInfo(folder).isDir()) {
            watchFor(folder, path);
            if (folder != QLatin1String("/"))
                watchFor(QFileInfo(folder).absolutePath(), path);
            return;
        }
        const QString dir = nearest(QFileInfo(folder).absolutePath());
        QString below = folder;
        while (QFileInfo(below).absolutePath() != dir)
            below = QFileInfo(below).absolutePath();
        watchFor(dir, path);
        watchFor(dir, below);
    };
    QSet<QString> seen;
    int shown = 0, gone = 0;
    for (const RecentBookmark &u : used) {
        // No further down the list than Recents are read: an old entry may
        // be on a drive that's stopped answering.
        if ((stop && stop()) || shown == limit)
            break;
        if (seen.contains(u.path))
            continue;
        seen.insert(u.path);
        const QFileInfo info(u.path);
        if (!showHidden && info.fileName().startsWith('.'))
            continue;
        int &count = info.exists() ? shown : gone;
        if (count == (info.exists() ? limit : missing))
            continue;
        ++count;
        // A link is also watched for where what it points to is, when
        // that's on a watched drive (its state then takes in the target's).
        // A target's folder that's gone is judged by the nearest still there,
        // which is watched for it to come back.
        QString targetFolder;
        if (info.isSymLink())
            if (const QString target = info.symLinkTarget(); !target.isEmpty())
                if (watchable(nearest(QFileInfo(target).absolutePath()))) {
                    targetFolder = QFileInfo(target).absolutePath();
                    follow.insert(u.path, true);
                }
        watchFolderOf(info.absolutePath(), u.path);
        if (!targetFolder.isEmpty())
            watchFolderOf(targetFolder, u.path);
    }
    return watch;
}

static bool recordRecentLocked(const QString &target, const QDateTime &openedAt,
                               const QString &filePath, const QString &desktopSource,
                               std::optional<quint64> expectedGeneration = std::nullopt,
                               quint64 seq = 0) {
    const auto pruneOnExit = qScopeGuard([seq] {
        if (seq > 0)
            pruneCommittedRecentPathSeqs(seq);
    });
    auto &pathSeqs = committedRecentPathSeqs();
    const QPair<QString, QString> pathKey(filePath, target);
    if (seq > 0 && pathSeqs.value(pathKey, 0) >= seq)
        return false;

    QLockFile lock(filePath + QStringLiteral(".lock"));
    if (!lockRecentFile(filePath, lock))
        return false;

    // The first successful use adopts the existing desktop history. Never
    // write back to or remove the shared freedesktop file.
    QVector<RecentBookmark> existing;
    quint64 generation = 0;
    if (QFileInfo::exists(filePath)) {
        bool opened = false;
        existing = readRecentBookmarks(filePath, &opened, &generation);
        if (!opened)
            return false;
        // Another process cleared Recents after this async open began; skip
        // writing so pre-clear opens cannot repopulate cleared history.
        if (expectedGeneration && generation != *expectedGeneration)
            return false;
    } else {
        existing = readRecentBookmarks(desktopSource);
    }

    // Reopening a file always replaces its previous entry (even if future-dated),
    // while keeping every other entry's original timestamp intact.
    existing.removeIf([&](const RecentBookmark &b) { return b.path == target; });
    QVector<RecentBookmark> updated;
    updated.reserve(existing.size() + 1);
    updated.push_back({target, openedAt});
    updated += existing;
    sortRecentBookmarks(updated);
    if (!writeRecentBookmarks(filePath, uniqueRecentBookmarks(updated, maxStoredRecentBookmarks), generation))
        return false;
    if (seq > 0) {
        quint64 &latest = pathSeqs[pathKey];
        if (seq > latest)
            latest = seq;
    }
    return true;
}

static void queueRecentValidation(const QString &path, quint64 seq, const QDateTime &openedAt,
                                  const QString &destination, const QString &desktopSource,
                                  quint64 expectedGeneration,
                                  std::shared_ptr<InFlightRecordOp> inFlight) {
    FolderModel::listingPool().start(
        [path, seq, openedAt, destination, desktopSource, expectedGeneration, inFlight = std::move(inFlight)]() mutable {
            const QFileInfo info(path);
            if (!info.exists() || !info.isFile())
                return;
            const QString target = QDir::cleanPath(info.absoluteFilePath());
            recentWriterPool().start(
                [target, seq, openedAt, destination, desktopSource, expectedGeneration,
                 inFlight = std::move(inFlight)] {
                    QMutexLocker locker(&recentWriteMutex());
                    if (seq < committedClearSeq().load(std::memory_order_acquire)) {
                        pruneCommittedRecentPathSeqs(seq);
                        return;
                    }
                    recordRecentLocked(target, openedAt, destination, desktopSource, expectedGeneration, seq);
                });
        });
}

bool FolderModel::recordRecent(const QString &path) {
    quint64 seq = 0;
    std::shared_ptr<InFlightRecordOp> inFlight;
    {
        QMutexLocker queueLocker(&recentQueueMutex());
        seq = nextRecentOpSeq();
        inFlightRecordSeqs().insert(seq);
        inFlight = std::make_shared<InFlightRecordOp>(seq);
    }
    const QDateTime openedAt = QDateTime::currentDateTimeUtc();
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile())
        return false;
    const QString target = QDir::cleanPath(info.absoluteFilePath());
    QMutexLocker locker(&recentWriteMutex());
    if (seq < committedClearSeq().load(std::memory_order_acquire)) {
        pruneCommittedRecentPathSeqs(seq);
        return false;
    }
    return recordRecentLocked(target, openedAt, recentFile(), desktopRecentFile(), std::nullopt, seq);
}

void FolderModel::recordRecentAsync(const QString &path) {
    const QDateTime openedAt = QDateTime::currentDateTimeUtc();
    const QString destination = recentFile();
    const QString desktopSource = desktopRecentFile();
    quint64 seq = 0;
    std::shared_ptr<InFlightRecordOp> inFlight;
    {
        QMutexLocker queueLocker(&recentQueueMutex());
        seq = nextRecentOpSeq();
        inFlightRecordSeqs().insert(seq);
        inFlight = std::make_shared<InFlightRecordOp>(seq);
        if (pendingLocalClears().load(std::memory_order_acquire) > 0) {
            std::shared_ptr<std::optional<quint64>> pendingClearGen;
            if (latestPendingClear().first == destination)
                pendingClearGen = latestPendingClear().second;
            // A local clear is already in flight: wait behind it on the FIFO
            // writer pool and bind to the exact generation that clear commits,
            // so a later cross-process clear still rejects this open.
            recentWriterPool().start(
                [path, seq, openedAt, destination, desktopSource, pendingClearGen = std::move(pendingClearGen),
                 inFlight = std::move(inFlight)]() mutable {
                    quint64 expectedGeneration = 0;
                    {
                        QMutexLocker locker(&recentWriteMutex());
                        if (seq < committedClearSeq().load(std::memory_order_acquire)) {
                            pruneCommittedRecentPathSeqs(seq);
                            return;
                        }
                        if (pendingClearGen && pendingClearGen->has_value())
                            expectedGeneration = **pendingClearGen;
                        else
                            expectedGeneration = readRecentGeneration(destination);
                    }
                    queueRecentValidation(path, seq, openedAt, destination, desktopSource,
                                          expectedGeneration, std::move(inFlight));
                });
            return;
        }
    }
    // Capture the persisted generation immediately before queuing so a
    // cross-process clear while worker tasks are waiting is never missed, then
    // validate the opened path on listingPool() so a stalled mount cannot block
    // local Recents writes or Clear Recents.
    queueRecentValidation(path, seq, openedAt, destination, desktopSource,
                          readRecentGeneration(destination), std::move(inFlight));
}

static bool clearRecentLocked(const QString &filePath, quint64 clearSeq, bool isDefault,
                              quint64 *committedGeneration = nullptr) {
    QLockFile lock(filePath + QStringLiteral(".lock"));
    if (!lockRecentFile(filePath, lock))
        return false;
    const quint64 nextGeneration = readRecentGeneration(filePath) + 1;
    // Keep an empty Folio-owned file as the migration marker and bump its
    // generation so older async opens cannot repopulate cleared history,
    // independent of wall-clock jumps or future-dated imported entries.
    if (!writeRecentBookmarks(filePath, {}, nextGeneration))
        return false;
    if (committedGeneration)
        *committedGeneration = nextGeneration;
    if (isDefault)
        markClearCommitted(clearSeq);
    auto &pathSeqs = committedRecentPathSeqs();
    for (auto it = pathSeqs.begin(); it != pathSeqs.end(); ) {
        if (it.key().first == filePath && (clearSeq == 0 || it.value() <= clearSeq))
            it = pathSeqs.erase(it);
        else
            ++it;
    }
    return true;
}

bool FolderModel::clearRecent(const QString &path) {
    const QString filePath = path.isEmpty() ? recentFile() : path;
    const bool isDefault = filePath == recentFile();
    QMutexLocker locker(&recentWriteMutex());
    quint64 clearSeq = 0;
    std::shared_ptr<std::optional<quint64>> committedGen;
    if (isDefault) {
        QMutexLocker queueLocker(&recentQueueMutex());
        pendingLocalClears().fetch_add(1, std::memory_order_acq_rel);
        clearSeq = nextRecentOpSeq();
        committedGen = std::make_shared<std::optional<quint64>>();
        latestPendingClear() = {filePath, committedGen};
    }
    const auto finishClear = qScopeGuard([isDefault, committedGen] {
        if (!isDefault)
            return;
        QMutexLocker queueLocker(&recentQueueMutex());
        if (latestPendingClear().second == committedGen)
            latestPendingClear() = {};
        pendingLocalClears().fetch_sub(1, std::memory_order_acq_rel);
    });
    quint64 nextGeneration = 0;
    const bool ok = clearRecentLocked(filePath, clearSeq, isDefault, &nextGeneration);
    if (ok && committedGen)
        *committedGen = nextGeneration;
    return ok;
}

void FolderModel::clearRecentAsync(QObject *context, const std::function<void(bool)> &done) {
    const QString filePath = recentFile();
    auto *watcher = new QFutureWatcher<bool>(context);
    QObject::connect(watcher, &QFutureWatcherBase::finished, context, [watcher, done] {
        const bool ok = watcher->result();
        watcher->deleteLater();
        if (done)
            done(ok);
    });
    QFuture<bool> future;
    {
        QMutexLocker queueLocker(&recentQueueMutex());
        pendingLocalClears().fetch_add(1, std::memory_order_acq_rel);
        const quint64 clearSeq = nextRecentOpSeq();
        auto committedGen = std::make_shared<std::optional<quint64>>();
        latestPendingClear() = {filePath, committedGen};
        future = QtConcurrent::run(&recentWriterPool(), [filePath, clearSeq, committedGen] {
            const auto finishClear = qScopeGuard([committedGen] {
                QMutexLocker queueLocker(&recentQueueMutex());
                if (latestPendingClear().second == committedGen)
                    latestPendingClear() = {};
                pendingLocalClears().fetch_sub(1, std::memory_order_acq_rel);
            });
            QMutexLocker locker(&recentWriteMutex());
            quint64 nextGeneration = 0;
            const bool ok = clearRecentLocked(filePath, clearSeq, true, &nextGeneration);
            if (ok)
                *committedGen = nextGeneration;
            return ok;
        });
    }
    watcher->setFuture(future);
}

void FolderModel::summarize(Entry &entry, bool showHidden) {
    entry.itemCount = -1;
    entry.peek.clear();
    DIR *dir = ::opendir(QFile::encodeName(entry.path).constData());
    if (!dir)
        return;

    static const QSet<QString> pictures{QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
                                        QStringLiteral("webp"), QStringLiteral("gif"), QStringLiteral("heic"),
                                        QStringLiteral("avif"), QStringLiteral("jxl")};
    // Single-pass count and top-2 lexicographically smallest picture names,
    // matching QDir::Name order without allocating or sorting every filename.
    int count = 0;
    QString best[2];
    int found = 0;
    for (;;) {
        errno = 0;
        dirent *ent = ::readdir(dir);
        if (!ent) {
            const int err = errno;
            ::closedir(dir);
            if (err != 0)
                return;
            break;
        }
        const char *raw = ent->d_name;
        if (skipDotEntry(raw, showHidden) || !isExactFilename(raw))
            continue;
        ++count;
        const char *dot = std::strrchr(raw, '.');
        if (!dot || dot[1] == '\0')
            continue;
        const QString ext = QString::fromLatin1(dot + 1).toLower();
        if (!pictures.contains(ext))
            continue;
        const QString name = exactFilename(raw);
        if (found == 0) {
            best[0] = name;
            found = 1;
        } else if (found == 1) {
            if (name < best[0]) {
                best[1] = std::move(best[0]);
                best[0] = name;
            } else {
                best[1] = name;
            }
            found = 2;
        } else if (name < best[1]) {
            if (name < best[0]) {
                best[1] = std::move(best[0]);
                best[0] = name;
            } else {
                best[1] = name;
            }
        }
    }
    entry.itemCount = count;
    const QString prefix = entry.path.endsWith(QLatin1Char('/')) ? entry.path : entry.path + QLatin1Char('/');
    for (int i = 0; i < found; ++i)
        entry.peek << prefix + best[i];
}

static int itemCountBounded(const QString &folder, bool showHidden, const std::function<bool()> &stop, int limit) {
    DIR *dir = ::opendir(QFile::encodeName(folder).constData());
    if (!dir)
        return -1;
    int count = 0;
    int scanned = 0;
    for (;;) {
        errno = 0;
        dirent *ent = ::readdir(dir);
        if (!ent) {
            const int err = errno;
            ::closedir(dir);
            return err != 0 ? -1 : count;
        }
        const char *raw = ent->d_name;
        if (skipDotEntry(raw, showHidden))
            continue;
        if (stop && stop()) {
            ::closedir(dir);
            return -1;
        }
        if (limit > 0 && ++scanned > limit) {
            ::closedir(dir);
            return -2;
        }
        if (isExactFilename(raw))
            ++count;
    }
}

int FolderModel::itemCount(const QString &folder, bool showHidden, const std::function<bool()> &stop) {
    return itemCountBounded(folder, showHidden, stop, 0);
}

void FolderModel::reload() {
    if (m_path.isEmpty())
        return;
    const quint64 generation = ++m_generation;
    *m_latest = generation;
    ++m_countGeneration;
    *m_latestCount = m_countGeneration;
    setLoading(true);

    const QString path = m_path;
    const bool showHidden = m_showHidden;
    const QString sort = m_sort;
    const bool foldersFirst = m_foldersFirst;
    const QString query = m_query;
    const QLocale locale;
    const QVariantList items = m_items;
    const QStringList filter = m_filter;
    const QStringList expanded = expandable() ? QStringList(m_expanded.begin(), m_expanded.end()) : QStringList();
    // A search of a folder shows its matches as they're found.
    if (!query.isEmpty() && path != recentPath() && !isPluginView(path) && !isTrash(path)) {
        searchHere(generation);
        return;
    }
    m_shownQuery.clear();
    const auto latest = m_latest;
    auto *watcher = new QFutureWatcher<std::tuple<QVector<Entry>, QString, QStringList, QHash<QString, QVector<Entry>>, QHash<QString, QString>, RecentWatch>>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, generation] {
        watcher->deleteLater();
        if (generation != m_generation)
            return; // A newer listing replaced this one while it ran.
        m_staleClear.stop();
        const auto [listed, error, trashDirs, open, unread, recentWatch] = watcher->result();
        // The folders opened in place, each with its items under it, and
        // those that can no longer be read closed.
        for (auto it = open.begin(); it != open.end(); ++it)
            if (m_expanded.contains(it.key()))
                m_open.insert(it.key(), it.value());
        for (auto it = unread.begin(); it != unread.end(); ++it)
            if (m_expanded.contains(it.key()))
                failExpanded(it.key(), it.value());
        const QVector<Entry> entries = m_open.isEmpty() ? listed : flatten(listed, m_open);
        // Unchanged (the usual case after showing a remembered listing):
        // leave the items alone, and only fill in folder counts still missing.
        const QVector<Entry> &shown = m_narrow.isEmpty() ? m_entries : m_listed;
        const bool same = error == m_error && !shown.isEmpty() && sameListing(shown, entries);
        if (!same)
            setEntries(entries);
        pruneSelection();
        // The list of recent files doesn't change when one of them is
        // trashed, so their folders are watched too.
        if (m_path == recentPath())
            watchRecentFolders(recentWatch);
        // Every drive's trash is watched while the trash is shown, as the home one is.
        for (const QString &dir : trashDirs.mid(1))
            if (!m_watcher.directories().contains(dir + "/files"))
                m_watcher.addPath(dir + "/files");
        setError(error);
        setLoading(false);
        emit loaded();
        if (error.isEmpty())
            remember();
        else
            recentListings().remove(cacheKey());
        countFolders(generation, std::exchange(m_recountAll, false));
    });
    const QString recentXbel = path == recentPath() ? recentFile() : QString();
    watcher->setFuture(QtConcurrent::run(&FolderModel::listingPool(), [path, recentXbel, showHidden, sort, foldersFirst, query, items, filter, expanded, latest, generation, locale] {
        QString error;
        const auto overtaken = [&] { return *latest != generation; };
        // Finding the drives' trash looks over every mount, so it's done here,
        // off the window's thread.
        const QStringList trashDirs = isTrash(path) ? FileOps::trashDirs() : QStringList();
        // The folders to watch while Recents are shown, and their files'
        // states, found here (a drive can take long to answer) and before
        // the listing, so nothing done while it runs is taken as known.
        const RecentWatch recentWatch =
            path == recentPath() ? recentFolders(recentXbel, showHidden, overtaken) : RecentWatch();
        auto entries = isPluginView(path) ? listItems(items, query)
                     : isTrash(path) ? listTrash(trashDirs, query, showHidden, sort, overtaken, 1000, locale, filter, foldersFirst)
                     : path == recentPath() ? listRecent(recentXbel, showHidden, 200, overtaken)
                     : list(path, showHidden, sort, &error, overtaken, locale, foldersFirst);
        const CompiledFilter compiledFilter(filter);
        if (!isPluginView(path) && !compiledFilter.empty)
            entries.removeIf([&](const Entry &entry) { return !compiledFilter.matches(entry); });
        // Every folder opened in place, read again with it; one that can't
        // be is told by its error.
        QHash<QString, QVector<Entry>> open;
        QHash<QString, QString> unread;
        for (const QString &folder : expanded) {
            if (overtaken())
                break;
            QString why;
            auto items = list(folder, showHidden, sort, &why, overtaken, locale, foldersFirst);
            if (!why.isEmpty()) {
                unread.insert(folder, why);
                continue;
            }
            if (!compiledFilter.empty)
                items.removeIf([&](const Entry &entry) { return !compiledFilter.matches(entry); });
            open.insert(folder, items);
        }
        return std::make_tuple(entries, error, trashDirs, open, unread, recentWatch);
    }));
}

// Counts the folders shown over again: what a copy or a move put in one,
// or took out of it, isn't a change to the folder that lists it.
void FolderModel::recount() {
    // While a listing is under way, m_entries may still belong to the folder
    // left behind; defer the recount until the listing lands instead.
    if (m_loading) {
        m_recountAll = true;
        return;
    }
    countFolders(m_generation, true);
}

void FolderModel::countFolders(quint64 generation, bool again) {
    struct FolderRef {
        int row;
        QString path;
        int count = -1;
    };
    const bool full = again || m_recountAll;
    // Only the folders not counted yet: a listing just read, or one whose
    // counting was overtaken by a re-read (and so remembered without them),
    // unless a full recount is requested or already under way.
    QVector<FolderRef> folders;
    bool hasUncounted = false;
    for (int row = 0; row < m_entries.size(); ++row) {
        if (!m_entries[row].isDir)
            continue;
        if (m_entries[row].itemCount < 0)
            hasUncounted = true;
        if (full || m_entries[row].itemCount < 0)
            folders.push_back({row, m_entries[row].path, -1});
    }
    if (!again && !hasUncounted)
        return;
    if (folders.isEmpty()) {
        m_recountAll = false;
        return;
    }

    const bool showHidden = m_showHidden;
    m_recountAll = full;
    const quint64 countGeneration = ++m_countGeneration;
    *m_latestCount = countGeneration;
    auto *watcher = new QFutureWatcher<QVector<FolderRef>>(this);
    // Lazily maps path -> m_listed row while narrowed so updating m_listed
    // stays O(1) per folder instead of scanning linearly on every count.
    auto listedIndex = std::make_shared<QHash<QString, int>>();
    connect(watcher, &QFutureWatcherBase::resultsReadyAt, this, [this, watcher, generation, countGeneration, listedIndex](int from, int to) {
        if (generation != m_generation || countGeneration != m_countGeneration)
            return;
        if (!m_narrow.isEmpty() && listedIndex->isEmpty() && !m_listed.isEmpty()) {
            listedIndex->reserve(m_listed.size());
            for (int row = 0; row < m_listed.size(); ++row)
                listedIndex->insert(m_listed[row].path, row);
        }
        QVector<int> updated;
        for (int i = from; i < to; ++i) {
            for (const auto &summary : watcher->resultAt(i)) {
                int row = summary.row;
                if (row < 0 || row >= m_entries.size() || m_entries[row].path != summary.path)
                    row = indexOfPath(summary.path);
                if (row < 0 || m_entries[row].itemCount == summary.count)
                    continue;
                m_entries[row].itemCount = summary.count;
                if (!m_narrow.isEmpty()) {
                    if (const auto it = listedIndex->constFind(summary.path);
                        it != listedIndex->cend() && *it < m_listed.size() && m_listed[*it].path == summary.path)
                        m_listed[*it].itemCount = summary.count;
                }
                updated.push_back(row);
            }
        }
        if (updated.isEmpty())
            return;
        emitRowsChanged(std::move(updated), ItemCountRole);
        // QML re-reads its get() snapshots (the current item, which the
        // details column shows) on countChanged, and the counts they show
        // just arrived.
        emit countChanged();
    });
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, generation, countGeneration, full] {
        watcher->deleteLater();
        if (generation != m_generation || countGeneration != m_countGeneration)
            return;
        if (full && !m_loading)
            m_recountAll = false;
        remember();
    });
    const auto latest = m_latest;
    const auto latestCount = m_latestCount;
    watcher->setFuture(QtConcurrent::run([folders, showHidden, latest, generation, latestCount, countGeneration](QPromise<QVector<FolderRef>> &promise) mutable {
        // Overtaken (another folder, a re-read, or a newer count), the counts
        // would be thrown away, so it stops instead of listing every subfolder.
        const auto overtaken = [&] { return *latest != generation || *latestCount != countGeneration; };
        constexpr int fastPassLimit = 1024;
        QVector<FolderRef> batch;
        QVector<FolderRef> large;
        QElapsedTimer since;
        since.start();
        // Pass 1: count ordinary folders first and stream them in small
        // batches so one huge folder (e.g. node_modules) never holds back its
        // siblings' counts.
        for (auto &folder : folders) {
            if (overtaken())
                return;
            const int c = itemCountBounded(folder.path, showHidden, overtaken, fastPassLimit);
            if (overtaken())
                return;
            if (c == -1)
                continue;
            if (c == -2) {
                large.push_back(folder);
                continue;
            }
            folder.count = c;
            batch.push_back(folder);
            if (batch.size() >= 32 || since.elapsed() >= 40) {
                promise.addResult(std::move(batch));
                batch.clear();
                since.restart();
            }
        }
        if (!batch.isEmpty())
            promise.addResult(std::move(batch));
        // Pass 2: finish the huge folders and emit each as soon as it lands.
        for (auto &folder : large) {
            if (overtaken())
                return;
            const int c = itemCount(folder.path, showHidden, overtaken);
            if (overtaken())
                return;
            if (c < 0)
                continue;
            folder.count = c;
            promise.addResult(QVector<FolderRef>{folder});
        }
    }));
}

QVariantMap FolderModel::get(int row) const {
    if (row < 0 || row >= m_entries.size())
        return {};
    const Entry &e = m_entries.at(row);
    QVariantMap map = toMap(e);
    map.insert("selected", m_selected.contains(e.path));
    map.insert("expanded", m_expanded.contains(e.path));
    return map;
}

QVariantMap FolderModel::toMap(const Entry &entry) {
    return {
        {"name", entry.name}, {"path", entry.path}, {"isDir", entry.isDir}, {"size", entry.size},
        {"modified", entry.modified}, {"kind", entry.kind}, {"mime", entry.mime},
        {"extension", entry.extension}, {"itemCount", entry.itemCount}, {"icon", entry.icon},
        {"details", entry.details}, {"depth", entry.depth},
    };
}

void FolderModel::emitRowsChanged(QVector<int> rows, int role) {
    if (rows.isEmpty())
        return;
    std::sort(rows.begin(), rows.end());
    int i = 0;
    while (i < rows.size()) {
        int j = i;
        while (j + 1 < rows.size() && rows[j + 1] <= rows[j] + 1)
            ++j;
        emit dataChanged(index(rows[i]), index(rows[j]), {role});
        i = j + 1;
    }
}

void FolderModel::pruneSelection() {
    if (m_selected.isEmpty())
        return;
    QSet<QString> still;
    for (const Entry &e : std::as_const(m_entries))
        if (m_selected.contains(e.path))
            still.insert(e.path);
    if (still != m_selected) {
        m_selected = std::move(still);
        emit selectionChanged();
    }
}

void FolderModel::setSelected(const QSet<QString> &paths) {
    if (paths == m_selected)
        return;
    const QSet<QString> previous = std::move(m_selected);
    m_selected = paths;
    if (!m_entries.isEmpty()) {
        // Emit dataChanged only for rows whose selection actually changed when
        // moving the cursor or toggling individual items in a large folder.
        if (previous.size() + m_selected.size() <= 16) {
            ensurePathIndex();
            QVector<int> changed;
            for (const QString &p : previous)
                if (!m_selected.contains(p))
                    if (const auto it = m_pathIndex.constFind(p); it != m_pathIndex.cend())
                        changed.push_back(*it);
            for (const QString &p : m_selected)
                if (!previous.contains(p))
                    if (const auto it = m_pathIndex.constFind(p); it != m_pathIndex.cend())
                        changed.push_back(*it);
            emitRowsChanged(std::move(changed), SelectedRole);
        } else {
            emit dataChanged(index(0), index(m_entries.size() - 1), {SelectedRole});
        }
    }
    emit selectionChanged();
}

void FolderModel::selectOnly(int row) {
    setSelected(row >= 0 && row < m_entries.size() ? QSet<QString>{m_entries[row].path} : QSet<QString>{});
}

void FolderModel::toggleSelected(int row) {
    if (row < 0 || row >= m_entries.size())
        return;
    QSet<QString> paths = m_selected;
    const QString path = m_entries[row].path;
    if (!paths.remove(path))
        paths.insert(path);
    setSelected(paths);
}

void FolderModel::selectRange(int from, int to, bool add) {
    if (m_entries.isEmpty())
        return;
    from = qBound(0, from, int(m_entries.size()) - 1);
    to = qBound(0, to, int(m_entries.size()) - 1);
    QSet<QString> paths = add ? m_selected : QSet<QString>{};
    for (int row = qMin(from, to); row <= qMax(from, to); ++row)
        paths.insert(m_entries[row].path);
    setSelected(paths);
}

void FolderModel::selectRows(const QList<int> &rows) {
    QSet<QString> paths;
    for (int row : rows)
        if (row >= 0 && row < m_entries.size())
            paths.insert(m_entries[row].path);
    setSelected(paths);
}

void FolderModel::selectAll() {
    QSet<QString> paths;
    for (const Entry &e : m_entries)
        paths.insert(e.path);
    setSelected(paths);
}

void FolderModel::clearSelection() {
    setSelected({});
}

bool FolderModel::isSelected(int row) const {
    return row >= 0 && row < m_entries.size() && m_selected.contains(m_entries[row].path);
}

QStringList FolderModel::selectedPaths() const {
    // In the folder's order, not the order they were picked in.
    QStringList paths;
    for (const Entry &e : m_entries)
        if (m_selected.contains(e.path))
            paths << e.path;
    return paths;
}

// Among the folder's own items, not those of a folder opened in place.
int FolderModel::indexOf(const QString &name) const {
    for (int row = 0; row < m_entries.size(); ++row)
        if (m_entries[row].depth == 0 && m_entries[row].name == name)
            return row;
    return -1;
}

void FolderModel::searchHere(quint64 generation) {
    const QString path = m_path, query = m_query, sort = m_sort;
    const bool showHidden = m_showHidden;
    const bool foldersFirst = m_foldersFirst;
    const QStringList filter = m_filter;
    const QLocale locale;
    const auto latest = m_latest;
    // A new search starts empty and fills in as matches are found. The same
    // one again (the folder changed under it) leaves its matches up, and
    // replaces them only if they've changed once it's done.
    const bool fresh = query != m_shownQuery;
    m_shownQuery = query;
    m_staleClear.stop();
    if (fresh)
        clearEntries();
    setError({});
    auto *watcher = new QFutureWatcher<QVector<Entry>>(this);
    // Told once, at its first matches, so the cursor goes to the first.
    auto announced = std::make_shared<bool>(false);
    connect(watcher, &QFutureWatcherBase::resultsReadyAt, this, [this, watcher, generation, fresh, announced](int from, int to) {
        if (generation != m_generation || !fresh)
            return;
        for (int i = from; i < to; ++i)
            insertFound(watcher->resultAt(i));
        if (!*announced && !m_entries.isEmpty()) {
            *announced = true;
            emit loaded();
        }
    });
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, generation, fresh, announced] {
        watcher->deleteLater();
        if (generation != m_generation)
            return;
        if (!fresh) {
            QVector<Entry> all;
            for (const QVector<Entry> &found : watcher->future().results())
                all += found;
            sortEntries(all, m_sort, QLocale(), m_foldersFirst);
            if (!sameListing(m_entries, all))
                setEntries(all);
            // What was selected and is no longer found isn't selected.
            pruneSelection();
        }
        setLoading(false);
        emit loaded();
        countFolders(generation, std::exchange(m_recountAll, false));
    });
    watcher->setFuture(QtConcurrent::run(&FolderModel::listingPool(), [path, query, showHidden, sort, foldersFirst, filter, locale, latest, generation](QPromise<QVector<Entry>> &promise) {
        search(path, query, showHidden, sort, [&] { return *latest != generation; }, 1000, locale, filter,
               [&](const QVector<Entry> &found) { promise.addResult(found); }, foldersFirst);
    }));
}

void FolderModel::insertFound(const QVector<Entry> &found) {
    if (found.isEmpty())
        return;
    if (m_entries.isEmpty()) {
        QVector<Entry> sorted = found;
        sortEntries(sorted, m_sort, QLocale(), m_foldersFirst);
        beginInsertRows({}, 0, int(sorted.size()) - 1);
        m_entries = std::move(sorted);
        m_pathIndexDirty = true;
        endInsertRows();
        emit countChanged();
        return;
    }
    const auto order = before(m_sort, QLocale(), m_foldersFirst);
    for (const Entry &e : found) {
        const int row = int(std::upper_bound(m_entries.begin(), m_entries.end(), e, order) - m_entries.begin());
        beginInsertRows({}, row, row);
        m_entries.insert(row, e);
        m_pathIndexDirty = true;
        endInsertRows();
    }
    emit countChanged();
}

bool FolderModel::expandable() const {
    return !m_path.isEmpty() && !isView(m_path) && !isTrash(m_path) && m_query.isEmpty() && m_narrow.isEmpty();
}

QVector<FolderModel::Entry> FolderModel::flatten(const QVector<Entry> &entries, const QHash<QString, QVector<Entry>> &open, int depth) {
    QVector<Entry> rows;
    for (Entry e : entries) {
        e.depth = depth;
        rows.push_back(e);
        if (e.isDir)
            if (const auto inside = open.constFind(e.path); inside != open.constEnd())
                rows += flatten(*inside, open, depth + 1);
    }
    return rows;
}

bool FolderModel::isExpanded(int row) const {
    return row >= 0 && row < m_entries.size() && m_expanded.contains(m_entries[row].path);
}

int FolderModel::parentRow(int row) const {
    if (row < 0 || row >= m_entries.size())
        return -1;
    for (int above = row - 1; above >= 0; --above)
        if (m_entries[above].depth < m_entries[row].depth)
            return above;
    return -1;
}

void FolderModel::setExpanded(int row, bool expanded) {
    if (row < 0 || row >= m_entries.size() || !m_entries[row].isDir || !expandable()
        || expanded == m_expanded.contains(m_entries[row].path))
        return;
    const QString folder = m_entries[row].path;
    const QModelIndex at = index(row);
    if (!expanded) {
        // It, and every folder opened inside it, close.
        const QString inside = folder + '/';
        for (auto it = m_expanded.begin(); it != m_expanded.end();) {
            if (*it == folder || it->startsWith(inside)) {
                m_watcher.removePath(*it);
                m_open.remove(*it);
                m_opening.remove(*it);
                it = m_expanded.erase(it);
            } else {
                ++it;
            }
        }
        int end = row + 1;
        while (end < m_entries.size() && m_entries[end].depth > m_entries[row].depth)
            ++end;
        if (end > row + 1) {
            QStringList removed;
            if (!m_selected.isEmpty()) {
                for (int r = row + 1; r < end; ++r)
                    if (m_selected.contains(m_entries[r].path))
                        removed << m_entries[r].path;
            }
            beginRemoveRows({}, row + 1, end - 1);
            m_entries.remove(row + 1, end - row - 1);
            m_pathIndexDirty = true;
            endRemoveRows();
            emit countChanged();
            // What was selected inside goes with it.
            if (!removed.isEmpty()) {
                for (const QString &p : removed)
                    m_selected.remove(p);
                emit selectionChanged();
            }
        }
        emit dataChanged(at, at, {ExpandedRole});
        return;
    }

    m_expanded.insert(folder);
    m_watcher.addPath(folder);
    emit dataChanged(at, at, {ExpandedRole});
    const quint64 opening = ++m_openings;
    m_opening.insert(folder, opening);
    const quint64 generation = m_generation;
    const bool showHidden = m_showHidden;
    const QString sort = m_sort;
    const bool foldersFirst = m_foldersFirst;
    const QStringList filter = m_filter;
    const QLocale locale;
    const auto latest = m_latest;
    auto *watcher = new QFutureWatcher<std::pair<QVector<Entry>, QString>>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, generation, folder, opening] {
        watcher->deleteLater();
        // A re-read since (which reads it too), or closed meanwhile, and
        // perhaps opened again: only this opening's reading counts.
        if (generation != m_generation || m_opening.value(folder) != opening)
            return;
        m_opening.remove(folder);
        const auto &[items, error] = watcher->result();
        if (!error.isEmpty()) {
            failExpanded(folder, error);
            return;
        }
        const int row = indexOfPath(folder);
        if (row < 0)
            return;
        m_open.insert(folder, items);
        // A re-read that finished first may have listed it already: its rows
        // are replaced, never listed twice.
        int end = row + 1;
        while (end < m_entries.size() && m_entries[end].depth > m_entries[row].depth)
            ++end;
        if (end > row + 1) {
            beginRemoveRows({}, row + 1, end - 1);
            m_entries.remove(row + 1, end - row - 1);
            m_pathIndexDirty = true;
            endRemoveRows();
        }
        const QVector<Entry> rows = flatten(items, m_open, m_entries[row].depth + 1);
        if (rows.isEmpty())
            return;
        beginInsertRows({}, row + 1, row + int(rows.size()));
        const qsizetype oldSize = m_entries.size();
        const qsizetype insertAt = row + 1;
        const qsizetype add = rows.size();
        m_entries.resize(oldSize + add);
        std::move_backward(m_entries.begin() + insertAt, m_entries.begin() + oldSize, m_entries.end());
        std::copy(rows.cbegin(), rows.cend(), m_entries.begin() + insertAt);
        m_pathIndexDirty = true;
        endInsertRows();
        emit countChanged();
        if (!m_loading)
            countFolders(generation);
    });
    watcher->setFuture(QtConcurrent::run(&FolderModel::listingPool(), [folder, showHidden, sort, foldersFirst, filter, latest, generation, locale] {
        QString error;
        auto items = list(folder, showHidden, sort, &error, [&] { return *latest != generation; }, locale, foldersFirst);
        const CompiledFilter compiledFilter(filter);
        if (!compiledFilter.empty)
            items.removeIf([&](const Entry &entry) { return !compiledFilter.matches(entry); });
        return std::make_pair(items, error);
    }));
}

void FolderModel::failExpanded(const QString &folder, const QString &error) {
    // Closed as a click on its arrow would, its items (if any were shown)
    // going with it.
    if (const int row = indexOfPath(folder); row >= 0 && m_expanded.contains(folder)) {
        setExpanded(row, false);
    } else {
        m_expanded.remove(folder);
        m_open.remove(folder);
        m_opening.remove(folder);
        m_watcher.removePath(folder);
    }
    //: %1 is a folder's name, %2 why it couldn't be opened.
    emit expandFailed(tr("%1: %2").arg(QFileInfo(folder).fileName(), error));
}

void FolderModel::forgetExpanded() {
    for (const QString &folder : std::as_const(m_expanded))
        if (folder != m_path)
            m_watcher.removePath(folder);
    m_expanded.clear();
    m_open.clear();
    m_opening.clear();
}

void FolderModel::collapseAll() {
    if (m_expanded.isEmpty())
        return;
    forgetExpanded();
    QVector<Entry> own;
    for (const Entry &e : std::as_const(m_entries))
        if (e.depth == 0)
            own.push_back(e);
    setEntries(own);
    pruneSelection();
}

int FolderModel::indexOfPath(const QString &path) const {
    ensurePathIndex();
    return m_pathIndex.value(path, -1);
}

void FolderModel::setLoading(bool loading) {
    if (loading == m_loading)
        return;
    m_loading = loading;
    emit loadingChanged();
}

void FolderModel::setError(const QString &error) {
    if (error == m_error)
        return;
    m_error = error;
    emit errorChanged();
}
