#include "mounter.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <dirent.h>
#include <future>
#include <memory>
#include <optional>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

struct MounterCallbacks {
    // GMountOperation's own handlers run after these and answer
    // "unhandled" at once, which GVfs reports as a cancelled login; stopping
    // the emission leaves the operation waiting for the user's reply.

    // GVfs's SFTP backend asks two questions, about a host seen for the
    // first time and about a host whose key differs from the key for its IP
    // address, and both list "Log In Anyway" first. A verified machine (one
    // on a tailnet, reached over WireGuard and already authenticated by
    // Tailscale) gets yes. A changed key for a known machine never gets
    // here: ssh refuses it outright. Any other server's questions (a WebDAV
    // server's certificate that can't be verified, too) are the user's.
    static void question(GMountOperation *op, const char *message, const char **choices, gpointer data) {
        g_signal_stop_emission_by_name(op, "ask-question");
        auto *self = static_cast<Mounter *>(data);
        if (self->m_verified) {
            g_mount_operation_set_choice(op, 0);
            g_mount_operation_reply(op, G_MOUNT_OPERATION_HANDLED);
            return;
        }
        self->m_prompt = QString::fromUtf8(message).trimmed();
        self->m_choices.clear();
        for (const char **choice = choices; choice && *choice; ++choice)
            self->m_choices << QString::fromUtf8(*choice);
        self->setAsking(true);
    }

    static void password(GMountOperation *op, const char *message, const char *user, const char *domain,
                         GAskPasswordFlags flags, gpointer data) {
        g_signal_stop_emission_by_name(op, "ask-password");
        auto *self = static_cast<Mounter *>(data);
        self->m_prompt = QString::fromUtf8(message).trimmed();
        self->m_user = QString::fromUtf8(user ? user : "");
        self->m_needsDomain = (flags & G_ASK_PASSWORD_NEED_DOMAIN) != 0;
        self->m_domain = QString::fromUtf8(domain ? domain : "");
        self->m_guestAllowed = (flags & G_ASK_PASSWORD_ANONYMOUS_SUPPORTED) != 0;
        self->m_canRemember = (flags & G_ASK_PASSWORD_SAVING_SUPPORTED) != 0;
        self->m_choices.clear();
        self->setAsking(true);
    }

    // GVfs gave up waiting for an answer.
    static void aborted(GMountOperation *, gpointer data) {
        static_cast<Mounter *>(data)->setAsking(false);
    }

    static void mounted(GObject *source, GAsyncResult *result, gpointer data) {
        auto *guard = static_cast<QPointer<Mounter> *>(data);
        Mounter *self = guard->data();
        delete guard;
        GError *error = nullptr;
        const bool ok = g_file_mount_enclosing_volume_finish(G_FILE(source), result, &error);
        if (self) {
            // Mounted earlier (by Folio or another app) is as good as now.
            const bool already = error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED);
            if (ok || already) {
                char *path = g_file_get_path(G_FILE(source));
                const QString local = QString::fromUtf8(path ? path : "");
                g_free(path);
                // Where GVfs put it, for the address it was asked for: only
                // SFTP's folder can be worked out ahead of time.
                if (local.startsWith(Mounter::root() + "/"))
                    Mounter::known()[self->m_url] = local;
                self->finish();
                // A Windows host's browser (smb://nas) has no folder of its
                // own: the folders it shares do, so those are listed.
                const QUrl asked(self->m_url);
                if (!local.isEmpty())
                    emit self->mounted(local);
                else if (asked.scheme() == "smb" && asked.path().size() <= 1)
                    self->browse(G_FILE(source));
                else
                    emit self->failed(QObject::tr("GVfs gave no local folder for the mount"));
            } else {
                const bool cancelled = error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED);
                const QString message = cancelled ? QString() : QString::fromUtf8(error ? error->message : "");
                self->finish();
                emit self->failed(message);
            }
        }
        if (error)
            g_error_free(error);
    }

    // What a mount with no folder holds, read a batch at a time, so a slow
    // server never holds up the window.
    struct Listing {
        QPointer<Mounter> mounter;
        QList<Mounter::Share> shares;
        QString error;
    };

    static void enumerated(GObject *source, GAsyncResult *result, gpointer data) {
        auto *listing = static_cast<Listing *>(data);
        GError *error = nullptr;
        GFileEnumerator *enumerator = g_file_enumerate_children_finish(G_FILE(source), result, &error);
        if (error) {
            listing->error = QString::fromUtf8(error->message);
            g_error_free(error);
        }
        if (!enumerator || !listing->mounter) {
            done(listing);
            if (enumerator)
                g_object_unref(enumerator);
            return;
        }
        g_file_enumerator_next_files_async(enumerator, 100, G_PRIORITY_DEFAULT, nullptr, MounterCallbacks::read,
                                           listing);
    }

    static void read(GObject *source, GAsyncResult *result, gpointer data) {
        auto *listing = static_cast<Listing *>(data);
        auto *enumerator = G_FILE_ENUMERATOR(source);
        GError *error = nullptr;
        GList *infos = g_file_enumerator_next_files_finish(enumerator, result, &error);
        // A server gone partway through isn't the end of its list: a list
        // cut short would be shown as all it shares.
        if (error) {
            listing->error = QString::fromUtf8(error->message);
            g_error_free(error);
        }
        for (GList *at = infos; at; at = at->next) {
            auto *info = G_FILE_INFO(at->data);
            // Only what opens elsewhere: GVfs's browser lists each share
            // as a shortcut to its own address.
            const char *target = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI);
            if (target && *target) {
                const char *name = g_file_info_get_display_name(info);
                listing->shares.append({QString::fromUtf8(name ? name : g_file_info_get_name(info)),
                                        QString::fromUtf8(target), bool(g_file_info_get_is_hidden(info))});
            }
        }
        const bool more = infos && listing->mounter && listing->error.isEmpty();
        g_list_free_full(infos, g_object_unref);
        if (more) {
            g_file_enumerator_next_files_async(enumerator, 100, G_PRIORITY_DEFAULT, nullptr, MounterCallbacks::read,
                                               listing);
            return;
        }
        g_object_unref(enumerator);
        done(listing);
    }

    static void done(Listing *listing) {
        if (Mounter *self = listing->mounter.data()) {
            self->m_listing = false;
            if (listing->error.isEmpty())
                emit self->shared(self->m_url, Mounter::offered(listing->shares));
            else
                emit self->failed(listing->error);
        }
        delete listing;
    }
};

Mounter::Mounter(QObject *parent) : QObject(parent) {}

Mounter::~Mounter() {
    // A prompt nobody will answer any more would keep GVfs waiting.
    cancel();
    if (m_operation)
        g_signal_handlers_disconnect_by_data(m_operation, this);
    finish();
}

namespace {
QString &rootInstead() {
    static QString root;
    return root;
}
}

QString Mounter::root() {
    return rootInstead().isEmpty() ? QStringLiteral("/run/user/%1/gvfs").arg(getuid()) : rootInstead();
}

void Mounter::setRoot(const QString &root) {
    rootInstead() = root;
}

QString Mounter::mountOf(const QString &path) {
    const QString top = root() + '/';
    const QString mount = path.startsWith(top) ? path.mid(top.size()).section('/', 0, 0) : QString();
    return mount.isEmpty() ? QString() : top + mount;
}

namespace {
// GVfs's mount with its folder at `root`, from the volume monitor's list (a
// new reference), or null. g_file_find_enclosing_mount() isn't asked: it
// answers with what GIO remembers of a mount, long after it's gone. A
// mount is found by its folder rather than by an address, which is in any
// capitals, and needn't name the user or the port the mount does. The
// first there is the one mounted last: the list can keep a mount that went
// with a GVfs that was restarted, after the one made since.
GMount *mountAt(const QString &root) {
    GVolumeMonitor *monitor = g_volume_monitor_get();
    GList *mounts = g_volume_monitor_get_mounts(monitor);
    GMount *found = nullptr;
    for (GList *m = mounts; m; m = m->next) {
        GFile *top = g_mount_get_root(G_MOUNT(m->data));
        char *path = g_file_get_path(top);
        if (!found && path && QDir::cleanPath(QFile::decodeName(path)) == root)
            found = G_MOUNT(g_object_ref(m->data));
        g_free(path);
        g_object_unref(top);
    }
    g_list_free_full(mounts, g_object_unref);
    g_object_unref(monitor);
    return found;
}

Mounter::Unmounter &unmounterInstead() {
    static Mounter::Unmounter unmounter;
    return unmounter;
}

struct Unmounting {
    QPointer<QObject> context;
    std::function<void(const QString &)> done;
};

void unmounted(GObject *source, GAsyncResult *result, gpointer data) {
    std::unique_ptr<Unmounting> job(static_cast<Unmounting *>(data));
    GError *error = nullptr;
    g_mount_unmount_with_operation_finish(G_MOUNT(source), result, &error);
    const QString problem = error ? QString::fromUtf8(error->message) : QString();
    if (error)
        g_error_free(error);
    if (job->context)
        job->done(problem);
}

struct Watching {
    QPointer<QObject> context;
    std::function<void()> changed;
};

void mountsChanged(GVolumeMonitor *, GMount *, gpointer data) {
    auto *watch = static_cast<Watching *>(data);
    if (watch->context)
        watch->changed();
}
} // namespace

void Mounter::setUnmounter(Unmounter unmounter) {
    unmounterInstead() = std::move(unmounter);
}

namespace {
// When each mount was last let go of through unmount(), by its root.
QHash<QString, QElapsedTimer> &letGoAt() {
    static QHash<QString, QElapsedTimer> at;
    return at;
}
} // namespace

namespace {
Mounter::Looker &lookerInstead() {
    static Mounter::Looker looker;
    return looker;
}
} // namespace

void Mounter::setLooker(Looker looker) {
    lookerInstead() = std::move(looker);
}

bool Mounter::isSilence(int problem) {
    switch (problem) {
    // What GVfs's folders say for nearly anything that goes wrong, and for a
    // server whose name can't be looked up any more.
    case EIO:
    case EINVAL:
    case ETIMEDOUT:
    case ENOTCONN:
    case ECONNABORTED:
    case ECONNREFUSED:
    case ECONNRESET:
    case EHOSTDOWN:
    case EHOSTUNREACH:
    case ENETDOWN:
    case ENETUNREACH:
        return true;
    default:
        return false;
    }
}

namespace {
// The last look at each mount, by the mount's root. There's no calling one
// off: until its server answers or the mount goes, it holds one of the few
// threads GVfs's folders are answered from, for every app and every mount.
struct Look {
    struct Answer {
        int problem;
        qint64 took;
    };
    std::shared_future<Answer> answer;
    QElapsedTimer since;

    bool answered() const { return answer.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }
};

QHash<QString, Look> &looks() {
    static QHash<QString, Look> looks;
    return looks;
}

Look lookNow(const QString &path) {
    auto answer = std::make_shared<std::promise<Look::Answer>>();
    Look look{answer->get_future().share(), {}};
    look.since.start();
    // Not one of the pool's: neither the pool's other work nor quitting
    // should wait for it.
    std::thread([answer, path, since = look.since, looker = lookerInstead()] {
        struct stat there;
        const int problem = looker ? looker(path) : ::stat(QFile::encodeName(path).constData(), &there) == 0 ? 0 : errno;
        answer->set_value({problem, since.elapsed()});
    }).detach();
    looks().insert(Mounter::mountOf(path), look);
    return look;
}
} // namespace

bool Mounter::isSilent(const QString &root) {
    const auto look = looks().constFind(root);
    return look != looks().cend() && !look->answered() && look->since.elapsed() >= patience;
}

void Mounter::look(const QString &path, QObject *context, std::function<void(int)> done) {
    const QString mount = mountOf(path);
    // One at a time at each mount: a silent server's pin clicked ten times
    // would otherwise leave no thread to answer for any mount.
    std::optional<Look> look;
    if (const auto before = looks().constFind(mount); before == looks().cend() || before->answered()) {
        look = lookNow(path);
        // A server that's there answers before anyone would notice a wait.
        if (look->answer.wait_for(std::chrono::milliseconds(50)) == std::future_status::ready) {
            done(look->answer.get().problem);
            return;
        }
    }
    auto *timer = new QTimer(context);
    QElapsedTimer since;
    since.start();
    QObject::connect(timer, &QTimer::timeout, context, [timer, path, mount, look, since, late = 0, done = std::move(done)]() mutable {
        // The one that was out has its answer, and this one can be made.
        if (!look && looks().value(mount).answered())
            look = lookNow(path);
        const bool answered = look && look->answered();
        if (!answered && since.elapsed() < patience)
            return;
        int problem = answered ? look->answer.get().problem : ETIMEDOUT;
        // GVfs says the same of a server that's gone as of a connection it
        // has only lost (the computer slept, the server restarted), or of a
        // mount that's coming or going. Those it says at once; or late, the
        // network being only just back, but then it lets go of the mount a
        // moment after. One it says late and keeps has no server any more.
        if (answered && isSilence(problem) && look->answer.get().took >= 1000
            && mounts().contains(QFileInfo(mount).fileName())) {
            if (++late < 5)
                return;
            problem = ETIMEDOUT;
        }
        timer->stop();
        timer->deleteLater();
        done(problem);
    });
    timer->start(50);
}

int Mounter::unsteadyFor(const QString &root) {
    const auto at = letGoAt().constFind(root);
    return at == letGoAt().cend() ? 0 : int(qMax<qint64>(0, 2500 - at->elapsed()));
}

void Mounter::unmount(const QString &root, QObject *context, std::function<void(const QString &)> done) {
    // When it went is kept, for unsteadyFor().
    done = [root, done = std::move(done)](const QString &problem) {
        if (problem.isEmpty())
            letGoAt()[root].start();
        done(problem);
    };
    if (unmounterInstead()) {
        unmounterInstead()(root, [guard = QPointer<QObject>(context), done = std::move(done)](const QString &problem) {
            if (guard)
                done(problem);
        });
        return;
    }
    GMount *mount = mountAt(root);
    // Gone already is as good as unmounted.
    if (!mount) {
        done({});
        return;
    }
    // GVfs keeps a mount that anything is still going on at, as a look at a
    // silent server is for as long as it's silent. Such a mount is let go
    // of all the same, or there would be no connecting to it again.
    g_mount_unmount_with_operation(mount, isSilent(root) ? G_MOUNT_UNMOUNT_FORCE : G_MOUNT_UNMOUNT_NONE, nullptr,
                                   nullptr, unmounted, new Unmounting{context, std::move(done)});
    g_object_unref(mount);
}

namespace {
Mounter::Watcher &watcherInstead() {
    static Mounter::Watcher watcher;
    return watcher;
}
} // namespace

void Mounter::setWatcher(Watcher watcher) {
    watcherInstead() = std::move(watcher);
}

void Mounter::watchMounts(QObject *context, std::function<void()> changed) {
    if (watcherInstead()) {
        watcherInstead()(context, std::move(changed));
        return;
    }
    GVolumeMonitor *monitor = g_volume_monitor_get();
    auto *watch = new Watching{context, std::move(changed)};
    for (const char *signal : {"mount-added", "mount-removed", "mount-changed"})
        g_signal_connect(monitor, signal, G_CALLBACK(mountsChanged), watch);
    QObject::connect(context, &QObject::destroyed, [monitor, watch] {
        g_signal_handlers_disconnect_by_data(monitor, watch);
        g_object_unref(monitor);
        delete watch;
    });
}

QHash<QString, QString> &Mounter::known() {
    static QHash<QString, QString> roots;
    return roots;
}

QString Mounter::folderFor(const QString &url) {
    const QUrl parsed(url);
    if (parsed.scheme() != "sftp" || parsed.host().isEmpty())
        return mountOf(known().value(url));
    // GVfs keeps a mount's parts sorted by key: host, port, user.
    return root() + "/sftp:host=" + parsed.host() + (parsed.port() < 0 ? QString() : ",port=" + QString::number(parsed.port()))
           + (parsed.userName().isEmpty() ? QString() : ",user=" + parsed.userName());
}

namespace {

// What the name of GVfs's folder for a mount says of it
// ("smb-share:server=nas,share=media", "dav:host=cloud,ssl=true,prefix=%2Fdav"):
// its `type`, and each of its parts, escaped there as in an address.
QHash<QString, QString> mountSaid(const QString &mount) {
    QHash<QString, QString> said;
    const qsizetype colon = mount.indexOf(':');
    if (colon <= 0)
        return said;
    said.insert("type", mount.left(colon));
    for (const QString &field : mount.mid(colon + 1).split(',', Qt::SkipEmptyParts))
        said.insert(field.section('=', 0, 0), QUrl::fromPercentEncoding(field.section('=', 1).toUtf8()));
    return said;
}

// What GVfs's folder for a Windows share says of it; nothing for any
// other mount's folder.
QHash<QString, QString> shareSaid(const QString &path) {
    const QHash<QString, QString> said = mountSaid(QFileInfo(Mounter::mountOf(path)).fileName());
    return said.value("type") == "smb-share" ? said : QHash<QString, QString>();
}

// The folders an address's path names, in order. It's read from the
// server's top, where ".." goes no higher, as GVfs reads it. Joined first
// and cleaned after, it would climb out of the mount to a local folder
// ("sftp://nas/../../tmp"); QDir::cleanPath keeps a leading "..", so the
// steps are taken here.
QStringList pathSteps(const QString &url) {
    QStringList parts;
    for (const QString &part : QUrl(url).path().split('/', Qt::SkipEmptyParts)) {
        if (part == "..") {
            if (!parts.isEmpty())
                parts.removeLast();
        } else if (part != ".") {
            parts << part;
        }
    }
    return parts;
}

// Whether a mount's folder under root(), by its name, is the Windows share
// `url` names, or any share of its host when it names none. GVfs writes
// both names in lower case.
bool isShareOf(const QString &mount, const QUrl &url, const QStringList &steps) {
    const QHash<QString, QString> said = shareSaid(Mounter::root() + '/' + mount);
    if (url.scheme() != "smb" || url.host().isEmpty() || said.isEmpty())
        return false;
    // Another port is another server, and a share signed in to as someone
    // else isn't the one an address naming its user asks for.
    if (said.value("server").compare(url.host(), Qt::CaseInsensitive) != 0
        || said.value("port", "445").toInt() != url.port(445)
        || (!url.userName().isEmpty() && said.contains("user") && said.value("user") != url.userName()))
        return false;
    return steps.isEmpty() || said.value("share").compare(steps.first(), Qt::CaseInsensitive) == 0;
}

// Whether a mount's folder under root(), by its name, is the one any other
// server's address is on: the mount that opening the address makes, or
// finds made. GVfs leaves a scheme's own port out of the name, names the
// user only when the address did, and says where on the server the mount
// starts (a WebDAV folder, an NFS export), which the address is at or
// under.
bool isMountOf(const QString &mount, const QUrl &url, const QStringList &steps) {
    static const QHash<QString, int> ports{{"sftp", 22}, {"ftp", 21}, {"ftps", 21}, {"dav", 80}, {"davs", 443}};
    const QHash<QString, QString> said = mountSaid(mount);
    const QString scheme = url.scheme();
    // WebDAV's are all "dav", told apart by whether they're encrypted.
    const bool dav = scheme == "dav" || scheme == "davs";
    if (url.host().isEmpty() || said.value("type") != (dav ? QStringLiteral("dav") : scheme)
        || (dav && (said.value("ssl") == "true") != (scheme == "davs")))
        return false;
    // An address in IPv6 may be in its brackets there.
    QString host = said.value("host");
    if (host.startsWith('[') && host.endsWith(']'))
        host = host.mid(1, host.size() - 2);
    const int usual = ports.value(scheme, -1);
    if (host.compare(url.host(), Qt::CaseInsensitive) != 0
        || said.value("port", QString::number(usual)).toInt() != url.port(usual)
        || said.value("user") != url.userName())
        return false;
    const QStringList top = said.value("prefix").split('/', Qt::SkipEmptyParts);
    return steps.mid(0, top.size()) == top;
}

} // namespace

QString Mounter::serverOf(const QString &path) {
    const QHash<QString, QString> said = shareSaid(path);
    if (said.value("server").isEmpty())
        return {};
    // As the host would be typed: whoever signed in isn't part of it.
    QUrl url;
    url.setScheme(QStringLiteral("smb"));
    url.setHost(said.value("server"));
    if (said.contains("port"))
        url.setPort(said.value("port").toInt());
    url.setPath(QStringLiteral("/"));
    return url.toString(QUrl::FullyEncoded);
}

QString Mounter::shareAddress(const QString &path) {
    const QHash<QString, QString> said = shareSaid(path);
    if (said.value("server").isEmpty() || said.value("share").isEmpty())
        return {};
    QUrl url;
    url.setScheme(QStringLiteral("smb"));
    url.setHost(said.value("server"));
    if (said.contains("port"))
        url.setPort(said.value("port").toInt());
    // Two accounts' mounts of a share are two folders, so who signed in is
    // part of which one this is. A domain isn't: GVfs asks for it again.
    if (said.contains("user"))
        url.setUserName(said.value("user"), QUrl::DecodedMode);
    url.setPath('/' + said.value("share") + path.mid(mountOf(path).size()), QUrl::DecodedMode);
    return url.isValid() ? url.toString(QUrl::FullyEncoded) : QString();
}

QString Mounter::shareOf(const QString &path) {
    return shareSaid(path).value("share");
}

QString Mounter::destinationFor(const QString &url) {
    if (known().contains(url))
        return known().value(url);
    const QString mount = folderFor(url);
    if (mount.isEmpty())
        return {};
    const QStringList parts = pathSteps(url);
    return parts.isEmpty() ? mount : mount + '/' + parts.join('/');
}

bool Mounter::holds(const QString &url, const QString &path) {
    const QString top = root() + '/';
    if (!path.startsWith(top))
        return false;
    QString folder;
    if (const QUrl parsed(url); parsed.scheme() == "smb") {
        const QStringList steps = pathSteps(url);
        const QString mount = path.mid(top.size()).section('/', 0, 0);
        if (!isShareOf(mount, parsed, steps))
            return false;
        // The share is the mount itself; what follows it is inside.
        folder = top + mount + (steps.size() > 1 ? '/' + steps.mid(1).join('/') : QString());
    } else {
        folder = destinationFor(url);
    }
    return !folder.isEmpty() && (path == folder || path.startsWith(folder + '/'));
}

QString Mounter::shareAmong(const QString &url, const QStringList &mounts) {
    const QUrl parsed(url);
    const QStringList steps = pathSteps(url);
    // A host on its own has no folder: each of its shares has one.
    if (steps.isEmpty())
        return {};
    for (const QString &mount : mounts)
        if (isShareOf(mount, parsed, steps))
            return root() + '/' + mount + (steps.size() > 1 ? '/' + steps.mid(1).join('/') : QString());
    return {};
}

QStringList Mounter::mounts() {
    QStringList mounts;
    if (DIR *dir = ::opendir(QFile::encodeName(root()).constData())) {
        while (const dirent *entry = ::readdir(dir))
            mounts << QFile::decodeName(entry->d_name);
        ::closedir(dir);
    }
    return mounts;
}

QString Mounter::alreadyAt(const QString &url) {
    // Where it's worked out or known to be, unless GVfs has no folder for
    // that mount any more: unmounted since, here or by another app, though
    // the folder can still seem to be there for a moment.
    const QStringList mounts = Mounter::mounts();
    if (const QString folder = destinationFor(url); !folder.isEmpty()) {
        const QString mount = mountOf(folder);
        if (mount.isEmpty() || mounts.contains(QFileInfo(mount).fileName()))
            return folder;
    }
    if (QUrl(url).scheme() != "smb")
        return {};
    return shareAmong(url, mounts);
}

QStringList Mounter::serverRoots(const QString &address, const QStringList &mounts) {
    const QUrl url(address);
    const QStringList steps = pathSteps(address);
    QStringList roots;
    for (const QString &mount : mounts)
        if (url.scheme() == "smb" ? isShareOf(mount, url, steps) : isMountOf(mount, url, steps))
            roots << root() + '/' + mount;
    // And where it was opened this session, should GVfs name that mount
    // some other way than its address does.
    if (const QString mount = mountOf(known().value(address));
        !mount.isEmpty() && !roots.contains(mount) && mounts.contains(QFileInfo(mount).fileName()))
        roots << mount;
    return roots;
}

QString Mounter::addressFor(const QString &path) {
    if (!path.startsWith(root() + '/'))
        return {};
    // The address someone typed or picked is the one they know it by; the
    // deepest folder opened this session that holds the path is nearest it.
    QString address;
    qsizetype deepest = 0;
    for (auto it = known().cbegin(); it != known().cend(); ++it) {
        const QString &folder = it.value();
        if (folder.size() <= deepest || !(path == folder || path.startsWith(folder + '/')))
            continue;
        deepest = folder.size();
        QUrl url(it.key());
        QString top = url.path(QUrl::FullyDecoded);
        while (top.endsWith('/'))
            top.chop(1);
        const QString whole = top + path.mid(folder.size());
        url.setPath(whole.isEmpty() ? QStringLiteral("/") : whole, QUrl::DecodedMode);
        address = url.toString(QUrl::FullyEncoded);
    }
    if (!address.isEmpty())
        return address;
    // Mounted by another app, or before Folio started: GIO knows which
    // mount a path under GVfs's folder is on.
    GFile *file = g_file_new_for_path(QFile::encodeName(path).constData());
    char *uri = g_file_get_uri(file);
    address = QString::fromUtf8(uri ? uri : "");
    g_free(uri);
    g_object_unref(file);
    // Nor does GIO know a share that isn't mounted, whose folder still says.
    return address.startsWith("file:") ? shareAddress(path) : address;
}

QString Mounter::addressAt(const QString &address, const QString &from, const QString &to) {
    const QString mount = mountOf(from);
    if (mount.isEmpty() || mountOf(to) != mount)
        return {};
    QUrl url(address);
    QString path = url.path(QUrl::FullyDecoded);
    while (path.endsWith('/'))
        path.chop(1);
    const QString was = from.mid(mount.size());
    if (!path.endsWith(was))
        return {};
    url.setPath(path.left(path.size() - was.size()) + to.mid(mount.size()), QUrl::DecodedMode);
    return url.toString(QUrl::FullyEncoded);
}

void Mounter::renamed(const QString &before, const QString &after) {
    QHash<QString, QString> now;
    for (auto it = known().cbegin(); it != known().cend(); ++it) {
        const QString &folder = it.value();
        if (folder != before && !folder.startsWith(before + '/')) {
            now.insert(it.key(), folder);
            continue;
        }
        // An address that can't be followed there is let go of: it leads
        // nowhere now, and is asked after again if it's opened.
        const QString moved = after + folder.mid(before.size());
        if (const QString address = addressAt(it.key(), folder, moved); !address.isEmpty())
            now.insert(address, moved);
    }
    known() = now;
}

namespace {
Mounter::Requester &requesterInstead() {
    static Mounter::Requester requester;
    return requester;
}
} // namespace

void Mounter::setRequester(Requester requester) {
    requesterInstead() = std::move(requester);
}

void Mounter::mount(const QString &uri, bool verified) {
    if (m_operation)
        return;
    m_verified = verified;
    m_url = uri;
    if (requesterInstead()) {
        requesterInstead()(uri);
        return;
    }
    GFile *file = g_file_new_for_uri(uri.toUtf8().constData());
    m_operation = g_mount_operation_new();
    g_signal_connect(m_operation, "ask-question", G_CALLBACK(MounterCallbacks::question), this);
    g_signal_connect(m_operation, "ask-password", G_CALLBACK(MounterCallbacks::password), this);
    g_signal_connect(m_operation, "aborted", G_CALLBACK(MounterCallbacks::aborted), this);
    // Qt runs on GLib's main loop on Linux, so the reply arrives on the UI
    // thread like any other event. The window can close before GVfs answers,
    // and GIO calls back regardless, so the callback gets a guard, not `this`.
    g_file_mount_enclosing_volume(file, G_MOUNT_MOUNT_NONE, m_operation, nullptr,
                                  MounterCallbacks::mounted, new QPointer<Mounter>(this));
    // The pending mount holds its own reference to the file.
    g_object_unref(file);
}

QList<Mounter::Share> Mounter::offered(QList<Share> shares) {
    shares.removeIf([](const Share &share) { return share.hidden || share.name.endsWith('$'); });
    std::sort(shares.begin(), shares.end(), [](const Share &a, const Share &b) {
        return QString::localeAwareCompare(a.name, b.name) < 0;
    });
    return shares;
}

void Mounter::browse(GFile *location) {
    m_listing = true;
    const char *attributes = G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME
                             "," G_FILE_ATTRIBUTE_STANDARD_TARGET_URI "," G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN;
    g_file_enumerate_children_async(location, attributes, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, nullptr,
                                    MounterCallbacks::enumerated, new MounterCallbacks::Listing{this, {}, {}});
}

void Mounter::providePassword(const QString &user, const QString &password,
                              const QString &domain, bool remember) {
    if (!m_operation || !m_asking)
        return;
    const bool savePermanently = remember && m_canRemember;
    // GVfs asks again on the same operation after a failed login, so a
    // domain cleared since then is set empty rather than left as it was.
    const bool setDomain = m_needsDomain;
    setAsking(false);
    g_mount_operation_set_anonymous(m_operation, FALSE);
    if (!user.isEmpty())
        g_mount_operation_set_username(m_operation, user.toUtf8().constData());
    if (setDomain)
        g_mount_operation_set_domain(m_operation, domain.toUtf8().constData());
    g_mount_operation_set_password(m_operation, password.toUtf8().constData());
    g_mount_operation_set_password_save(m_operation,
                                        savePermanently ? G_PASSWORD_SAVE_PERMANENTLY
                                                        : G_PASSWORD_SAVE_FOR_SESSION);
    g_mount_operation_reply(m_operation, G_MOUNT_OPERATION_HANDLED);
}

void Mounter::connectAsGuest() {
    if (!m_operation || !m_asking || !m_guestAllowed)
        return;
    setAsking(false);
    g_mount_operation_set_anonymous(m_operation, TRUE);
    g_mount_operation_reply(m_operation, G_MOUNT_OPERATION_HANDLED);
}

void Mounter::choose(int choice) {
    if (!m_operation || !m_asking || choice < 0 || choice >= m_choices.size())
        return;
    setAsking(false);
    g_mount_operation_set_choice(m_operation, choice);
    g_mount_operation_reply(m_operation, G_MOUNT_OPERATION_HANDLED);
}

void Mounter::cancel() {
    if (!m_operation || !m_asking)
        return;
    setAsking(false);
    g_mount_operation_reply(m_operation, G_MOUNT_OPERATION_ABORTED);
}

void Mounter::setAsking(bool asking) {
    m_asking = asking;
    if (!asking) {
        m_prompt.clear();
        m_needsDomain = false;
        m_domain.clear();
        m_guestAllowed = false;
        m_canRemember = false;
        m_choices.clear();
    }
    emit askingChanged();
}

void Mounter::finish() {
    if (m_asking)
        setAsking(false);
    if (m_operation) {
        g_object_unref(m_operation);
        m_operation = nullptr;
    }
}
