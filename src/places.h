#pragma once

#include <QFutureWatcher>
#include <QHash>
#include <QList>
#include <QJSValue>
#include <functional>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>

#include "kernelshares.h"
#include "remotemounts.h"

struct Disk;

struct FolioBookmark {
    QString uri;
    QString localPath;
    QString label;
    // A Windows or Samba share mounted with the kernel's SMB client: its
    // options (KernelShares). Empty for everything else.
    QVariantMap kernel;
};

// The sidebar's own rows: the user's places, pinned folders, views and
// drives (plugins add the rest). Each list is small, so it is handed to QML
// as plain maps rather than a model.
class Places : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString home READ home CONSTANT)
    Q_PROPERTY(QVariantList places READ places NOTIFY changed)
    Q_PROPERTY(QVariantList pinned READ pinned NOTIFY changed)
    // Other machines' folders kept in the sidebar: each {name, address,
    // kind, host, icon} and, while it's mounted, `mount`, the mount's own
    // folder, and `path`, the folder the address opens in it.
    Q_PROPERTY(QVariantList network READ network NOTIFY changed)
    Q_PROPERTY(QVariantList views READ views NOTIFY changed)
    Q_PROPERTY(QVariantList devices READ devices NOTIFY changed)
    Q_PROPERTY(QVariantMap mounting READ mounting NOTIFY mountingChanged)

public:
    // `home` is overridable for tests; the real home also consults the XDG
    // user-dirs, so renamed or translated folders are found.
    explicit Places(const QString &home = {}, QObject *parent = nullptr);

    QString home() const { return m_home; }
    QVariantList places() const { return m_places; }
    QVariantList pinned() const { return m_pinned; }
    QVariantList network() const { return m_network; }
    QVariantList views() const { return m_views; }
    QVariantList devices() const { return m_devices; }
    QVariantMap mounting() const;

    Q_INVOKABLE void refresh();

    // Pins live in Folio's own JSON bookmark file. On first use, existing GTK
    // bookmarks are imported without changing the source. Returns an empty
    // string, or why it couldn't be pinned. Unpinning emits `failed` if Folio's
    // bookmark file couldn't be saved.
    Q_INVOKABLE QString pin(const QString &path);
    Q_INVOKABLE void unpin(const QString &path);
    Q_INVOKABLE bool isPinned(const QString &path) const;
    // Moves a pin to the row occupied by another pin.
    Q_INVOKABLE bool movePin(const QString &path, const QString &destination);

    // Servers live in the same bookmark file as pins, as the remote
    // addresses Nautilus and the GTK file dialogs keep there. One connected
    // to by address is kept once it's mounted (`name` empty for its own);
    // keeping it again changes nothing but a name given, or, for a share
    // mounted with the kernel's SMB client, its `kernel` options. Saving
    // failing says so (failed).
    Q_INVOKABLE void keepServer(const QString &address, const QString &name = {},
                                const QVariantMap &kernel = QVariantMap());
    // Changes a kept server's address, name or kernel options (none: it's
    // mounted through GVfs), where it is in the list.
    Q_INVOKABLE void editServer(const QString &address, const QString &newAddress, const QString &name,
                                const QVariantMap &kernel = QVariantMap());
    // Whatever shows a folder on it leaves, and it's unmounted; a password
    // kept in the keyring stays, so connecting again doesn't ask.
    // `then`, a function, is called once it's let go of (or wasn't
    // mounted), whether or not it would unmount.
    Q_INVOKABLE void disconnectServer(const QString &address, const QJSValue &then = QJSValue());
    // Disconnects it and forgets the passwords kept for it, so the next
    // time asks again. `then` as for disconnectServer.
    Q_INVOKABLE void forgetServerPassword(const QString &address, const QJSValue &then = QJSValue());
    // Whether two addresses sign in with the same passwords: GVfs keeps
    // them by host and kind of server, whatever the folder.
    Q_INVOKABLE static bool sameSignIn(const QString &a, const QString &b);
    // Forgets its password, then takes it out of the sidebar.
    Q_INVOKABLE void removeServer(const QString &address);
    // A server's name in the sidebar, from its address alone: the last
    // folder in it, or else its host.
    static QString serverName(const QString &address);

    // Home's folders can be left out of its section (Hide in the sidebar's
    // menu) and put back (Show in Home in the folder's own menu, in home).
    // Kept by name in ~/.config/folio/hidden-in-home, a JSON array.
    Q_INVOKABLE void hideFromHome(const QString &path);
    Q_INVOKABLE void showInHome(const QString &path);
    Q_INVOKABLE bool hiddenFromHome(const QString &path) const;
    // A folder renamed: its pin (and pins under it), or its place among those
    // hidden from Home, follows it to its new name. Saving either failing says
    // so (failed).
    Q_INVOKABLE void renamed(const QString &from, const QString &to);

    // Lets go of the drive at `path`: ejects it when it can be (so a stick
    // or card is safe to pull out), otherwise unmounts it. Off the UI
    // thread, through UDisks; `failed` says why when it can't.
    Q_INVOKABLE void eject(const QString &path, const QString &expectedIdentity);
    // Whatever shows a folder on the drive mounted at `root` leaves it,
    // before the drive is let go of or changed.
    Q_INVOKABLE void leave(const QString &root);
    // Mounts the drive that's listed but not mounted yet (its row's "volume",
    // its udisks filesystem object path). Off the UI thread, through UDisks,
    // which asks polkit for a password when the drive needs one; `mounted`
    // says where it landed, `failed` why it couldn't.
    Q_INVOKABLE void mount(const QString &volume, const QString &expectedIdentity = {},
                           const QString &expectedVolumeKey = {});

    struct Mount {
        Mount() = default;
        Mount(QString rootPath, QString devicePath, QString filesystemType, QString displayLabel)
            : root(std::move(rootPath)), device(std::move(devicePath)), type(std::move(filesystemType)),
              label(std::move(displayLabel)) {}

        QString root;
        QString device;
        QString type;
        QString label;
        // What UDisks can do with it and the bytes left on it for the user;
        // -1 when that isn't known.
        bool canEject = false;
        bool canUnmount = false;
        qint64 free = -1;
        QString identity;
        QString disk;
        QString filesystem;
        QString volumeKey;
        QStringList mounts;
    };
    // Combines UDisks disks with mounted filesystem details (free space, type,
    // device path), skipping system and ignored disks/partitions while keeping
    // eligible unmatched local block mounts (such as LVM volumes) navigable.
    static QList<Mount> mountsForDisks(const QList<Disk> &disks, const QList<Mount> &mounted,
                                       const QString &systemDevice = {});
    // The physical drives among the mounts, one entry per partition:
    // removable and extra internal disks, never the system's own partitions.
    // Mounted drives say how they're let go of ("release": "eject", "unmount",
    // or empty when they can't be) and how much is free; unmounted filesystems
    // follow with an empty path, no release, and their UDisks "volume" to mount.
    static QVariantList physicalDrives(const QList<Mount> &mounts);

signals:
    void changed();
    // A drive is about to be let go of: whatever shows a folder on it
    // leaves, so Folio itself doesn't keep it busy.
    void releasing(const QString &root);
    void failed(const QString &message);
    void mountingChanged();
    // The drive on `volume` (with `identity` and `volumeKey`) finished mounting:
    // `root` is where it landed, or empty if mounting didn't complete with a mount point.
    void mounted(const QString &volume, const QString &root, const QString &identity,
                 const QString &volumeKey);

private:
    friend class PlacesDisksTests;
    void refreshPlaces();
    void refreshDevices();
    // Every mount and its free space, read off the UI thread: reading them
    // asks each filesystem, and a network one (an NFS or SMB server that's
    // gone away) can take its time answering, or never answer.
    static QList<Mount> readMounts();
    void mountsRead();
    void refreshPinned();
    void refreshNetwork();
    // Unmounts a server, forgetting its password too when `forget`.
    void letGo(const QString &address, bool forget, std::function<void(bool)> then = {});
    QString bookmarksPath() const;
    QString legacyBookmarksPath() const;
    QString configPath() const;
    QString hiddenPath() const;
    QStringList readHidden() const;
    bool writeHidden(const QStringList &names);
    QList<FolioBookmark> readBookmarks(bool *ok = nullptr, bool *fromLegacy = nullptr) const;
    bool writeBookmarks(const QList<FolioBookmark> &bookmarks);
    QString userDirectory(int location, const QString &fallback) const;

    QString m_home;
    bool m_realHome;
    QVariantList m_places, m_pinned, m_network, m_views, m_devices;
    RemoteMounts m_remote;
    // Shares mounted with the kernel's SMB client: disconnected and
    // forgotten through it, and their mounting followed.
    KernelShares m_kernel;
    void letGoOfKernel(const QString &address, const QVariantMap &kernel, bool forget, std::function<void(bool)> then);
    bool m_bookmarkImportFailureReported = false;
    // The names of home's folders left out of its section.
    QStringList m_hidden;
    QTimer m_poll;
    QFutureWatcher<QList<Mount>> m_mounts;
    // Another refresh was asked for while one was reading.
    bool m_rereadMounts = false;
    QSet<QString> m_releasingRoots;
    // Drives with a release in flight, so sibling partition rows of the
    // same disk can't start a second one while the first is pending.
    QSet<QString> m_releasingIdentities;
    // Unmounted filesystems (block object path -> {disk identity, volume key})
    // whose mount is currently in flight, so repeat clicks don't stack.
    struct MountingEntry {
        QString identity;
        QString volumeKey;
    };
    QHash<QString, MountingEntry> m_mounting;
};
