#include "phones.h"
#include "mounter.h"

#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QPointer>
#include <QUrl>
#include <algorithm>
#include <memory>

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

namespace {

QString owned(char *text) {
    const QString out = QString::fromUtf8(text ? text : "");
    g_free(text);
    return out;
}

QString uriOf(GFile *file) {
    return file ? owned(g_file_get_uri(file)) : QString();
}

// A volume's address, where GVfs mounts it from: empty for drives that
// UDisks mounts at a folder of their own.
QString activationUri(GVolume *volume) {
    GFile *root = g_volume_get_activation_root(volume);
    const QString uri = uriOf(root);
    if (root)
        g_object_unref(root);
    return uri;
}

QString mountUri(GMount *mount) {
    GFile *root = g_mount_get_root(mount);
    const QString uri = uriOf(root);
    g_object_unref(root);
    return uri;
}

// Where GVfs's FUSE folder shows the mount, the folder Folio opens.
QString mountPath(GMount *mount) {
    GFile *root = g_mount_get_root(mount);
    const QString path = owned(g_file_get_path(root));
    g_object_unref(root);
    return path;
}

// The icon's names, letting go of the icon (GIO hands over a reference).
QStringList iconNames(GIcon *icon) {
    QStringList names;
    if (icon && G_IS_THEMED_ICON(icon))
        for (const char *const *name = g_themed_icon_get_names(G_THEMED_ICON(icon)); name && *name; ++name)
            names << QString::fromUtf8(*name);
    if (icon)
        g_object_unref(icon);
    return names;
}

// Two spellings of one address: GVfs hands back the trailing slash it was
// given, or not.
bool sameUri(const QString &a, const QString &b) {
    auto bare = [](QString uri) {
        while (uri.endsWith('/'))
            uri.chop(1);
        return uri;
    };
    return bare(a) == bare(b);
}

// The phone's volume, and its mount: its volume's, or failing that (one
// mounted from its address with no volume to go with it) the mount at that
// address. The caller unrefs what it gets.
GVolume *findVolume(GVolumeMonitor *monitor, const QString &uri) {
    GVolume *found = nullptr;
    GList *volumes = g_volume_monitor_get_volumes(monitor);
    for (GList *l = volumes; l; l = l->next) {
        auto *volume = G_VOLUME(l->data);
        if (!found && sameUri(activationUri(volume), uri))
            found = G_VOLUME(g_object_ref(volume));
    }
    g_list_free_full(volumes, g_object_unref);
    return found;
}

GMount *findMount(GVolumeMonitor *monitor, const QString &uri) {
    if (GVolume *volume = findVolume(monitor, uri)) {
        GMount *mount = g_volume_get_mount(volume);
        g_object_unref(volume);
        return mount;
    }
    GMount *found = nullptr;
    GList *mounts = g_volume_monitor_get_mounts(monitor);
    for (GList *l = mounts; l; l = l->next) {
        auto *mount = G_MOUNT(l->data);
        if (!found && !g_mount_is_shadowed(mount) && sameUri(mountUri(mount), uri))
            found = G_MOUNT(g_object_ref(mount));
    }
    g_list_free_full(mounts, g_object_unref);
    return found;
}

// GIO's way of saying the user called it off (a prompt dismissed), which
// needs no message.
QString errorText(GError *error) {
    if (!error || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED))
        return {};
    return QString::fromUtf8(error->message);
}

// What a pending mount or release reports back to, once GIO answers. The
// window can close first, and GIO calls back regardless, hence the guard.
// It holds the mount operation too, for as long as GIO might ask it
// something.
struct Pending {
    Pending(Phones *owner, QString address, quint64 id)
        : phones(owner), uri(std::move(address)), request(id), operation(g_mount_operation_new()) {}
    ~Pending() { g_object_unref(operation); }
    Pending(const Pending &) = delete;
    Pending &operator=(const Pending &) = delete;

    QPointer<Phones> phones;
    QString uri;
    quint64 request;
    GMountOperation *operation;
    // GVfs asked something: the device is locked, or doesn't trust this
    // computer yet.
    bool asked = false;
};

// The apps' names read so far, by their folders. Listings read them in the
// background, and the window's title and path look them up.
QMutex appNamesMutex;
QHash<QString, QString> &appNames() {
    static QHash<QString, QString> names;
    return names;
}

} // namespace

struct PhonesCallbacks {
    // Any phone or camera (or drive) coming, going, or being mounted: the
    // list is read again, and Places tells the sidebar only if it changed.
    static void changed(GVolumeMonitor *, gpointer, gpointer data) {
        emit static_cast<Phones *>(data)->changed();
    }

    // An iPhone that's locked, or doesn't trust this computer yet, has GVfs
    // ask whether to try again. Left to GIO, the question is dropped and the
    // mount fails without a word; what to do about it is said instead.
    static void question(GMountOperation *operation, const char *, const char **, gpointer data) {
        g_signal_stop_emission_by_name(operation, "ask-question");
        static_cast<Pending *>(data)->asked = true;
        g_mount_operation_reply(operation, G_MOUNT_OPERATION_ABORTED);
    }

    static void mounted(GObject *source, GAsyncResult *result, gpointer data) {
        std::unique_ptr<Pending> pending(static_cast<Pending *>(data));
        GError *error = nullptr;
        const bool ok = g_volume_mount_finish(G_VOLUME(source), result, &error);
        // Mounted meanwhile (by another app) is as good as now.
        const bool already = error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED);
        const QString message = ok || already ? QString()
                              : pending->asked ? Phones::tr("unlock it, tap Trust if it asks, and try again")
                                               : errorText(error);
        if (error)
            g_error_free(error);
        Phones *self = pending->phones.data();
        if (!self)
            return;
        if (!ok && !already) {
            emit self->mounted(pending->request, pending->uri, {}, message);
            return;
        }
        GMount *mount = g_volume_get_mount(G_VOLUME(source));
        const QString path = mount ? mountPath(mount) : QString();
        if (mount)
            g_object_unref(mount);
        emit self->mounted(pending->request, pending->uri, path,
                           path.isEmpty() ? QObject::tr("GVfs gave no local folder for the mount") : QString());
    }

    static void released(GObject *source, GAsyncResult *result, gpointer data, bool ejected) {
        std::unique_ptr<Pending> pending(static_cast<Pending *>(data));
        GError *error = nullptr;
        if (ejected)
            g_mount_eject_with_operation_finish(G_MOUNT(source), result, &error);
        else
            g_mount_unmount_with_operation_finish(G_MOUNT(source), result, &error);
        const QString message = errorText(error);
        if (error)
            g_error_free(error);
        if (Phones *self = pending->phones.data())
            emit self->released(pending->request, pending->uri, message);
    }
    static void ejected(GObject *source, GAsyncResult *result, gpointer data) {
        released(source, result, data, true);
    }
    static void unmounted(GObject *source, GAsyncResult *result, gpointer data) {
        released(source, result, data, false);
    }
};

Phones::Phones(QObject *parent) : QObject(parent) {
    // Qt runs on GLib's main loop on Linux, so the monitor's signals arrive
    // on the UI thread like any other event.
    m_monitor = g_volume_monitor_get();
    for (const char *signal : {"volume-added", "volume-removed", "volume-changed", "mount-added",
                               "mount-removed", "mount-changed"})
        g_signal_connect(m_monitor, signal, G_CALLBACK(PhonesCallbacks::changed), this);
}

Phones::~Phones() {
    if (!m_monitor)
        return;
    g_signal_handlers_disconnect_by_data(m_monitor, this);
    g_object_unref(m_monitor);
}

bool Phones::isPhone(const QString &uri) {
    const QString scheme = QUrl(uri).scheme();
    // GVfs reaches the documents at port 3, and what else a device has to
    // offer at others (or none).
    return scheme == "mtp" || scheme == "gphoto2"
           || (scheme == "afc" && uri.section('/', 2, 2).endsWith(":3"));
}

bool Phones::isDocuments(const QString &folder) {
    const QString prefix = Mounter::root() + "/afc:host=";
    return folder.startsWith(prefix) && folder.endsWith(",port=3") && folder.indexOf('/', prefix.size()) < 0;
}

QHash<QString, QString> Phones::readAppNames(const QString &documents) {
    QHash<QString, QString> names;
    if (!isDocuments(documents))
        return names;
    const QString host = documents.section("host=", 1).section(',', 0, 0);
    GFile *root = g_file_new_for_uri(("afc://" + host + ":3/").toUtf8().constData());
    GFileEnumerator *apps = g_file_enumerate_children(
        root, G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME, G_FILE_QUERY_INFO_NONE,
        nullptr, nullptr);
    g_object_unref(root);
    if (!apps)
        return names;
    while (GFileInfo *info = g_file_enumerator_next_file(apps, nullptr, nullptr)) {
        const QString name = QString::fromUtf8(g_file_info_get_display_name(info)).trimmed();
        // Shown where a folder's name goes, so it can't look like a path.
        if (!name.isEmpty() && !name.contains('/'))
            names.insert(QFile::decodeName(g_file_info_get_name(info)), name);
        g_object_unref(info);
    }
    g_object_unref(apps);
    return keepAppNames(documents, names);
}

QHash<QString, QString> Phones::keepAppNames(const QString &documents, QHash<QString, QString> names) {
    QHash<QString, int> uses;
    for (const QString &name : std::as_const(names))
        ++uses[name];
    names.removeIf([&](const auto &app) { return uses.value(app.value()) > 1; });
    const QMutexLocker lock(&appNamesMutex);
    // An app that's gone, or now shares its name, loses the one it had.
    appNames().removeIf([&](const auto &app) { return app.key().startsWith(documents + '/'); });
    for (auto it = names.cbegin(); it != names.cend(); ++it)
        appNames().insert(documents + '/' + it.key(), it.value());
    return names;
}

QString Phones::appName(const QString &path) {
    const QMutexLocker lock(&appNamesMutex);
    return appNames().value(path);
}

QString Phones::glyph(const QString &uri, const QStringList &icons) {
    // A phone set to PTP (to send photos only) comes as gphoto2 too, but
    // GVfs still gives it a phone's icon.
    const bool phoneIcon = std::any_of(icons.begin(), icons.end(),
                                       [](const QString &icon) { return icon.startsWith("phone"); });
    return QUrl(uri).scheme() == "gphoto2" && !phoneIcon ? QStringLiteral("camera") : QStringLiteral("phone");
}

QList<Phones::Device> Phones::devices() const {
    QList<Device> devices;
    QStringList seen;
    GList *volumes = g_volume_monitor_get_volumes(m_monitor);
    for (GList *l = volumes; l; l = l->next) {
        auto *volume = G_VOLUME(l->data);
        const QString uri = activationUri(volume);
        if (!isPhone(uri))
            continue;
        Device device;
        device.uri = uri;
        device.name = owned(g_volume_get_name(volume));
        device.icons = iconNames(g_volume_get_icon(volume));
        if (GMount *mount = g_volume_get_mount(volume)) {
            device.path = mountPath(mount);
            device.canEject = g_mount_can_eject(mount);
            device.canUnmount = g_mount_can_unmount(mount);
            g_object_unref(mount);
        }
        seen << uri;
        devices << device;
    }
    g_list_free_full(volumes, g_object_unref);

    // A phone mounted from its address (`gio mount mtp://…`) that its volume
    // doesn't claim. The mount it shadows, GVfs's own, is left out: its
    // volume's mount stands for it.
    GList *mounts = g_volume_monitor_get_mounts(m_monitor);
    for (GList *l = mounts; l; l = l->next) {
        auto *mount = G_MOUNT(l->data);
        const QString uri = mountUri(mount);
        if (g_mount_is_shadowed(mount) || !isPhone(uri)
            || std::any_of(seen.begin(), seen.end(), [&](const QString &s) { return sameUri(s, uri); }))
            continue;
        if (GVolume *volume = g_mount_get_volume(mount)) {
            g_object_unref(volume);
            continue;
        }
        Device device;
        device.uri = uri;
        device.name = owned(g_mount_get_name(mount));
        device.icons = iconNames(g_mount_get_icon(mount));
        device.path = mountPath(mount);
        device.canEject = g_mount_can_eject(mount);
        device.canUnmount = g_mount_can_unmount(mount);
        seen << uri;
        devices << device;
    }
    g_list_free_full(mounts, g_object_unref);
    return devices;
}

void Phones::mount(const QString &uri, quint64 request) {
    GVolume *volume = findVolume(m_monitor, uri);
    if (!volume) {
        GMount *mount = findMount(m_monitor, uri);
        const QString path = mount ? mountPath(mount) : QString();
        if (mount)
            g_object_unref(mount);
        // Places prefixes the phone's name.
        emit mounted(request, uri, path, path.isEmpty() ? tr("The drive was changed or removed.") : QString());
        return;
    }
    auto *pending = new Pending(this, uri, request);
    g_signal_connect(pending->operation, "ask-question", G_CALLBACK(PhonesCallbacks::question), pending);
    g_volume_mount(volume, G_MOUNT_MOUNT_NONE, pending->operation, nullptr, PhonesCallbacks::mounted, pending);
    g_object_unref(volume);
}

void Phones::release(const QString &uri, quint64 request) {
    GMount *mount = findMount(m_monitor, uri);
    if (!mount) {
        // Unmounted already, which is what was wanted.
        emit released(request, uri, {});
        return;
    }
    auto *pending = new Pending(this, uri, request);
    if (g_mount_can_eject(mount))
        g_mount_eject_with_operation(mount, G_MOUNT_UNMOUNT_NONE, pending->operation, nullptr,
                                     PhonesCallbacks::ejected, pending);
    else
        g_mount_unmount_with_operation(mount, G_MOUNT_UNMOUNT_NONE, pending->operation, nullptr,
                                       PhonesCallbacks::unmounted, pending);
    g_object_unref(mount);
}
