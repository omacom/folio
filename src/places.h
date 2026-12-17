#pragma once

#include <QFutureWatcher>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>



struct Disk;

struct FolioBookmark {
    QString uri;
    QString localPath;
    QString label;
};

// The sidebar's own rows: the user's places, pinned folders, views and
// drives (plugins add the rest). Each list is small, so it is handed to QML
// as plain maps rather than a model.
class Places : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString home READ home CONSTANT)
    Q_PROPERTY(QVariantList places READ places NOTIFY changed)
    Q_PROPERTY(QVariantList pinned READ pinned NOTIFY changed)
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
    // Locks an unlocked LUKS cleartext volume (and unmounts it first if mounted),
    // then forgets any remembered session passphrase for the disk.
    Q_INVOKABLE void lock(const QString &path, const QString &identity,
                          const QString &filesystem = {}, const QString &volume = {},
                          const QString &expectedVolumeKey = {});
    // Whatever shows a folder on the drive mounted at `root` leaves it,
    // before the drive is let go of or changed.
    Q_INVOKABLE void leave(const QString &root);
    // Mounts the drive that's listed but not mounted yet (its row's "volume",
    // its udisks filesystem object path). Off the UI thread, through UDisks,
    // which asks polkit for a password when the drive needs one; `mounted`
    // says where it landed, `failed` why it couldn't.
    Q_INVOKABLE void mount(const QString &volume, const QString &expectedIdentity = {},
                           const QString &expectedVolumeKey = {});
    // Unlocks a locked encrypted volume with `passphrase`, then mounts its
    // cleartext filesystem. Off the UI thread, through UDisks.
    // rememberMode: 0 = forget, 1 = session, 2 = forever.
    Q_INVOKABLE void unlockAndMount(const QString &volume, const QString &expectedIdentity = {},
                                    const QString &expectedVolumeKey = {}, const QString &passphrase = {},
                                    int rememberMode = 0);
    // Tries a saved/session passphrase; emits unlockPasswordNeeded if none is available.
    // Returns true when a password prompt was requested.
    Q_INVOKABLE bool requestUnlock(const QString &volume, const QString &expectedIdentity = {},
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
        qint64 size = 0;
        bool encrypted = false;
        bool locked = false;
        QString identity;
        QString diskName;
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
    // No saved passphrase is available for this locked encrypted volume.
    void unlockPasswordNeeded(const QString &volume, const QString &identity,
                              const QString &volumeKey, const QString &name);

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
    QVariantList m_places, m_pinned, m_views, m_devices;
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
    // Session-only LUKS passphrases (rememberMode==1), keyed by volume key/identity.
    QHash<QString, QString> m_sessionPassphrases;
};
