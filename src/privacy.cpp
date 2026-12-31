#include "privacy.h"
#include "foldermodel.h"
#include "notifications.h"
#include "pathwatch.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoopLocker>
#include <QFile>
#include <QFileSystemWatcher>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QLockFile>
#include <QPromise>
#include <QQmlEngine>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QThread>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#undef signals
#include <gio/gio.h>
#define G_SETTINGS_ENABLE_BACKEND
#include <gio/gsettingsbackend.h>
#undef G_SETTINGS_ENABLE_BACKEND
#define signals Q_SIGNALS

namespace {
constexpr auto desktopSchema = "org.gnome.desktop.privacy";
constexpr auto desktopPath = "/org/gnome/desktop/privacy/";
constexpr auto desktopKey = "remember-recent-files";
constexpr qint64 optionsSizeLimit = 8192;
constexpr int optionsCheckInterval = 2000;
constexpr int optionsReadTimeout = 1000;
constexpr int optionsRetryInitial = 1000, optionsRetryMaximum = 30000;
constexpr quint64 readAccess = 1, writeAccess = 2, accessMask = readAccess | writeAccess;

constexpr struct {
    const char *key;
    bool Privacy::PluginPolicy::*member;
} pluginPreferences[] = {
    {"loadPlugins", &Privacy::PluginPolicy::load},
    {"dropboxPlugin", &Privacy::PluginPolicy::dropbox},
    {"localSendPlugin", &Privacy::PluginPolicy::localSend},
    {"tailscalePlugin", &Privacy::PluginPolicy::tailscale},
    {"transcodePlugin", &Privacy::PluginPolicy::transcode},
    {"customPlugins", &Privacy::PluginPolicy::custom},
    {"pollPlugins", &Privacy::PluginPolicy::polls},
    {"pluginFileDetails", &Privacy::PluginPolicy::fileDetails},
};

// A changed revision invalidates work that was queued or decoding. Once
// denied, an exclusive try-lock confirms that no operation admitted under
// the previous revision can still be opening or publishing a file. The
// UI never waits on that lock: XDG directories can live on a slow mount.
struct DiskGate {
    // Two low bits describe access. Zero is reserved by previews for
    // requests that don't use a disk cache.
    std::atomic<quint64> revision{accessMask + 1};
    std::shared_mutex active[2];
    quint64 draining = 0; // UI thread only

    bool request(quint64 allow) {
        const quint64 before = revision.load(), wasAllowed = before & accessMask;
        if (wasAllowed == allow)
            return false;
        revision.store(((before & ~accessMask) + accessMask + 1) | allow);
        draining = (draining | wasAllowed) & ~allow;
        return true;
    }
    bool permits(quint64 expected, quint64 access) const {
        return (expected & access) && expected == revision.load();
    }
    bool use(quint64 expected, quint64 access, const std::function<bool()> &io) {
        if (!permits(expected, access))
            return false;
        const std::shared_lock lock(active[access == readAccess ? 0 : 1]);
        return permits(expected, access) && io();
    }
    bool finishing() {
        for (int i = 0; i < 2; ++i) {
            const quint64 access = quint64(1) << i;
            if (draining & access) {
                const std::unique_lock lock(active[i], std::try_to_lock);
                if (lock.owns_lock())
                    draining &= ~access;
            }
        }
        return draining != 0;
    }
};
// Listing workers can outlive the UI at shutdown, e.g. a stalled mount.
DiskGate &recentsGate() {
    static auto *const gate = new DiskGate;
    return *gate;
}

DiskGate &recentRecordingGate() {
    static auto *const gate = new DiskGate;
    return *gate;
}

DiskGate &thumbnailGate() {
    static auto *const gate = new DiskGate;
    return *gate;
}

bool missingEntry(const QString &entry) {
    struct stat info{};
    return ::lstat(QFile::encodeName(entry).constData(), &info) != 0 && errno == ENOENT;
}

struct DirectoryAnchor {
    dev_t device;
    ino_t inode;
    QString path;
    QString missingSuffix;
};

QString directoryOf(const QString &path) {
    const auto slash = path.lastIndexOf('/');
    return slash > 0 ? path.left(slash) : QStringLiteral("/");
}

// Follow individual components, not just the named and canonical paths.
// A link chain can traverse a directory without ending up inside it.
// Keep each visited directory identity and path for the overlap check and
// watcher. A suffix is comparable only after the walk reaches a missing
// entry, not while it can still traverse a link or leave a mount.
QList<DirectoryAnchor> directoryAnchors(const QString &path) {
    struct stat root{};
    if (!path.startsWith('/') || ::stat("/", &root) != 0)
        return {};
    const auto components = [](const QString &entry) {
        auto parts = entry.split('/', Qt::SkipEmptyParts);
        parts.removeAll("."); // Also normalize the part below a missing directory.
        return parts;
    };
    struct LinkTarget {
        dev_t device;
        ino_t inode;
        qsizetype suffixLength;
    };
    QString dir = "/";
    QStringList pending = components(path);
    struct stat current = root;
    QList<DirectoryAnchor> anchors;
    QList<LinkTarget> targets;
    int links = 0;
    for (;;) {
        while (!targets.isEmpty() && pending.size() == targets.last().suffixLength) {
            const auto expected = targets.takeLast();
            if (current.st_dev != expected.device || current.st_ino != expected.inode)
                return {};
        }
        anchors.append({current.st_dev, current.st_ino, dir, {}});
        if (pending.isEmpty())
            return anchors;
        const QString part = pending.takeFirst();
        if (part == "..") {
            dir = directoryOf(dir);
            if (::stat(QFile::encodeName(dir).constData(), &current) != 0 || !S_ISDIR(current.st_mode))
                return {};
            continue;
        }
        const QString next = dir == "/" ? dir + part : dir + '/' + part;
        const QByteArray name = QFile::encodeName(next);
        struct stat info{};
        if (::lstat(name.constData(), &info) != 0) {
            if (errno != ENOENT || !targets.isEmpty() || pending.contains(".."))
                return {};
            pending.prepend(part);
            anchors.last().missingSuffix = '/' + pending.join('/');
            return anchors;
        }
        if (S_ISDIR(info.st_mode)) {
            dir = next;
            current = info;
            continue;
        }
        // A dangling link is not absence. Bound link expansion as Linux
        // does and refuse non-directory or unreadable targets.
        if (!S_ISLNK(info.st_mode) || ++links > 40 || ::stat(name.constData(), &info) != 0 || !S_ISDIR(info.st_mode))
            return {};
        QByteArray target(PATH_MAX, Qt::Uninitialized);
        const auto count = ::readlink(name.constData(), target.data(), target.size());
        if (count <= 0 || count >= target.size())
            return {};
        target.resize(count);
        const QString link = QFile::decodeName(target);
        if (QFile::encodeName(link) != target)
            return {};
        // The expanded target must reach the same directory as the kernel
        // lookup before we can treat the rest as a potentially missing suffix.
        targets.append({info.st_dev, info.st_ino, pending.size()});
        pending = components(link) + pending;
        if (link.startsWith('/')) {
            dir = "/";
            current = root;
        }
    }
}

// Keep a marker outside the preferences directory. A process starting while
// that directory is missing must be able to tell an established profile from
// a new one, even if Qt has recreated an empty Folio directory in the meantime.
QString profileMarker(const QString &path) {
    const QString state = qEnvironmentVariable("XDG_STATE_HOME");
    const QString root = state.startsWith('/') ? state : QDir::homePath() + "/.local/state";
    const auto id = QCryptographicHash::hash(QDir::cleanPath(path).toUtf8(), QCryptographicHash::Sha256).toHex();
    // Config and state can share the same XDG root. Do not put the marker
    // under the folio directory that holds the preferences in that case.
    return root + "/folio-privacy-profiles/" + QString::fromLatin1(id);
}

struct ProfileStores {
    QList<DirectoryAnchor> preferences, marker;
};

ProfileStores profileStores(const QString &options, const QString &marker) {
    return {directoryAnchors(directoryOf(options)), directoryAnchors(directoryOf(marker))};
}

void watchProfileStores(QFileSystemWatcher &watcher, const QString &path, const QString &marker, const ProfileStores &stores) {
    // Do not watch a rejected leaf's target. The named parent is enough to
    // notice replacement; directory links still use their full route.
    const auto watchPath = [](const QString &entry) {
        struct stat info{};
        return ::lstat(QFile::encodeName(entry).constData(), &info) == 0 && !S_ISREG(info.st_mode)
                   ? directoryOf(entry) : entry;
    };
    QStringList paths{watchPath(path), watchPath(marker)};
    for (const auto *walk : {&stores.preferences, &stores.marker})
        for (const auto &anchor : *walk)
            if (anchor.path != "/")
                paths << anchor.path;
    armPathWatch(watcher, paths, true);
}

bool separateProfileStores(const ProfileStores &stores) {
    if (stores.preferences.isEmpty() || stores.marker.isEmpty())
        return false;
    const auto &preferences = stores.preferences.constLast();
    const auto sameDirectory = [&](const DirectoryAnchor &state) {
        return preferences.device == state.device && preferences.inode == state.inode;
    };
    if (preferences.missingSuffix.isEmpty()) {
        // Include intermediate directories: a link may traverse Folio and
        // then end outside it. Comparing input suffixes would also reject
        // separate mount views before resolving their relative links.
        return std::none_of(stores.marker.cbegin(), stores.marker.cend(), sameDirectory);
    }
    // Both missing tails below a shared ancestor describe ordinary future
    // directory entries. Any relative symlinks have already been walked.
    const auto &state = stores.marker.constLast();
    return !sameDirectory(state) || (state.missingSuffix != preferences.missingSuffix
                                    && !state.missingSuffix.startsWith(preferences.missingSuffix + '/'));
}

bool recordProfile(const QString &options, const QString &path) {
    if (!separateProfileStores(profileStores(options, path)))
        return false;
    const QByteArray name = QFile::encodeName(path);
    struct stat info{};
    const auto validMarker = [&] { return S_ISREG(info.st_mode) && info.st_uid == geteuid() && info.st_size == 0; };
    if (::lstat(name.constData(), &info) == 0)
        return validMarker();
    if (errno != ENOENT || !QDir().mkpath(directoryOf(path)))
        return false;
    const int fd = ::open(name.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0)
        return ::close(fd) == 0;
    return errno == EEXIST && ::lstat(name.constData(), &info) == 0 && validMarker();
}

bool canInitializeProfile(const QString &options, const QString &marker, ProfileStores &stores, QStringList &probedStores) {
    const auto writable = [](const DirectoryAnchor &anchor) {
        return ::faccessat(AT_FDCWD, QFile::encodeName(anchor.path).constData(), W_OK | X_OK, AT_EACCESS) == 0;
    };
    const bool needPreferences = !stores.preferences.constLast().missingSuffix.isEmpty();
    const bool needMarker = !stores.marker.constLast().missingSuffix.isEmpty();
    if (needPreferences || needMarker) {
        // Permission on a parent doesn't establish permission inside a new
        // directory (for example when the child inherits a default ACL).
        // Only prepare empty directories here, never preferences or a marker.
        if (!writable(stores.preferences.constLast()) || !writable(stores.marker.constLast())
            || (needPreferences && !QDir().mkpath(directoryOf(options)))
            || (needMarker && !QDir().mkpath(directoryOf(marker))))
            return false;
        stores = profileStores(options, marker);
        if (!separateProfileStores(stores))
            return false;
    }
    QStringList currentStores;
    for (const auto *walk : {&stores.preferences, &stores.marker}) {
        const auto &anchor = walk->constLast();
        // Revalidate effective access on every read. A successful write
        // probe is not authority after permissions or the location change.
        if (!anchor.missingSuffix.isEmpty() || !writable(anchor))
            return false;
        currentStores << QString::number(qulonglong(anchor.device)) << QString::number(qulonglong(anchor.inode)) << anchor.path;
    }
    if (probedStores != currentStores) {
        // Probe both actual stores once per reachable pair, rather than
        // writing temporary files every time we recheck the profile.
        for (const auto *walk : {&stores.preferences, &stores.marker}) {
            QTemporaryFile probe(QDir(walk->constLast().path).filePath(".folio-privacy-test-XXXXXX"));
            if (!probe.open())
                return false;
        }
        probedStores = currentStores;
    }
    return true;
}

QString optionsPath() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/folio/privacy.json";
}

std::optional<QJsonObject> readOptionsFile(int fd) {
    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return {};
    }
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode))
        return {};
    const QByteArray bytes = file.read(optionsSizeLimit + 1);
    if (file.error() != QFileDevice::NoError || bytes.size() > optionsSizeLimit)
        return {};
    const QJsonDocument doc = QJsonDocument::fromJson(bytes);
    if (!doc.isObject())
        return {};
    const QJsonObject values = doc.object();
    for (const auto *key : {"showRecents", "recordRecents", "cacheThumbnails", "reuseThumbnails", "saveThumbnails",
                            "rememberActivity", "rememberFolderSorts", "rememberPluginItems"})
        if (values.contains(key) && !values.value(key).isBool())
            return {};
    for (const auto &option : pluginPreferences)
        if (values.contains(option.key) && !values.value(option.key).isBool())
            return {};
    return values;
}

Privacy::RecentRecording recordingPreference(const std::optional<QJsonObject> &options) {
    using Recording = Privacy::RecentRecording;
    if (!options || !options->value("recordRecents").toBool(true))
        return Recording::Disabled;
    return options->contains("recordRecents") ? Recording::FolioOnly : Recording::ImportDesktop;
}

// Only a profile with no settings and no evidence of prior settings gets
// defaults. In a known profile, an absent leaf could be an offline location.
std::optional<QJsonObject> savedOptions(const QString &path, const QString &profile, ProfileStores &stores,
                                        bool &seenOptions, QStringList &probedStores) {
    const QByteArray name = QFile::encodeName(path);
    // Directory symlinks are handled by profileStores; a file symlink would
    // put the actual preferences outside the verified directory boundary.
    const int fd = ::open(name.constData(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) {
        const int openError = errno;
        struct stat info{};
        if (::lstat(name.constData(), &info) == 0)
            seenOptions = true;
        if (openError != ENOENT || seenOptions || !missingEntry(path) || !missingEntry(profile)
            || !separateProfileStores(stores)) {
            probedStores.clear();
            return {};
        }
        // A peer may have enrolled the profile while we checked the stores.
        if (canInitializeProfile(path, profile, stores, probedStores) && missingEntry(path) && missingEntry(profile))
            return QJsonObject{};
        probedStores.clear();
        return {};
    }
    probedStores.clear();
    seenOptions = true;
    return readOptionsFile(fd);
}

GSettings *desktopPrivacy(GSettingsSchemaSource *source, const char *requiredPath = nullptr) {
    auto *schema = source ? g_settings_schema_source_lookup(source, desktopSchema, TRUE) : nullptr;
    if (!schema)
        return nullptr;
    GSettings *settings = nullptr;
    const auto *path = g_settings_schema_get_path(schema);
    if (path && (!requiredPath || g_str_equal(path, requiredPath)) && g_settings_schema_has_key(schema, desktopKey)) {
        auto *key = g_settings_schema_get_key(schema, desktopKey);
        if (g_variant_type_equal(g_settings_schema_key_get_value_type(key), G_VARIANT_TYPE_BOOLEAN))
            settings = g_settings_new_full(schema, nullptr, nullptr);
        g_settings_schema_key_unref(key);
    }
    g_settings_schema_unref(schema);
    return settings;
}

// The destructive action must use the system schema as well as the default
// dconf profile. The ordinary GSettings search path can shadow a schema ID
// with a different key path or even a different default value.
GSettings *sharedDesktopPrivacy() {
    if (qEnvironmentVariableIsSet("DCONF_PROFILE") || qEnvironmentVariableIsSet("GSETTINGS_SCHEMA_DIR"))
        return nullptr;
    auto *backend = g_settings_backend_get_default();
    auto *point = g_io_extension_point_lookup(G_SETTINGS_BACKEND_EXTENSION_POINT_NAME);
    auto *dconf = point ? g_io_extension_point_get_extension_by_name(point, "dconf") : nullptr;
    const bool shared = backend && dconf && G_OBJECT_TYPE(backend) == g_io_extension_get_type(dconf);
    g_clear_object(&backend);
    constexpr auto schemaDir = FOLIO_SYSTEM_SCHEMA_DIR;
    if (!shared || !*schemaDir)
        return nullptr;
    auto *source = g_settings_schema_source_new_from_directory(schemaDir, nullptr, FALSE, nullptr);
    if (!source)
        return nullptr;
    auto *settings = desktopPrivacy(source, desktopPath);
    g_settings_schema_source_unref(source);
    return settings;
}

// Hold the data directory, never open or copy the history itself. Refuse a
// link, nonregular file or observed replacement rather than deleting it.
class RecentIndex {
public:
    explicit RecentIndex(const QString &path)
        : m_dirPath(QFile::encodeName(QFileInfo(path).absolutePath())),
          m_name(QFile::encodeName(QFileInfo(path).fileName())),
          m_dir(::open(m_dirPath.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) {
        // A missing directory can't tell us that the index is absent. Only
        // count a missing entry in an opened, verified data directory.
        if (m_dir < 0)
            return;
        if (::fstat(m_dir, &m_parent) != 0 || m_parent.st_uid != geteuid() || (m_parent.st_mode & 0022))
            return;
        if (statEntry(m_original) != 0) {
            m_safe = errno == ENOENT;
            return;
        }
        m_found = true;
        m_safe = S_ISREG(m_original.st_mode) && m_original.st_uid == geteuid() && m_original.st_nlink == 1;
    }
    ~RecentIndex() { if (m_dir >= 0) ::close(m_dir); }
    RecentIndex(const RecentIndex &) = delete;
    RecentIndex &operator=(const RecentIndex &) = delete;
    bool safe() const { return m_safe; }

    bool clear() const {
        if (!m_safe)
            return false;
        struct stat now{};
        if (::lstat(m_dirPath.constData(), &now) != 0 || now.st_dev != m_parent.st_dev
            || now.st_ino != m_parent.st_ino || now.st_mode != m_parent.st_mode || now.st_uid != m_parent.st_uid)
            return false;
        if (statEntry(now) != 0)
            return errno == ENOENT;
        if (!m_found || now.st_dev != m_original.st_dev || now.st_ino != m_original.st_ino
            || now.st_mode != m_original.st_mode || now.st_uid != m_original.st_uid || now.st_nlink != 1
            || now.st_ctim.tv_sec != m_original.st_ctim.tv_sec || now.st_ctim.tv_nsec != m_original.st_ctim.tv_nsec)
            return false;
        // unlinkat never follows the leaf, including a replacement symlink.
        if (::unlinkat(m_dir, m_name.constData(), 0) != 0 && errno != ENOENT)
            return false;
        return statEntry(now) != 0 && errno == ENOENT;
    }

private:
    int statEntry(struct stat &entry) const { return ::fstatat(m_dir, m_name.constData(), &entry, AT_SYMLINK_NOFOLLOW); }
    const QByteArray m_dirPath, m_name;
    const int m_dir;
    struct stat m_parent{}, m_original{};
    bool m_found = false, m_safe = false;
};

enum class ClearResult { Cleared, RecordingOn, FolioRetained, SharedRetained, BothRetained };
} // namespace

struct Privacy::OptionsRead {
    std::optional<QJsonObject> options;
    ProfileStores stores;
    bool seenOptions;
    QStringList probedStores;

    static OptionsRead fromDisk(const QString &path, const QString &marker, bool seenOptions, QStringList probedStores) {
        auto stores = profileStores(path, marker);
        auto options = savedOptions(path, marker, stores, seenOptions, probedStores);
        // Reading existing preferences is not enough to admit optional work.
        // Until the independent marker exists, stay private and keep trying.
        if (seenOptions && !recordProfile(path, marker))
            options.reset();
        return {std::move(options), std::move(stores), seenOptions, std::move(probedStores)};
    }
};

Privacy &Privacy::instance() {
    static auto *const privacy = new Privacy(QCoreApplication::instance());
    return *privacy;
}

void Privacy::registerQmlType() {
    qmlRegisterSingletonType<Privacy>("Folio", 1, 0, "Privacy", [](QQmlEngine *, QJSEngine *) -> QObject * {
        auto *privacy = &instance();
        QQmlEngine::setObjectOwnership(privacy, QQmlEngine::CppOwnership);
        return privacy;
    });
}

Privacy::Privacy(QObject *parent)
    : QObject(parent),
      m_path(optionsPath()),
      m_profileMarker(profileMarker(m_path)),
      m_watcher(new QFileSystemWatcher),
      m_desktop(sharedDesktopPrivacy()) {
    // Only the confirmed clear-and-stop action writes the optional desktop
    // setting. The ordinary Recents switch stays local to Folio.
    m_sharedDesktopSettings = m_desktop != nullptr;
    if (!m_desktop)
        m_desktop = desktopPrivacy(g_settings_schema_source_get_default());
    if (m_desktop) {
        g_signal_connect(m_desktop, "changed::remember-recent-files",
                         G_CALLBACK(+[](GSettings *, const gchar *, gpointer data) {
                             static_cast<Privacy *>(data)->readDesktopPolicy();
                         }), this);
        g_signal_connect(m_desktop, "writable-changed::remember-recent-files",
                         G_CALLBACK(+[](GSettings *, const gchar *, gpointer data) {
                             emit static_cast<Privacy *>(data)->changed();
                         }), this);
        m_desktopAllowsRecents = g_settings_get_boolean(m_desktop, desktopKey);
    }
    // Registering a watch also touches the filesystem. Keep the watcher and
    // automatic reads on the same worker; only publish policy on the UI thread.
    auto *thread = new QThread;
    connect(thread, &QThread::finished, m_watcher, &QObject::deleteLater);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    m_watcher->moveToThread(thread);
    const auto reload = [this] { refreshOptions(); };
    connect(m_watcher, &QFileSystemWatcher::fileChanged, this, reload);
    connect(m_watcher, &QFileSystemWatcher::directoryChanged, this, reload);
    thread->start();
    // Inode watches need not report loss or return of a mount view. Keep
    // checking even when all watches are armed; back off while unavailable.
    m_optionsRetry.setSingleShot(true);
    m_optionsRetry.setInterval(optionsRetryInitial);
    connect(&m_optionsRetry, &QTimer::timeout, this, [this] { refreshOptions(true); });
    // The watcher thread itself may be stuck in a filesystem call. Revoke
    // access here without waiting for it or queuing more work behind it.
    m_optionsDeadline.setSingleShot(true);
    m_optionsDeadline.setInterval(optionsReadTimeout);
    connect(&m_optionsDeadline, &QTimer::timeout, this, [this] {
        ++m_optionsGeneration;
        m_optionsAvailable = false;
        publishOptions({}, false);
    });
    m_ioRetry.setInterval(100);
    connect(&m_ioRetry, &QTimer::timeout, this, [this] {
        if (checkFinishing())
            emit changed();
    });
    readOptions();
    m_pluginsAtLaunch = m_plugins;
}

Privacy::~Privacy() {
    // Don't join a worker that may still be waiting on a mounted filesystem.
    m_watcher->thread()->quit();
    g_clear_object(&m_desktop);
}

void Privacy::setShowRecents(bool show, QWindow *owner) {
    setOption("showRecents", show, owner);
}

void Privacy::setRecordRecents(bool record, QWindow *owner) {
    if (!m_clearingRecents)
        setOption("recordRecents", record, owner);
}

bool Privacy::canClearRecents() const {
    return !m_clearingRecents && m_sharedDesktopSettings
           && (!g_settings_get_boolean(m_desktop, desktopKey) || g_settings_is_writable(m_desktop, desktopKey));
}

void Privacy::reportRecentsResult(const QPointer<QWindow> &initiator, const QString &message, bool error) {
    // Another chooser must not receive a banner that would change what its
    // Escape key does. Send a desktop notification if the owner isn't active.
    emit recentsFinished(message, error, initiator && initiator->isVisible() ? initiator.data() : nullptr);
    if (!initiator || !initiator->isVisible() || !initiator->isActive())
        Notifications::instance()->send({tr("Privacy"), message, error}, nullptr, {}, Notifications::Delivery::Always);
}

void Privacy::clearRecentsAndStopRecording(QWindow *initiator) {
    const QPointer<QWindow> window(initiator);
    if (!canClearRecents()) {
        reportRecentsResult(window, m_clearingRecents ? tr("Recent-file history is already being cleared.")
                                                     : tr("History not cleared. Desktop recording is unavailable or locked."), true);
        return;
    }
    const auto index = std::make_shared<RecentIndex>(FolderModel::desktopRecentFile());
    if (!index->safe()) {
        reportRecentsResult(window, tr("Couldn't safely clear the shared recent-file history. No settings changed."), true);
        return;
    }
    m_clearingRecents = true;
    if (!saveOptions({{"showRecents", false}, {"recordRecents", false}}, commitOptions)) {
        m_clearingRecents = false;
        emit changed();
        reportRecentsResult(window, tr("Couldn't save the privacy settings."), true);
        return;
    }
    if (g_settings_get_boolean(m_desktop, desktopKey) && !g_settings_set_boolean(m_desktop, desktopKey, FALSE)) {
        m_clearingRecents = false;
        emit changed();
        reportRecentsResult(window, tr("History not cleared. Couldn't stop desktop recording."), true);
        return;
    }

    // Wait for desktop settings writes off the UI thread and re-read the
    // recording policy before removing the index.
    auto *work = new QFutureWatcher<ClearResult>(this);
    const auto running = std::make_shared<QEventLoopLocker>();
    connect(work, &QFutureWatcher<ClearResult>::finished, this, [this, work, running, window] {
        const auto result = work->result();
        work->deleteLater();
        m_clearingRecents = false;
        readDesktopPolicy();
        emit changed();
        if (result == ClearResult::RecordingOn) {
            reportRecentsResult(window, tr("History not cleared. Couldn't stop desktop recording."), true);
            return;
        }
        QString message;
        switch (result) {
        case ClearResult::FolioRetained: message = tr("Shared history cleared. Couldn't clear Folio history."); break;
        case ClearResult::SharedRetained: message = tr("Folio history cleared. Couldn't clear shared history."); break;
        case ClearResult::BothRetained: message = tr("Couldn't clear either history list."); break;
        default: message = tr("Folio and shared history cleared."); break;
        }
        message += QLatin1Char(' ');
        message += m_desktopAllowsRecents ? tr("Desktop recording resumed.") : tr("Desktop recording is off.");
        reportRecentsResult(window, message, result != ClearResult::Cleared || m_desktopAllowsRecents);
    });
    const QString folioFile = FolderModel::recentFile();
    work->setFuture(QtConcurrent::run([index, folioFile] {
        const auto stopped = [] {
            g_settings_sync();
            auto *desktop = sharedDesktopPrivacy();
            const bool off = desktop && !g_settings_get_boolean(desktop, desktopKey);
            g_clear_object(&desktop);
            return off;
        };
        if (!stopped())
            return ClearResult::RecordingOn;
        // Reuse the sidebar's local clear: it preserves the migration marker
        // and retires queued opens from before this clear.
        const bool local = FolderModel::clearRecent(folioFile);
        // Waiting for the local writer can take time. Recheck the setting
        // immediately before touching the other applications' index.
        const bool shared = stopped() && index->clear();
        return local ? (shared ? ClearResult::Cleared : ClearResult::SharedRetained)
                     : (shared ? ClearResult::FolioRetained : ClearResult::BothRetained);
    }));
}

void Privacy::setReuseThumbnails(bool reuse, QWindow *owner) {
    setOption("reuseThumbnails", reuse, owner);
}

void Privacy::setSaveThumbnails(bool save, QWindow *owner) {
    setOption("saveThumbnails", save, owner);
}

void Privacy::setRememberFolderSorts(bool remember, QWindow *owner) {
    setOption("rememberFolderSorts", remember, owner);
}

void Privacy::setRememberPluginItems(bool remember, QWindow *owner) {
    setOption("rememberPluginItems", remember, owner);
}

QVariantMap Privacy::pluginOptions() const {
    QVariantMap result;
    for (const auto &[key, member] : pluginPreferences)
        result.insert(key, m_plugins.*member);
    return result;
}

bool Privacy::pluginChangesPending() const {
    for (const auto &option : pluginPreferences)
        if (m_plugins.*option.member != m_pluginsAtLaunch.*option.member)
            return true;
    return false;
}

void Privacy::setPluginOption(const QString &key, bool enabled, QWindow *owner) {
    for (const auto &option : pluginPreferences) {
        if (key == option.key) {
            setOption(key, enabled, owner);
            return;
        }
    }
}

void Privacy::setOption(const QString &key, bool enabled, QWindow *owner) {
    const QPointer<QWindow> window(owner);
    if (saveOption(key, enabled))
        return;
    // A menu item may have toggled optimistically. Restore its checkmark
    // to the last actual setting when saving is refused.
    emit changed();
    emit failed(tr("Couldn't save the privacy settings."), window.data());
}

bool Privacy::commitOptions(QSaveFile &file) {
    return file.commit();
}

bool Privacy::writeOptions(const QByteArray &bytes, const CommitOptions &commit) const {
    QSaveFile file(m_path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && commit(file);
}

bool Privacy::saveOption(const QString &key, bool enabled, const CommitOptions &commit) {
    return saveOptions({{key, enabled}}, commit);
}

bool Privacy::saveOptions(const QJsonObject &delta, const CommitOptions &commit) {
    // Merge the changed options under a short writer lock, so two Folio
    // processes can't undo each other's choices. QSaveFile never exposes a
    // partial value, including after a failed save.
    ++m_optionsGeneration;
    auto stores = profileStores(m_path, m_profileMarker);
    if (!separateProfileStores(stores))
        return false;
    QStringList probedStores;
    if (!stores.preferences.constLast().missingSuffix.isEmpty()
        && !savedOptions(m_path, m_profileMarker, stores, m_seenOptions, probedStores))
        return false;
    QLockFile lock(m_path + ".lock");
    if (!lock.tryLock(0))
        return false;
    stores = profileStores(m_path, m_profileMarker);
    auto options = savedOptions(m_path, m_profileMarker, stores, m_seenOptions, probedStores);
    if (!options)
        return false;
    for (auto it = delta.constBegin(); it != delta.constEnd(); ++it)
        options->insert(it.key(), it.value());
    const QByteArray bytes = QJsonDocument(*options).toJson(QJsonDocument::Compact);
    if (bytes.size() > optionsSizeLimit)
        return false;

    // On the first save, publish the unchanged defaults before creating the
    // marker. A failed update then leaves readable defaults to retry from,
    // while any committed opt-out always has a marker already in place.
    if (!m_seenOptions && !writeOptions("{}"))
        return false;
    m_seenOptions = true;
    if (!recordProfile(m_path, m_profileMarker))
        return false;
    if (!writeOptions(bytes, commit))
        return false;
    lock.unlock();
    readOptions();
    return true;
}

void Privacy::readOptions() {
    applyOptions(OptionsRead::fromDisk(m_path, m_profileMarker, m_seenOptions, m_probedStores), false);
}

void Privacy::refreshOptions(bool periodic) {
    // A save can cancel the deadline without freeing the reader. Bound the
    // next check too, but never extend an existing deadline on repeated events.
    if (m_optionsAvailable && !m_optionsDeadline.isActive())
        m_optionsDeadline.start();
    if (m_refreshingOptions) {
        m_reloadOptionsAfterRefresh |= !periodic;
        return;
    }
    if (periodic && !m_optionsAvailable)
        m_optionsRetry.setInterval(qMin(2 * m_optionsRetry.interval(), optionsRetryMaximum));

    m_refreshingOptions = true;
    const auto generation = m_optionsGeneration;
    auto *work = new QFutureWatcher<OptionsRead>(this);
    connect(work, &QFutureWatcherBase::finished, this, [this, work, generation, periodic] {
        m_optionsDeadline.stop();
        auto read = work->result();
        work->deleteLater();
        const bool stale = generation != m_optionsGeneration;
        const bool reload = std::exchange(m_reloadOptionsAfterRefresh, false);
        m_refreshingOptions = false;
        // A local save or a timeout invalidates the open file. Keep evidence
        // of a known profile, but require a fresh read before restoring access.
        if (stale)
            m_seenOptions |= read.seenOptions;
        else
            applyOptions(std::move(read), periodic);
        if (stale || reload)
            refreshOptions();
    });
    QPromise<OptionsRead> promise;
    promise.start();
    work->setFuture(promise.future());
    QMetaObject::invokeMethod(m_watcher, [path = m_path, marker = m_profileMarker, seen = m_seenOptions,
                                           probed = m_probedStores, promise = std::move(promise)]() mutable {
        promise.addResult(OptionsRead::fromDisk(path, marker, seen, std::move(probed)));
        promise.finish();
    }, Qt::QueuedConnection);
}

void Privacy::applyOptions(OptionsRead read, bool periodic) {
    m_seenOptions = read.seenOptions;
    m_probedStores = std::move(read.probedStores);
    const auto &options = read.options;
    const bool wasAvailable = m_optionsAvailable;
    m_optionsAvailable = options.has_value();
    if (!periodic || wasAvailable != m_optionsAvailable) {
        QMetaObject::invokeMethod(m_watcher, [watcher = m_watcher, path = m_path, marker = m_profileMarker,
                                               stores = std::move(read.stores)] {
            watchProfileStores(*watcher, path, marker, stores);
        }, Qt::QueuedConnection);
    }
    if (options) {
        // A successful read after a local save supersedes the deadline of
        // any older refresh still blocked on the worker.
        m_optionsDeadline.stop();
        if (!wasAvailable || !m_optionsRetry.isActive())
            m_optionsRetry.start(optionsCheckInterval);
    } else {
        if (wasAvailable)
            m_optionsRetry.start(optionsRetryInitial);
        else if (!m_optionsRetry.isActive())
            m_optionsRetry.start();
        if (periodic && !wasAvailable)
            return; // The unavailable state was already published.
    }

    publishOptions(read, periodic && wasAvailable == m_optionsAvailable);
}

void Privacy::publishOptions(const OptionsRead &read, bool skipUnchanged) {
    const auto &options = read.options;
    const auto allow = [&](const char *key, bool fallback = true) { return options && options->value(key).toBool(fallback); };
    const bool recents = allow("showRecents");
    const auto recording = recordingPreference(options);
    const bool reuse = allow("reuseThumbnails", allow("cacheThumbnails"));
    const bool save = allow("saveThumbnails", allow("cacheThumbnails"));
    const bool sorts = allow("rememberFolderSorts", allow("rememberActivity"));
    const bool pluginItems = allow("rememberPluginItems", allow("rememberActivity"));
    const bool sortsChanged = sorts != m_rememberFolderSorts;
    const bool pluginItemsChanged = pluginItems != m_rememberPluginItems;
    bool pluginsChanged = false;
    for (const auto &option : pluginPreferences) {
        const bool enabled = allow(option.key);
        pluginsChanged |= (m_plugins.*option.member != enabled);
        m_plugins.*option.member = enabled;
    }
    if (skipUnchanged && !pluginsChanged && !sortsChanged && !pluginItemsChanged
        && m_showRecents == recents && m_recentRecording == recording
        && m_wantReuseThumbnails == reuse && m_wantSaveThumbnails == save)
        return;
    m_showRecents = recents;
    m_recentRecording = recording;
    m_wantReuseThumbnails = reuse;
    m_wantSaveThumbnails = save;
    m_rememberFolderSorts = sorts;
    m_rememberPluginItems = pluginItems;
    updatePolicies();
    if (sortsChanged)
        emit rememberFolderSortsChanged();
    if (pluginItemsChanged)
        emit rememberPluginItemsChanged();
    emit changed();
}

void Privacy::readDesktopPolicy() {
    const bool allowed = g_settings_get_boolean(m_desktop, desktopKey);
    if (allowed == m_desktopAllowsRecents)
        return;
    m_desktopAllowsRecents = allowed;
    updatePolicies();
    emit changed();
}

quint64 Privacy::recentsRevision() {
    return recentsGate().revision.load();
}

bool Privacy::recentsAllowed() {
    return recentsRevision() & readAccess;
}

quint64 Privacy::recentRecordingRevision() {
    return recentRecordingGate().revision.load();
}

bool Privacy::mayRecordRecents(quint64 revision) {
    return recentRecordingGate().permits(revision, writeAccess);
}

Privacy::RecentRecording Privacy::recentRecordingPreferences() {
    const QString path = optionsPath(), marker = profileMarker(path);
    if (!separateProfileStores(profileStores(path, marker)))
        return RecentRecording::Disabled;
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0)
        return errno == ENOENT && missingEntry(path) && missingEntry(marker)
                   ? RecentRecording::ImportDesktop : RecentRecording::Disabled;
    return recordingPreference(readOptionsFile(fd));
}

quint64 Privacy::thumbnailCacheRevision() {
    return thumbnailGate().revision.load();
}

bool Privacy::accessRecents(quint64 revision, const std::function<bool()> &io) {
    return recentsGate().use(revision, readAccess, io);
}

bool Privacy::accessRecentRecording(quint64 revision, const std::function<bool()> &io) {
    return recentRecordingGate().use(revision, writeAccess, io);
}

bool Privacy::canReuseThumbnails(quint64 revision) {
    return thumbnailGate().permits(revision, readAccess);
}

bool Privacy::canSaveThumbnails(quint64 revision) {
    return thumbnailGate().permits(revision, writeAccess);
}

bool Privacy::readCachedThumbnail(quint64 revision, const std::function<bool()> &io) {
    return thumbnailGate().use(revision, readAccess, io);
}

bool Privacy::writeCachedThumbnail(quint64 revision, const std::function<bool()> &io) {
    return thumbnailGate().use(revision, writeAccess, io);
}

void Privacy::updatePolicies() {
    const bool recentsChanged = recentsGate().request(m_showRecents && m_desktopAllowsRecents);
    recentRecordingGate().request(recordRecents() && m_desktopAllowsRecents ? writeAccess : 0);
    const quint64 access = (m_wantReuseThumbnails ? readAccess : 0) | (m_wantSaveThumbnails ? writeAccess : 0);
    const bool thumbnailChanged = thumbnailGate().request(access);
    checkFinishing();
    if (recentsChanged)
        emit recentsAllowedChanged();
    if (thumbnailChanged)
        emit thumbnailEpochChanged();
}

bool Privacy::checkFinishing() {
    const bool readingRecents = recentsGate().finishing(), recordingRecents = recentRecordingGate().finishing();
    const bool finishingRecents = readingRecents || recordingRecents, finishingCache = thumbnailGate().finishing();
    const bool changed = finishingRecents != m_finishingRecents || finishingCache != m_finishingCache;
    m_finishingRecents = finishingRecents;
    m_finishingCache = finishingCache;
    if (finishingRecents || finishingCache) {
        if (!m_ioRetry.isActive())
            m_ioRetry.start();
    } else {
        m_ioRetry.stop();
    }
    return changed;
}
