#include "remotemounts.h"
#include "keyring.h"

#include <QDir>
#include <QPointer>
#include <memory>
#include <QUrl>

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

namespace {

// Only another machine's mounts: drives come from UDisks, phones and
// cameras aren't servers.
bool remote(GFile *root) {
    static const char *schemes[] = {"smb", "sftp", "ftp", "ftps", "dav", "davs", "nfs"};
    for (const char *scheme : schemes)
        if (g_file_has_uri_scheme(root, scheme))
            return true;
    return false;
}

bool onMount(GFile *root, const QString &address) {
    char *uri = g_file_get_uri(root);
    const bool on = RemoteMounts::covers(QString::fromUtf8(uri ? uri : ""), address);
    g_free(uri);
    return on;
}

QString pathOf(GFile *file) {
    char *path = g_file_get_path(file);
    const QString local = QString::fromUtf8(path ? path : "");
    g_free(path);
    return local;
}

} // namespace

struct RemoteMountsCallbacks {
    static void changed(GVolumeMonitor *, GMount *, gpointer data) {
        emit static_cast<RemoteMounts *>(data)->changed();
    }

    struct Pending {
        QPointer<RemoteMounts> owner;
        QString address;
        bool forget = false;
        std::function<void()> done;
        // Once it's let go of, or wouldn't be; not once Folio is closing,
        // when what asked for it has gone.
        ~Pending() {
            if (done && owner)
                done();
        }
    };

    // GVfs's own answer to which mount the address is on: no waiting for
    // the volume monitor to hear of one just made. Failing that (an address
    // kept without the user its mount was made with), the monitor's list.
    static void found(GObject *source, GAsyncResult *result, gpointer data) {
        std::unique_ptr<Pending> pending(static_cast<Pending *>(data));
        GMount *mount = g_file_find_enclosing_mount_finish(G_FILE(source), result, nullptr);
        if (!mount && pending->owner) {
            GList *mounts = g_volume_monitor_get_mounts(pending->owner->m_monitor);
            for (GList *m = mounts; m && !mount; m = m->next) {
                GFile *root = g_mount_get_root(G_MOUNT(m->data));
                if (remote(root) && onMount(root, pending->address))
                    mount = G_MOUNT(g_object_ref(m->data));
                g_object_unref(root);
            }
            g_list_free_full(mounts, g_object_unref);
        }
        if (!mount)
            return;
        g_mount_unmount_with_operation(mount, G_MOUNT_UNMOUNT_NONE, nullptr, nullptr, unmounted, pending.release());
        g_object_unref(mount);
    }

    static void unmounted(GObject *source, GAsyncResult *result, gpointer data) {
        std::unique_ptr<Pending> pending(static_cast<Pending *>(data));
        GError *error = nullptr;
        const bool ok = g_mount_unmount_with_operation_finish(G_MOUNT(source), result, &error);
        if (pending->owner && !ok) {
            char *name = g_mount_get_name(G_MOUNT(source));
            emit pending->owner->failed(QString::fromUtf8(name ? name : ""), QString::fromUtf8(error ? error->message : ""));
            g_free(name);
        }
        if (error)
            g_error_free(error);
    }

};

RemoteMounts::RemoteMounts(QObject *parent) : QObject(parent), m_monitor(g_volume_monitor_get()) {
    for (const char *signal : {"mount-added", "mount-removed", "mount-changed"})
        g_signal_connect(m_monitor, signal, G_CALLBACK(RemoteMountsCallbacks::changed), this);
}

RemoteMounts::~RemoteMounts() {
    g_signal_handlers_disconnect_by_data(m_monitor, this);
    g_object_unref(m_monitor);
}

QHash<QString, RemoteMounts::Found> RemoteMounts::find(const QStringList &addresses) const {
    QHash<QString, Found> found;
    if (addresses.isEmpty())
        return found;
    GList *mounts = g_volume_monitor_get_mounts(m_monitor);
    for (GList *m = mounts; m; m = m->next) {
        GFile *root = g_mount_get_root(G_MOUNT(m->data));
        if (remote(root)) {
            for (const QString &address : addresses) {
                if (found.contains(address))
                    continue;
                if (!onMount(root, address))
                    continue;
                const QString top = pathOf(root);
                if (top.isEmpty())
                    continue;
                // The folder the address opens, inside the mount: its path
                // past the mount's top, "..", never above it, as covers()
                // read it.
                char *rootUri = g_file_get_uri(root);
                QString base = QDir::cleanPath(QUrl(QString::fromUtf8(rootUri ? rootUri : "")).path(QUrl::FullyDecoded));
                g_free(rootUri);
                if (!base.endsWith('/'))
                    base += '/';
                const QString inside = QDir::cleanPath("/" + QUrl(address).path(QUrl::FullyDecoded) + "/").mid(base.length());
                const QString folder = QDir::cleanPath(top + '/' + inside);
                if (folder != top && !folder.startsWith(top + '/'))
                    continue;
                found.insert(address, {top, folder});
            }
        }
        g_object_unref(root);
    }
    g_list_free_full(mounts, g_object_unref);
    return found;
}

bool RemoteMounts::covers(const QString &rootUri, const QString &address) {
    const QUrl top(rootUri), url(address);
    if (top.scheme() != url.scheme() || top.host().compare(url.host(), Qt::CaseInsensitive) != 0
        || top.port() != url.port())
        return false;
    // Signed in as someone else is someone else's mount.
    const QString theirs = top.userName(QUrl::FullyDecoded), ours = url.userName(QUrl::FullyDecoded);
    if (!theirs.isEmpty() && !ours.isEmpty() && theirs != ours)
        return false;
    QString base = QDir::cleanPath(top.path(QUrl::FullyDecoded));
    if (!base.endsWith('/'))
        base += '/';
    // "..": no further up than the server's top.
    QString path = QDir::cleanPath("/" + url.path(QUrl::FullyDecoded));
    if (!path.endsWith('/'))
        path += '/';
    return path.startsWith(base, url.scheme() == "smb" ? Qt::CaseInsensitive : Qt::CaseSensitive);
}

void RemoteMounts::disconnect(const QString &address, bool forget, std::function<void()> done) {
    // The password goes at once, not once it's unmounted: connecting again
    // straight away, or an unmount that fails, must still be asked for it.
    if (forget)
        forgetPassword(address);
    GFile *file = g_file_new_for_uri(address.toUtf8().constData());
    g_file_find_enclosing_mount_async(file, G_PRIORITY_DEFAULT, nullptr, RemoteMountsCallbacks::found,
                                      new RemoteMountsCallbacks::Pending{QPointer<RemoteMounts>(this), address, forget, std::move(done)});
    g_object_unref(file);
}

void RemoteMounts::forgetPassword(const QString &address) {
    // GVfs keeps them by server and protocol (and user, domain and port,
    // which are left open here so every one kept for the server goes).
    const QUrl url(address);
    if (url.host().isEmpty())
        return;
    Keyring::forget(url.host(), url.scheme(), this, [this](const QString &why) {
        if (!why.isEmpty())
            emit forgetFailed(why);
    });
}
