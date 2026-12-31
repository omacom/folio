#include "backend.h"
#include "fileops.h"
#include "previewer.h"

#include <QClipboard>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QThreadPool>
#include <QGuiApplication>
#include <QImageReader>
#include <QMimeDatabase>
#include <QLockFile>
#include <QPointer>
#include <QSaveFile>
#include <QScopeGuard>
#include <QSet>
#include <QSettings>
#include <QStorageInfo>
#include <QUrl>
#include <QtConcurrent>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
QList<Backend *> &liveBackends() {
    static QList<Backend *> list;
    return list;
}
}

Backend::Backend(const QString &home, QObject *parent)
    : QObject(parent), m_home(home.isEmpty() ? QDir::homePath() : home) {
    liveBackends().append(this);
    m_folder.setFoldersFirst(foldersFirstDefault());
    m_folder.setHiddenPatterns(hiddenPatternsDefault());
    m_noticeTimer.setSingleShot(true);
    m_noticeTimer.setInterval(4000);
    connect(&m_noticeTimer, &QTimer::timeout, this, [this] {
        m_notice.clear();
        emit noticeChanged();
    });
    connect(&m_mounter, &Mounter::mounted, this, [this](const QString &folder) {
        setBusy({});
        // The mount's folder is known now, so the plugin's row can light up.
        if (m_plugins)
            m_plugins->mountsChanged();
        arrive(folder);
    });
    connect(&m_mounter, &Mounter::failed, this, [this](const QString &error) {
        setBusy({});
        // An empty error is the user cancelling the sign-in: nothing to report.
        if (!error.isEmpty())
            setMessage(tr("Couldn't connect to %1: %2").arg(m_mountName, error));
    });
    // The preview reports each file it steps to, and the grid follows.
    connect(&m_preview, &QProcess::readyReadStandardOutput, this, [this] {
        while (m_preview.canReadLine())
            previewSaid(QString::fromUtf8(m_preview.readLine()).trimmed());
    });
    connect(&m_preview, &QProcess::stateChanged, this, &Backend::previewingChanged);
    connect(&m_preview, &QProcess::finished, this, [this](int, QProcess::ExitStatus status) {
        // A decoder that crashed took down the preview, not Folio; say so
        // rather than letting the window just vanish. Closing it from here
        // ends it with SIGTERM, which QProcess also reports as a crash.
        if (status == QProcess::CrashExit && !m_closingPreview)
            setMessage(tr("The preview closed unexpectedly on %1.").arg(QFileInfo(m_previewed).fileName()));
    });
}

QString Backend::gvfsRoot() {
    return Mounter::root();
}

// What a gvfs mount is called on screen: the host or server from its
// folder's name ("sftp:host=nas,user=me", "smb-share:server=nas,...").
QString Backend::mountLabel(const QString &mountFolder) {
    QString host = mountFolder;
    for (const QString &field : mountFolder.section(':', 1).split(','))
        if (field.startsWith("host=") || field.startsWith("server="))
            host = field.section('=', 1);
    return host;
}

QString Backend::mountName(const QString &mount) const {
    const QString name = m_plugins ? m_plugins->nameForMount(mount) : QString();
    return name.isEmpty() ? mountLabel(QFileInfo(mount).fileName()) : name;
}

// Where the removable or extra drive holding `path` is mounted, when it's one
// (under /run/media, /media or /mnt), so its path starts at its name rather
// than at /run/media/<user>/.
static QString driveRoot(const QString &path) {
    static const QStringList places{"/run/media/", "/media/", "/mnt/"};
    for (const QString &place : places) {
        if (!path.startsWith(place))
            continue;
        const QString root = QStorageInfo(path).rootPath();
        if (root.startsWith(place) && (path == root || path.startsWith(root + "/")))
            return root;
    }
    return {};
}

QString Backend::title() const {
    const QString p = path();
    if (p == FolderModel::recentPath())
        return tr("Recents");
    if (FolderModel::isPluginView(p))
        return m_plugins ? m_plugins->views().value(p).toMap().value("title").toString() : p;
    if (p == trashPath())
        return tr("Trash");
    if (p == m_home)
        return tr("Home");
    if (p == "/")
        return tr("Computer");
    if (QFileInfo(p).absolutePath() == gvfsRoot())
        return mountName(p);
    if (driveRoot(p) == p)
        return driveName(p);
    return QFileInfo(p).fileName();
}

QVariantList Backend::crumbs() const {
    // Breadcrumbs start at the nearest root that means something to a person:
    // ~ for home, another machine's name for its mount, a drive's name for
    // a drive, / otherwise.
    const QString p = path();
    if (p == FolderModel::recentPath())
        return {QVariantMap{{"name", tr("Recents")}, {"path", p}}};
    if (FolderModel::isPluginView(p))
        return {QVariantMap{{"name", title()}, {"path", p}}};
    // The trash's files folder is an implementation detail; it's "Trash".
    if (p == trashPath())
        return {QVariantMap{{"name", tr("Trash")}, {"path", p}}};
    QString base = "/";
    QString label = "/";
    if (p == m_home || p.startsWith(m_home + "/")) {
        base = m_home;
        label = "~";
    } else if (p.startsWith(gvfsRoot() + "/")) {
        const QString mount = p.section('/', 0, 5);
        base = mount;
        label = mountName(mount);
    } else if (const QString drive = driveRoot(p); !drive.isEmpty()) {
        base = drive;
        label = driveName(drive);
    }

    QVariantList crumbs{QVariantMap{{"name", label}, {"path", base}}};
    const QString rest = p.mid(base.length());
    QString walk = base;
    for (const QString &part : rest.split('/', Qt::SkipEmptyParts)) {
        walk = walk.endsWith('/') ? walk + part : walk + "/" + part;
        crumbs << QVariantMap{{"name", part}, {"path", walk}};
    }
    return crumbs;
}

QString Backend::s_settingsFile;

namespace {
QSettings sortSettings(const QString &file) {
    return file.isEmpty() ? QSettings() : QSettings(file, QSettings::IniFormat);
}

// The folders with an order of their own, by path.
QHash<QString, QString> readSorts(QSettings &settings) {
    QHash<QString, QString> sorts;
    const int count = settings.beginReadArray("sorts");
    for (int i = 0; i < count; ++i) {
        settings.setArrayIndex(i);
        sorts.insert(settings.value("path").toString(), settings.value("sort").toString());
    }
    settings.endArray();
    return sorts;
}

// Splits `text` on `;` (and `,` for raw INI lines), trimming whitespace and
// dropping empty or duplicate entries while keeping order.
void appendHiddenPatterns(QStringList &patterns, QSet<QString> &seen, const QString &text, bool fromRawIni) {
    for (const QString &semiPart : text.split(QLatin1Char(';'))) {
        const QStringList subParts = fromRawIni ? semiPart.split(QLatin1Char(',')) : QStringList{semiPart};
        for (const QString &part : subParts) {
            QString trimmed = part.trimmed();
            if (fromRawIni && trimmed.size() >= 2
                && trimmed.startsWith(QLatin1Char('"')) && trimmed.endsWith(QLatin1Char('"'))) {
                trimmed = trimmed.mid(1, trimmed.size() - 2).trimmed();
            }
            if (!trimmed.isEmpty() && !seen.contains(trimmed)) {
                seen.insert(trimmed);
                patterns.push_back(trimmed);
            }
        }
    }
}

bool hasUnquotedSemicolon(const QString &text) {
    bool inQuotes = false;
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        if (inQuotes && c == QLatin1Char('\\') && i + 1 < text.size()) {
            ++i;
            continue;
        }
        if (c == QLatin1Char('"'))
            inQuotes = !inQuotes;
        else if (c == QLatin1Char(';') && !inQuotes)
            return true;
    }
    return false;
}

bool isQtTypeMarker(const QString &rawValue) {
    static const QStringList markers{
        QStringLiteral("@Variant("),
        QStringLiteral("@Invalid()"),
        QStringLiteral("@ByteArray("),
        QStringLiteral("@Rect("),
        QStringLiteral("@Size("),
        QStringLiteral("@Point("),
    };
    for (const QString &marker : markers)
        if (rawValue.startsWith(marker))
            return true;
    return false;
}

QStringList patternsFromQSettings(QSettings &settings) {
    QStringList patterns;
    QSet<QString> seen;
    for (const QString &entry : settings.value("hiddenPatterns").toStringList())
        appendHiddenPatterns(patterns, seen, entry, false);
    return patterns;
}

bool isGeneralSectionHeader(const QString &trimmed, bool &inGeneral) {
    if (!trimmed.startsWith(QLatin1Char('[')) || !trimmed.endsWith(QLatin1Char(']')))
        return false;
    const QString section = trimmed.mid(1, trimmed.size() - 2).trimmed();
    inGeneral = section.compare(QLatin1String("General"), Qt::CaseInsensitive) == 0
                || section.compare(QLatin1String("%General"), Qt::CaseInsensitive) == 0;
    return true;
}

QString iniQuotedHiddenPatterns(const QStringList &patterns) {
    QString value = patterns.join(QLatin1Char(';'));
    // QSettings::IniFormat escapes a leading `@` by doubling it so it is never
    // mistaken for a Qt type marker on read.
    if (value.startsWith(QLatin1Char('@')))
        value.prepend(QLatin1Char('@'));
    value.replace(QLatin1Char('\\'), QLatin1String("\\\\"));
    value.replace(QLatin1Char('"'), QLatin1String("\\\""));
    return QLatin1Char('"') + value + QLatin1Char('"');
}

// Filename globs hidden alongside dotfiles when Show Hidden Files is off.
// QSettings::IniFormat treats an unquoted `;` as an inline comment, so read
// the raw INI line from the top-level / [General] section first to preserve
// hand-written `hiddenPatterns=*.aux;*.log;*.synctex.gz`, while still
// supporting quoted strings, comma lists, and QSettings @Variant lists.
QStringList readHiddenPatterns(QSettings &settings, bool *needsNormalize = nullptr) {
    if (needsNormalize)
        *needsNormalize = false;
    QStringList patterns;
    QSet<QString> seen;

    QString rawValue;
    bool hasKey = false;
    QFile file(settings.fileName());
    if (file.open(QIODevice::ReadOnly)) {
        bool inGeneral = true;
        bool firstLine = true;
        while (!file.atEnd()) {
            QString line = QString::fromUtf8(file.readLine());
            if (firstLine) {
                firstLine = false;
                if (line.startsWith(QChar(0xFEFF)))
                    line.remove(0, 1);
            }
            const QString trimmed = line.trimmed();
            if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char('#')) || trimmed.startsWith(QLatin1Char(';')))
                continue;
            if (isGeneralSectionHeader(trimmed, inGeneral))
                continue;
            if (!inGeneral)
                continue;
            const qsizetype eq = trimmed.indexOf(QLatin1Char('='));
            if (eq < 0)
                continue;
            if (trimmed.left(eq).trimmed() == QLatin1String("hiddenPatterns")) {
                rawValue = trimmed.mid(eq + 1).trimmed();
                hasKey = true;
            }
        }
    }

    if (!hasKey)
        return patterns;

    if (isQtTypeMarker(rawValue) || !hasUnquotedSemicolon(rawValue))
        return patternsFromQSettings(settings);

    appendHiddenPatterns(patterns, seen, rawValue, true);
    if (needsNormalize)
        *needsNormalize = (patterns != patternsFromQSettings(settings));
    return patterns;
}

// Surgically quotes active unquoted `hiddenPatterns=...` line(s) in place via
// QSaveFile so all unrelated lines, whitespace, and comments stay untouched.
void quoteHiddenPatternsLineInFile(const QString &filePath) {
    if (filePath.isEmpty() || !QFileInfo::exists(filePath))
        return;
    if (!QFileInfo(filePath).isWritable() || !QFileInfo(QFileInfo(filePath).absolutePath()).isWritable())
        return;
    QLockFile lock(filePath + QStringLiteral(".sorts.lock"));
    if (!lock.tryLock(100))
        return;

    QSettings settings(filePath, QSettings::IniFormat);
    settings.sync();
    bool needsNormalize = false;
    const QStringList patterns = readHiddenPatterns(settings, &needsNormalize);
    if (!needsNormalize || patterns.isEmpty())
        return;

    QFile in(filePath);
    if (!in.open(QIODevice::ReadOnly))
        return;
    const QByteArray rawBytes = in.readAll();
    in.close();

    const QString text = QString::fromUtf8(rawBytes);
    const QString quoted = iniQuotedHiddenPatterns(patterns);

    QString output;
    output.reserve(text.size() + 16);
    bool inGeneral = true;
    bool changed = false;
    qsizetype lastEqOutPos = -1;
    qsizetype pos = 0;
    bool firstLine = true;
    while (pos < text.size()) {
        const qsizetype nl = text.indexOf(QLatin1Char('\n'), pos);
        qsizetype lineEnd = nl < 0 ? text.size() : nl;
        QString eol;
        if (nl >= 0) {
            if (lineEnd > pos && text.at(lineEnd - 1) == QLatin1Char('\r')) {
                --lineEnd;
                eol = QStringLiteral("\r\n");
            } else {
                eol = QStringLiteral("\n");
            }
        }
        const QString rawLine = text.mid(pos, lineEnd - pos);
        pos = nl < 0 ? text.size() : nl + 1;

        QString parseLine = rawLine;
        QString bom;
        if (firstLine) {
            firstLine = false;
            if (parseLine.startsWith(QChar(0xFEFF))) {
                bom = QString(QChar(0xFEFF));
                parseLine.remove(0, 1);
            }
        }
        const QString trimmed = parseLine.trimmed();
        if (!trimmed.isEmpty() && !trimmed.startsWith(QLatin1Char('#')) && !trimmed.startsWith(QLatin1Char(';'))) {
            if (isGeneralSectionHeader(trimmed, inGeneral)) {
                output += rawLine + eol;
                continue;
            }
            if (inGeneral) {
                const qsizetype eq = parseLine.indexOf(QLatin1Char('='));
                if (eq >= 0 && parseLine.left(eq).trimmed() == QLatin1String("hiddenPatterns")) {
                    output += bom + parseLine.left(eq + 1);
                    lastEqOutPos = output.size();
                    output += quoted + eol;
                    changed = true;
                    continue;
                }
            }
        }
        output += rawLine + eol;
    }
    if (!changed)
        return;

    QByteArray outBytes = output.toUtf8();
    // Ensure size changes so any already-open QSettings instance reloads the
    // quoted line on sync() even within the same filesystem timestamp tick.
    if (outBytes.size() == rawBytes.size() && lastEqOutPos >= 0) {
        output.insert(lastEqOutPos, QLatin1Char(' '));
        outBytes = output.toUtf8();
    }

    QSaveFile out(filePath);
    if (!out.open(QIODevice::WriteOnly))
        return;
    if (out.write(outBytes) != outBytes.size())
        return;
    out.commit();
}

// What `path` takes from the folders above it. Views (Recents, plugins')
// have nothing above them.
QString inherited(const QHash<QString, QString> &sorts, QString path) {
    if (FolderModel::isView(path) || !path.startsWith('/'))
        return "name";
    while (path != "/") {
        path = QFileInfo(path).path();
        if (sorts.contains(path))
            return sorts.value(path);
    }
    return "name";
}
// Cached per settings file and its on-disk stat, so sortFor() doesn't
// reopen and parse folio.conf on every column or navigation while still
// picking up changes made by another Folio process (such as the chooser).
struct FileStamp {
    bool existed = false;
    qint64 mtimeSec = 0;
    qint64 mtimeNsec = 0;
    qint64 size = 0;

    static FileStamp of(const QString &path) {
        struct stat st{};
        if (::stat(QFile::encodeName(path).constData(), &st) != 0)
            return {};
        return {true, st.st_mtim.tv_sec, st.st_mtim.tv_nsec, st.st_size};
    }
    bool operator==(const FileStamp &other) const {
        return existed == other.existed
               && (!existed || (mtimeSec == other.mtimeSec && mtimeNsec == other.mtimeNsec && size == other.size));
    }
};

struct SortsCache {
    QString file;
    FileStamp stamp;
    QHash<QString, QString> sorts;
    bool foldersFirst = false;
    QStringList hiddenPatterns;
};

SortsCache &sortsCache() {
    static SortsCache cache;
    return cache;
}

const SortsCache &cachedSettings(const QString &file) {
    static const QString defaultPath = QSettings().fileName();
    const QString path = file.isEmpty() ? defaultPath : file;
    const FileStamp stamp = FileStamp::of(path);
    auto &cache = sortsCache();
    if (cache.file == path && cache.stamp == stamp)
        return cache;
    cache.file = path;
    cache.stamp = stamp;
    if (stamp.existed) {
        QSettings settings = sortSettings(file);
        cache.sorts = readSorts(settings);
        cache.foldersFirst = settings.value("foldersFirst", false).toBool();
        cache.hiddenPatterns = readHiddenPatterns(settings);
    } else {
        cache.sorts.clear();
        cache.foldersFirst = false;
        cache.hiddenPatterns.clear();
    }
    return cache;
}
template <typename Mutate>
void updateSettings(const QString &file, Mutate &&mutate) {
    QSettings settings = sortSettings(file);
    const QString filePath = settings.fileName();
    // QLockFile does not create missing parent folders, so ensure the
    // settings directory exists before taking the lock (for example on a
    // fresh profile before folio.conf has been written).
    QDir().mkpath(QFileInfo(filePath).absolutePath());
    // Settings are read and rewritten whole under a lock so another Folio
    // (a file chooser, say) doing the same at once can't undo this choice.
    QLockFile lock(filePath + ".sorts.lock");
    if (!lock.lock())
        return;
    settings.sync();
    auto sorts = readSorts(settings);
    bool foldersFirst = settings.value("foldersFirst", false).toBool();
    bool needsNormalize = false;
    QStringList hiddenPatterns = readHiddenPatterns(settings, &needsNormalize);
    // Re-store as a properly quoted string so QSettings::sync() never
    // truncates a hand-written unquoted `hiddenPatterns=*.aux;*.log` value.
    if (needsNormalize && !hiddenPatterns.isEmpty())
        settings.setValue("hiddenPatterns", hiddenPatterns.join(QLatin1Char(';')));
    mutate(settings, sorts, foldersFirst);
    settings.sync();
    auto &cache = sortsCache();
    cache.file = filePath;
    cache.stamp = FileStamp::of(filePath);
    cache.sorts = std::move(sorts);
    cache.foldersFirst = foldersFirst;
    cache.hiddenPatterns = std::move(hiddenPatterns);
}
}

QString Backend::sortFor(const QString &path) {
    const auto &sorts = cachedSettings(s_settingsFile).sorts;
    return sorts.contains(path) ? sorts.value(path) : inherited(sorts, path);
}

bool Backend::foldersFirstDefault() {
    return cachedSettings(s_settingsFile).foldersFirst;
}

QStringList Backend::hiddenPatternsDefault() {
    return cachedSettings(s_settingsFile).hiddenPatterns;
}

void Backend::preserveHiddenPatterns(QSettings &settings) {
    bool needsNormalize = false;
    const QStringList patterns = readHiddenPatterns(settings, &needsNormalize);
    if (needsNormalize && !patterns.isEmpty())
        settings.setValue("hiddenPatterns", patterns.join(QLatin1Char(';')));
}

void Backend::rememberSort(const QString &path, const QString &sort) {
    updateSettings(s_settingsFile, [&](QSettings &settings, QHash<QString, QString> &sorts, bool &) {
        // An order the folder would take anyway is left to its parent, so
        // changing the parent's later changes it too.
        if (sort == inherited(sorts, path))
            sorts.remove(path);
        else
            sorts.insert(path, sort);
        QStringList paths = sorts.keys();
        paths.sort();
        // Rewritten whole, so a shorter list leaves none of the old entries.
        settings.remove("sorts");
        settings.beginWriteArray("sorts", paths.size());
        for (int i = 0; i < paths.size(); ++i) {
            settings.setArrayIndex(i);
            settings.setValue("path", paths[i]);
            settings.setValue("sort", sorts.value(paths[i]));
        }
        settings.endArray();
    });
}

void Backend::chooseSort(const QString &sort) {
    if (!FolderModel::sortModes().contains(sort))
        return;
    m_folder.setSortMode(sort);
    if (!path().isEmpty())
        rememberSort(path(), sort);
    ++m_sortsRevision;
    emit sortsChanged();
}

void Backend::syncFoldersFirst(bool foldersFirst, Backend *skip) {
    for (Backend *b : liveBackends()) {
        const bool notifyPreview = b->previewing() && b->m_folder.foldersFirst() != foldersFirst;
        if (b != skip)
            b->m_folder.setFoldersFirst(foldersFirst);
        if (notifyPreview)
            b->m_preview.write(foldersFirst ? "folders-first 1\n" : "folders-first 0\n");
    }
}

void Backend::syncHiddenPatterns(const QStringList &patterns, Backend *skip) {
    for (Backend *b : liveBackends()) {
        const bool notifyPreview = b->previewing() && b->m_folder.hiddenPatterns() != patterns;
        if (b != skip)
            b->m_folder.setHiddenPatterns(patterns);
        if (notifyPreview)
            b->m_preview.write("hidden-patterns " + patterns.join(QLatin1Char(';')).toUtf8() + '\n');
    }
}

void Backend::setFoldersFirst(bool foldersFirst) {
    updateSettings(s_settingsFile, [&](QSettings &settings, QHash<QString, QString> &, bool &stored) {
        stored = foldersFirst;
        settings.setValue("foldersFirst", foldersFirst);
    });
    syncFoldersFirst(foldersFirst);
}

void Backend::navigate(const QString &path, bool selectFirst) {
    go(path, true, selectFirst ? Arrival::First : Arrival::Unselected);
}

bool Backend::go(const QString &path, bool record, Arrival arrival, const QString &selection) {
    const QString clean = FolderModel::isView(path) ? path : QDir::cleanPath(path);
    // The trash folder only exists once something has been trashed; the
    // spec lets anyone create it, so Trash always opens.
    if (clean == trashPath())
        QDir().mkpath(clean);
    // A view is there only while its plugin is.
    if (FolderModel::isPluginView(clean) && !(m_plugins && m_plugins->hasView(clean))) {
        setMessage(tr("%1 doesn't exist.").arg(clean));
        return false;
    }
    // A relative path (from a plugin) would be taken from wherever Folio
    // was started, which means nothing here.
    if (!FolderModel::isView(clean) && (QDir::isRelativePath(clean) || !QFileInfo(clean).isDir())) {
        setMessage(tr("%1 isn't a folder.").arg(clean));
        return false;
    }
    // Moving on clears any stale problem banner from the folder left behind.
    setMessage({});
    if (record) {
        if (m_index >= 0 && m_history.value(m_index) == clean)
            return true;
        m_history = m_history.mid(0, m_index + 1);
        m_history << clean;
        m_index = m_history.size() - 1;
        emit historyChanged();
    }
    m_pendingSelection = selection;
    m_arrival = arrival;
    const bool wasNavigating = m_navigating;
    if (!wasNavigating) {
        m_navigating = true;
        emit navigatingChanged();
    }
    const auto finishNavigation = qScopeGuard([this, wasNavigating] {
        if (!wasNavigating && m_navigating) {
            m_navigating = false;
            emit navigatingChanged();
        }
    });
    const bool ff = foldersFirstDefault();
    const QStringList hp = hiddenPatternsDefault();
    const bool previewChanged = previewing() && m_folder.foldersFirst() != ff;
    const bool previewHiddenChanged = previewing() && m_folder.hiddenPatterns() != hp;
    m_folder.setPath(clean, sortFor(clean), ff, hp);
    if (previewChanged)
        m_preview.write(ff ? "folders-first 1\n" : "folders-first 0\n");
    if (previewHiddenChanged)
        m_preview.write("hidden-patterns " + hp.join(QLatin1Char(';')).toUtf8() + '\n');
    syncFoldersFirst(ff, this);
    syncHiddenPatterns(hp, this);
    if (s_working == this)
        moveWorkingDirectory();
    emit pathChanged();
    emit placeChanged();
    return true;
}

void Backend::keepWorkingDirectory() {
    s_working = this;
    moveWorkingDirectory();
    // Pick up any foldersFirst or hiddenPatterns change written by another
    // Folio process (e.g. a file chooser) or edited in folio.conf.
    syncFoldersFirst(foldersFirstDefault());
    syncHiddenPatterns(hiddenPatternsDefault());
}

void Backend::prepareSettingsWrite() {
    const QString path = s_settingsFile.isEmpty() ? QSettings().fileName() : s_settingsFile;
    quoteHiddenPatternsLineInFile(path);
}

void Backend::moveWorkingDirectory() {
    const QString p = path();
    if (!FolderModel::isView(p) && !p.startsWith(gvfsRoot() + "/"))
        QDir::setCurrent(p);
}

void Backend::open(const QString &path) {
    if (path.startsWith("plugin:") && !FolderModel::isView(path)) {
        openItem(path);
        return;
    }
    const QFileInfo info(path);
    if (FolderModel::isView(path) || info.isDir()) {
        navigate(path);
        return;
    }
    if (const QString problem = FileOps::linkProblem(path); !problem.isEmpty()) {
        setMessage(problem);
        return;
    }
    if (m_choosing) {
        emit chosen(path);
        return;
    }
    // An archive is unpacked beside itself, as Extract does, rather than
    // opened in an archive app; not one in any drive's trash, which is
    // restored first.
    if (m_fileOps && m_fileOps->canExtract({path}) && !m_fileOps->inTrash(path)) {
        m_fileOps->extract({path});
        return;
    }
    // The desktop's default app for the type, or for the nearest type it
    // belongs to.
    if (const QString problem = FileOps::openInDefaultApp(path); !problem.isEmpty())
        setMessage(problem);
}

void Backend::goUp() {
    // Recents, plugins' views and the trash are places of their own:
    // nothing above them.
    if (FolderModel::isView(path()) || path() == trashPath())
        return;
    const QString parent = QFileInfo(path()).absolutePath();
    if (parent == path())
        return;
    // Arriving back in the parent keeps the folder we came from selected, so
    // going up and down again is one keystroke each way.
    go(parent, true, Arrival::LeftBehind, QFileInfo(path()).fileName());
}

// A folder in the history that's gone (deleted, or on a machine that went
// away) is said in the window, and the history stays on the folder shown.
void Backend::back() {
    if (!canBack())
        return;
    --m_index;
    if (!go(m_history.at(m_index), false, Arrival::LeftBehind, QFileInfo(path()).fileName()))
        ++m_index;
    else
        emit historyChanged();
}

void Backend::forward() {
    if (!canForward())
        return;
    ++m_index;
    if (!go(m_history.at(m_index), false))
        --m_index;
    else
        emit historyChanged();
}

QString Backend::driveName(const QString &root) const {
    if (!root.isEmpty() && m_places)
        for (const QVariant &device : m_places->devices())
            if (const QVariantMap drive = device.toMap(); drive.value("path").toString() == root)
                return drive.value("name").toString();
    return QFileInfo(root).fileName();
}

void Backend::setPlaces(Places *places) {
    m_places = places;
    // A drive renamed or newly listed renames the title and first crumb.
    connect(places, &Places::changed, this, &Backend::placeChanged);
}

void Backend::setPlugins(Plugins *plugins) {
    m_plugins = plugins;
    // A view's title and a mount's name come from the plugins.
    connect(plugins, &Plugins::changed, this, &Backend::placeChanged);
    connect(plugins, &Plugins::detailsChanged, this, [this] { showPluginRows(askPlugins()); });
}

void Backend::openItem(const QString &path) {
    const auto item = m_plugins ? m_plugins->item(path) : std::nullopt;
    if (!item || m_mounter.busy())
        return;
    // Remembered as it's asked for, not once it's open: a machine that
    // didn't open (asleep) is still the one to try again, and the sidebar
    // only shows it while its plugin lists it.
    m_plugins->remember(path);
    const QJsonObject open = item->open;
    if (open.contains("path")) {
        navigate(Plugins::expand(open.value("path").toString()));
    } else if (open.contains("mount")) {
        mount(open.value("mount").toString(), item->name, open.value("verified").toBool());
    } else if (open.contains("run")) {
        const int run = ++m_lastRun;
        QPointer<Backend> self(this);
        m_plugins->run(path, [self, run](const Plugins::Result &result) {
            if (self)
                self->finish(run, result);
        });
        // It never finishes before this returns, so its busy text is up first.
        m_runs.append({run, tr("Opening %1…").arg(item->name)});
        emit busyChanged();
    }
}

void Backend::mount(const QString &url, const QString &name, bool verified) {
    m_mountBare = QUrl(url).path().isEmpty() || QUrl(url).path() == "/";
    m_mountName = name;
    // Mounted already (by Folio or another app): straight there.
    const QString folder = Mounter::destinationFor(url);
    if (!folder.isEmpty() && QFileInfo::exists(folder)) {
        arrive(folder);
        return;
    }
    setBusy(tr("Connecting to %1…").arg(name));
    m_mounter.mount(url, verified);
}

void Backend::arrive(const QString &folder) {
    // A bare server lands in the matching home folder when the other
    // machine has one, which among one person's machines it usually does.
    const QString remoteHome = folder + QDir::homePath();
    const QFileInfo target(m_mountBare && QFileInfo(remoteHome).isDir() ? remoteHome : folder);
    // An address can name a file, which opens its folder with it selected.
    if (target.isDir() || (!target.exists() && !target.isSymLink()))
        navigate(target.filePath());
    else
        showItem(target.filePath());
}

QString Backend::serverAddress(const QString &text, QString *problem) {
    if (problem)
        problem->clear();
    const QString raw = text.trimmed();
    static const QStringList schemes{"sftp", "smb", "nfs", "ftp", "ftps", "dav", "davs"};
    // Tolerant, so a path typed with spaces in it is escaped rather than
    // refused; QUrl puts the scheme in lower case. A Windows UNC path has no
    // query or fragment, so its folder names are set decoded.
    QUrl url;
    if (raw.startsWith("\\\\")) {
        const QString unc = raw.mid(2).replace('\\', '/');
        url.setScheme("smb");
        url.setHost(unc.section('/', 0, 0));
        const QString rest = unc.section('/', 1);
        url.setPath(rest.isEmpty() ? "/" : "/" + rest, QUrl::DecodedMode);
    } else {
        url = QUrl(raw, QUrl::TolerantMode);
    }
    if (url.scheme() == "ssh")
        url.setScheme("sftp");
    else if (url.scheme() == "cifs")
        url.setScheme("smb");
    else if (url.scheme() == "webdav")
        url.setScheme("dav");
    else if (url.scheme() == "webdavs")
        url.setScheme("davs");
    if (!url.isValid() || !schemes.contains(url.scheme()) || url.host().isEmpty())
        return {};
    if (!url.password().isEmpty()) {
        if (problem)
            *problem = tr("Leave the password out of the address; enter it when asked to sign in.");
        return {};
    }
    // A Windows host on its own is fine (its shares are offered to pick
    // from), but an NFS server has no such list.
    if (url.scheme() == "nfs" && url.path().section('/', 0, 0, QString::SectionSkipEmpty).isEmpty()) {
        if (problem)
            *problem = tr("Add the exported folder, as in nfs://%1/export.").arg(url.host());
        return {};
    }
    if (url.path().isEmpty())
        url.setPath("/");
    return url.toString(QUrl::FullyEncoded);
}

void Backend::perform(const QString &plugin, const QString &action, const QStringList &paths, const QString &target) {
    if (!m_plugins)
        return;
    const int run = ++m_lastRun;
    QPointer<Backend> self(this);
    const QString busy = m_plugins->perform(plugin, action, paths, target, [self, run](const Plugins::Result &result) {
        if (self)
            self->finish(run, result);
    });
    // It never finishes before this returns, so its busy text is up first.
    if (!busy.isEmpty()) {
        m_runs.append({run, busy});
        emit busyChanged();
    }
}

void Backend::finish(int run, const Plugins::Result &result) {
    if (m_runs.removeIf([run](const auto &r) { return r.first == run; }) > 0)
        emit busyChanged();
    if (!result.copy.isEmpty())
        QGuiApplication::clipboard()->setText(result.copy);
    if (!result.notice.isEmpty())
        showNotice(result.notice);
    if (!result.path.isEmpty())
        navigate(Plugins::expand(result.path));
    // Set after navigate(), since navigating clears the error banner.
    if (!result.error.isEmpty())
        setMessage(result.error);
}

void Backend::showNotice(const QString &notice) {
    m_notice = notice;
    emit noticeChanged();
    m_noticeTimer.start();
}

void Backend::dismissMessage() {
    setMessage({});
}

void Backend::clearRecents() {
    QPointer<Backend> self(this);
    const QString failure = tr("Couldn't clear Recents.");
    FolderModel::clearRecentAsync(this, [self, failure](bool ok) {
        if (!self)
            return;
        if (!ok) {
            self->setMessage(failure);
            return;
        }
        if (self->message() == failure)
            self->setMessage({});
        if (self->path() == FolderModel::recentPath())
            self->m_folder.reload();
    });
}

QString Backend::takeSelection() {
    const QString name = m_pendingSelection;
    m_pendingSelection.clear();
    m_arrival = Arrival::First;
    return name;
}

// As ls writes them: read, write and run for the owner, the group and
// everyone, with the setuid, setgid and sticky bits in the run places.
static QString permissionsText(mode_t mode) {
    const auto run = [mode](mode_t x, mode_t special, char set, char setOnly) {
        return mode & special ? (mode & x ? set : setOnly) : (mode & x ? 'x' : '-');
    };
    const char text[] = {mode & S_IRUSR ? 'r' : '-', mode & S_IWUSR ? 'w' : '-', run(S_IXUSR, S_ISUID, 's', 'S'),
                         mode & S_IRGRP ? 'r' : '-', mode & S_IWGRP ? 'w' : '-', run(S_IXGRP, S_ISGID, 's', 'S'),
                         mode & S_IROTH ? 'r' : '-', mode & S_IWOTH ? 'w' : '-', run(S_IXOTH, S_ISVTX, 't', 'T'), 0};
    return QString::fromLatin1(text);
}

void Backend::setDescribing(bool describing) {
    if (describing == m_describingNow)
        return;
    m_describingNow = describing;
    emit describingChanged();
}

void Backend::describe(const QVariantMap &item, bool inTrash) {
    const QString path = item.value("path").toString();
    const QString kind = item.value("kind").toString();
    const QString mime = item.value("mime").toString();
    const QString extension = item.value("extension").toString();
    const QDateTime modified = item.value("modified").toDateTime();
    const qint64 size = item.value("size").toLongLong();
    const quint64 generation = ++*m_describing;
    const bool knownInvalidLink = FolderModel::isInvalidLinkKind(kind);
    const QString cacheKey = path.startsWith('/') && modified.isValid()
                                 ? path + '\n' + kind + '\n' + mime + '\n' + (inTrash ? QLatin1Char('1') : QLatin1Char('0'))
                                       + '\n' + QString::number(modified.toMSecsSinceEpoch()) + '\n' + QString::number(size)
                                 : QString();
    const QVariantMap *cached = !cacheKey.isEmpty() ? m_detailsCache.object(cacheKey) : nullptr;
    const bool hasCachedText = cached && cached->value("archiveListed").toBool()
                               && !cached->value("text").toString().isEmpty();
    const QString cachedText = hasCachedText ? cached->value("text").toString() : QString();
    // The same item again (its folder re-read) keeps what it shows until
    // the new reading is in, rather than flickering. A recently described
    // item shows its cached metadata immediately while refreshing quietly.
    QVariantMap details;
    if (const QString described = path + '\n' + kind + '\n' + mime; described != m_described) {
        m_described = described;
        m_pluginRows.clear();
        if (cached) {
            m_details = *cached;
            setDescribing(false);
        } else {
            m_details = details;
            setDescribing(path.startsWith('/'));
        }
        emit detailsChanged();
    } else if (!path.startsWith('/')) {
        setDescribing(false);
    }
    // Plugins say things about real files and folders, not trashed ones,
    // invalid links or a plugin's own items.
    m_pluginItem = path.startsWith('/') && !inTrash && !knownInvalidLink ? item : QVariantMap();
    showPluginRows(askPlugins());
    // Every real file and folder has a creation time to read; a plugin's
    // item has none.
    if (!path.startsWith('/'))
        return;

    // Reading the file waits on its disk, which for a slow mount would hold
    // up moving through files, so it happens off the UI thread.
    auto *watcher = new QFutureWatcher<QVariantMap>(this);
    connect(watcher, &QFutureWatcherBase::finished, this,
            [this, watcher, generation, details, path, mime, cacheKey, hasCachedText, cachedText]() mutable {
        watcher->deleteLater();
        if (generation != *m_describing)
            return; // The selection moved on while this was read.
        details.insert(watcher->result());
        const bool isArchive = Previewer::listsArchive(details.value("mime", mime).toString());
        if (isArchive && hasCachedText) {
            details.insert("text", cachedText);
            details.insert("archiveListed", true);
        }
        const bool changed = details != m_details;
        m_details = details;
        if (!cacheKey.isEmpty())
            m_detailsCache.insert(cacheKey, new QVariantMap(m_details));
        setDescribing(false);
        if (changed)
            emit detailsChanged();
        // An archive's names, by the type read from what it holds when its
        // name gave none. bsdtar can take seconds, so listings take a
        // thread of their own, and the rest of what's read never waits on one.
        if (!isArchive || hasCachedText)
            return;
        static QThreadPool *const listing = [] {
            auto *pool = new QThreadPool;
            pool->setMaxThreadCount(1);
            return pool;
        }();
        auto *names = new QFutureWatcher<QPair<QString, bool>>(this);
        connect(names, &QFutureWatcherBase::finished, this, [this, names, generation, cacheKey] {
            names->deleteLater();
            if (generation != *m_describing)
                return;
            const auto [text, ok] = names->result();
            m_details.insert("text", text);
            if (ok)
                m_details.insert("archiveListed", true);
            else
                m_details.remove("archiveListed");
            if (!cacheKey.isEmpty())
                m_detailsCache.insert(cacheKey, new QVariantMap(m_details));
            emit detailsChanged();
        });
        names->setFuture(QtConcurrent::run(listing, [path, latest = m_describing, generation] {
            const auto cancelled = [&] { return *latest != generation; };
            if (cancelled() || !QFileInfo(path).isFile())
                return qMakePair(QString(), false);
            bool ok = false;
            const QString text = Previewer::archiveNames(path, 500, &ok, cancelled);
            return qMakePair(text, ok);
        }));
    });
    // Stepping through files faster than they're read queues readings; the
    // ones overtaken before they start are skipped rather than left to tie
    // up the threads the next folder is listed on.
    // Every local item is read now (its permissions at least), so the
    // readings get a few threads of their own: moving across folders on a
    // mount that stopped answering leaves reads stuck, and in the shared
    // pool they'd keep any folder from being listed. Never torn down, so a
    // stuck one can't keep Folio from quitting either. A file its extension
    // could not name has its type read from what it holds.
    static QThreadPool *const reading = [] {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(4);
        return pool;
    }();
    watcher->setFuture(QtConcurrent::run(reading, [path, kind, mime, extension, knownInvalidLink, inTrash, latest = m_describing, generation] {
        QVariantMap read;
        if (*latest != generation)
            return read;
        read.insert("path", path);
        const QByteArray encoded = QFile::encodeName(path);
        struct statx stx{};
        bool haveStat = false;
        bool invalidLink = false;
        QString resolvedKind = kind;
        QString resolvedMime = mime;
        if (::statx(AT_FDCWD, encoded.constData(), 0, STATX_MODE | (inTrash ? 0u : STATX_BTIME), &stx) == 0) {
            haveStat = true;
            if (stx.stx_mask & STATX_MODE)
                read.insert("permissions", permissionsText(stx.stx_mode));
            if (knownInvalidLink) {
                const FolderModel::Entry fresh = FolderModel::entryFor(QFileInfo(path), QMimeDatabase());
                resolvedKind = fresh.kind;
                resolvedMime = fresh.mime;
                read.insert("kind", fresh.kind);
                read.insert("mime", fresh.mime);
            }
        } else {
            const int err = errno;
            if (::statx(AT_FDCWD, encoded.constData(), AT_SYMLINK_NOFOLLOW,
                        STATX_TYPE | (inTrash ? 0u : STATX_BTIME), &stx) == 0
                && S_ISLNK(stx.stx_mode)) {
                haveStat = true;
                invalidLink = true;
                read.insert("mime", QStringLiteral("inode/symlink"));
                read.insert("kind", FolderModel::linkKindForError(err));
                read.insert("linkTarget", QFileInfo(path).readSymLink());
            }
        }
        if (haveStat && !inTrash && (stx.stx_mask & STATX_BTIME))
            read.insert("created", QDateTime::fromMSecsSinceEpoch(stx.stx_btime.tv_sec * 1000LL
                                                                  + stx.stx_btime.tv_nsec / 1000000LL));
        if (inTrash) {
            read.insert("origin", FileOps::originalPath(path));
            read.insert("deleted", FileOps::deletedAt(path));
        }
        if (invalidLink)
            return read;
        // Whether opening this item unpacks it (matching Backend::open()):
        // a regular file whose name is an extractable archive and not in any trash.
        if (haveStat && S_ISREG(stx.stx_mode) && !inTrash
            && FileOps::isExtractableName(path) && !FileOps::inTrash(path)) {
            read.insert("extractable", true);
        }
        // The type read is this file's alone: the pane believes it only for the path it was read from.
        const bool isDir = resolvedKind == "folder" || (haveStat && S_ISDIR(stx.stx_mode));
        if (!isDir && (resolvedMime.isEmpty() || resolvedMime == "application/octet-stream")) {
            const QString sniffed = FolderModel::typeByContent(path, QStringLiteral("application/octet-stream"));
            if (sniffed != "application/octet-stream") {
                resolvedMime = sniffed;
                const QString ext = !extension.isEmpty() ? extension : QFileInfo(path).suffix();
                resolvedKind = FolderModel::refinedKind(resolvedKind, resolvedMime, ext);
                read.insert("mime", resolvedMime);
                read.insert("kind", resolvedKind);
            }
        }
        if (resolvedKind == "image") {
            QImageReader reader(path);
            reader.setAutoTransform(true);
            // A decoder that throws (LibRaw, #164) leaves the size unknown,
            // rather than throwing again where the result is read, on the
            // window's thread.
            QSize size;
            try {
                size = reader.size();
            } catch (...) {
            }
            // Numbers, not text: the pane writes them in the language's
            // digits, and again when the language changes.
            if (size.isValid()) {
                read.insert("width", size.width());
                read.insert("height", size.height());
            }
        } else if (Previewer::readsAsText(resolvedKind, resolvedMime)) {
            // Enough of the top of the file to recognize it, never the whole
            // thing: a log can be gigabytes.
            read.insert("text", Previewer::readText(path, 6000).section('\n', 0, 40));
        }
        return read;
    }));
}

QVariantMap Backend::details() const {
    QVariantMap details = m_details;
    if (!m_pluginRows.isEmpty())
        details.insert("plugins", m_pluginRows);
    return details;
}

void Backend::showPluginRows(bool keep) {
    const QVariantList rows = m_plugins && !m_pluginItem.isEmpty()
                                  ? m_plugins->details(m_pluginItem.value("path").toString(),
                                                       m_pluginItem.value("modified").toDateTime())
                                  : QVariantList();
    if (rows == m_pluginRows || (keep && rows.isEmpty()))
        return;
    m_pluginRows = rows;
    emit detailsChanged();
}

bool Backend::askPlugins() {
    if (!m_plugins || m_pluginItem.isEmpty())
        return false;
    // Answers for an item the selection has since moved on from are
    // dropped, and its commands not yet started aren't run.
    const quint64 generation = *m_describing;
    QPointer<Backend> self(this);
    return m_plugins->describe(
        m_pluginItem.value("path").toString(), m_pluginItem.value("mime").toString(),
        m_pluginItem.value("modified").toDateTime(), [latest = m_describing, generation] { return *latest == generation; },
        [self, generation] {
            if (self && *self->m_describing == generation)
                self->showPluginRows(false);
        });
}

Backend::~Backend() {
    liveBackends().removeOne(this);
    // Cancel any queued details reads, archive listings, or plugin details
    // commands before they start work for a window that is going away.
    ++*m_describing;
    if (s_working == this)
        s_working = nullptr;
    // The preview follows this window; it closes with it.
    if (previewing()) {
        m_preview.terminate();
        m_preview.waitForFinished(1000);
    }
}

QString Backend::trashPath() const {
    return QDir::cleanPath(FileOps::homeTrash() + "/files");
}

QString Backend::typedPath() const {
    const QString p = path();
    if (p == m_home)
        return "~/";
    if (p.startsWith(m_home + "/"))
        return "~" + p.mid(m_home.size()) + "/";
    return FolderModel::isView(p) || p == "/" ? p : p + "/";
}

QString Backend::expandTyped(const QString &text, const QString &home, const QString &current) {
    QString t = text.trimmed();
    if (t.startsWith("file://"))
        t = QUrl(t).toLocalFile();
    if (t == "~")
        return home;
    if (t.startsWith("~/"))
        return home + t.mid(1);
    // A relative path is taken from the folder being shown, or from home in
    // Recents, which isn't a folder.
    if (!t.startsWith('/'))
        return QDir(QFileInfo(current).isDir() ? current : home).filePath(t);
    return t;
}

bool Backend::goTyped(const QString &text) {
    // A server is mounted through GVfs, which also says where on the mount
    // the address's path is (a WebDAV address's path can be part of the
    // mount itself), and connecting goes there.
    QString problem;
    if (const QString address = serverAddress(text, &problem); !address.isEmpty()) {
        if (!m_mounter.busy())
            mount(address, QUrl(address).host(), false);
        return true;
    }
    if (!problem.isEmpty()) {
        setMessage(problem);
        return false;
    }
    // A view is typed as the path bar shows it, by its own name.
    if (const QString view = text.trimmed(); FolderModel::isView(view))
        return go(view, true);
    const QString target = QDir::cleanPath(expandTyped(text, m_home, path()));
    const QFileInfo info(target);
    if (info.isDir()) {
        navigate(target);
        return true;
    }
    if (info.exists() || info.isSymLink()) {
        showItem(target);
        return true;
    }
    setMessage(tr("%1 doesn't exist.").arg(text.trimmed()));
    return false;
}

QString Backend::complete(const QString &text, const QString &home, const QString &current,
                          bool showHidden, const QStringList &hiddenPatterns) {
    // Completes the last part to the folder names it starts, as far as
    // they agree, keeping how the user typed the front (~, relative).
    const int slash = text.lastIndexOf('/');
    const QString head = slash >= 0 ? text.left(slash + 1) : QString();
    const QString part = text.mid(slash + 1);
    const QString folder = expandTyped(head.isEmpty() ? "." : head, home, current);
    QStringList matches;
    const auto names = QDir(folder).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden, QDir::Name);
    for (const QString &name : names)
        if (name.startsWith(part)
            && (part.startsWith('.')
                || (!name.startsWith('.') && (showHidden || !FolderModel::isHiddenName(name, hiddenPatterns)))))
            matches << name;
    if (matches.isEmpty())
        return text;
    if (matches.size() == 1)
        return head + matches.first() + "/";
    QString common = matches.first();
    for (const QString &m : matches)
        while (!m.startsWith(common))
            common.chop(1);
    return head + common;
}

QString Backend::completePath(const QString &text) const {
    return complete(text, m_home, path(), m_folder.showHidden(), m_folder.hiddenPatterns());
}

void Backend::newWindow() {
    if (m_choosing)
        return;
    emit newWindowRequested(FolderModel::isView(path()) ? m_home : path());
}

void Backend::togglePreview(const QString &path) {
    if (previewing()) {
        m_closingPreview = true;
        m_preview.terminate();
        return;
    }
    if (path.isEmpty())
        return;
    QStringList args{"preview", "--follow", "--sort", m_folder.sortMode()};
    if (m_folder.foldersFirst())
        args << "--folders-first";
    if (m_folder.showHidden())
        args << "--hidden";
    args << "--" << path;
    m_previewed = path;
    m_preview.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    m_closingPreview = false;
    m_preview.start(QCoreApplication::applicationFilePath(), args);
}

void Backend::followSelection(const QString &path) {
    if (!previewing() || path.isEmpty() || path == m_previewed)
        return;
    m_previewed = path;
    m_preview.write(path.toUtf8() + '\n');
}

void Backend::showFolder(const QString &path) {
    if (go(path, true)) {
        m_pendingSelection.clear();
        m_arrival = Arrival::First;
    }
    emit activateRequested();
}

void Backend::showItem(const QString &path) {
    const QFileInfo info(path);
    const QString name = info.fileName();
    const QString parent = info.absolutePath();
    const bool reveal = !m_folder.showHidden()
                        && (FolderModel::isHiddenName(name, hiddenPatternsDefault())
                            || FolderModel::isHiddenName(name, m_folder.hiddenPatterns()));
    if (parent == this->path()) {
        setMessage({});
        if (reveal) {
            m_pendingSelection = name;
            m_arrival = Arrival::Picked;
            m_folder.setShowHidden(true);
        } else if (!m_folder.loading() && m_folder.indexOf(name) >= 0) {
            m_pendingSelection.clear();
            m_arrival = Arrival::First;
            emit selectRequested(name);
        } else {
            m_pendingSelection = name;
            m_arrival = Arrival::Picked;
            if (!m_folder.loading())
                m_folder.reload();
        }
    } else {
        if (reveal)
            m_folder.setShowHidden(true);
        go(parent, true, Arrival::Picked, name);
    }
    emit activateRequested();
}

void Backend::setMessage(const QString &message) {
    if (message == m_message)
        return;
    m_message = message;
    emit messageChanged();
}

void Backend::setBusy(const QString &busy) {
    if (busy == m_busy)
        return;
    m_busy = busy;
    emit busyChanged();
}

void Backend::previewSaid(const QString &shown) {
    if (shown.startsWith("step ")) {
        // The view moves and sends its new item right away (or nothing, at
        // the first or last row); "stepped" after it lets the preview take
        // the arrows that came meanwhile.
        emit stepRequested(shown.mid(5).toInt() < 0 ? -1 : 1);
        if (previewing())
            m_preview.write("stepped\n");
        return;
    }
    m_previewed = shown;
    // Any file in the folder shown or below it: one in a folder opened in
    // place (the list's tree) is a row too, and the cursor goes to it, so
    // ↑ and ↓ step from there.
    const QString here = path().endsWith('/') ? path() : path() + '/';
    if (shown.startsWith(here))
        emit selectPathRequested(shown);
}
