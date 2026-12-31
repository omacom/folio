#pragma once

#include <QHash>
#include <QObject>
#include <QString>

#include <functional>

typedef struct _GFile GFile;
typedef struct _GMountOperation GMountOperation;

// Mounts other machines (sftp://, smb://, anything GVfs mounts) through GIO,
// the way Nautilus does, so they land under GVfs where every app can see
// them. GVfs asks questions while mounting. Host-key questions are answered
// here with yes when the mount is verified (a plugin such as Tailscale has
// already made sure who's on the other end). Everything else (a password,
// when keys aren't set up; a server's unknown key or certificate) goes to
// the window to put to the user, instead of dying silently as it does under
// `gio mount` with no terminal to ask in.
//
// A Windows share's host on its own (smb://nas) mounts GVfs's browser for
// it, which has no local folder: the folders it shares are listed instead,
// for the window to show as the host's own, each mounted as it's opened.
class Mounter : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool asking READ asking NOTIFY askingChanged)
    Q_PROPERTY(QString prompt READ prompt NOTIFY askingChanged)
    Q_PROPERTY(QString user READ user NOTIFY askingChanged)
    Q_PROPERTY(bool needsDomain READ needsDomain NOTIFY askingChanged)
    Q_PROPERTY(QString domain READ domain NOTIFY askingChanged)
    Q_PROPERTY(bool guestAllowed READ guestAllowed NOTIFY askingChanged)
    Q_PROPERTY(bool canRemember READ canRemember NOTIFY askingChanged)
    // A question's answers, in GVfs's words; empty for a password request.
    Q_PROPERTY(QStringList choices READ choices NOTIFY askingChanged)

public:
    explicit Mounter(QObject *parent = nullptr);
    ~Mounter() override;

    bool busy() const { return m_operation != nullptr || m_listing; }
    bool asking() const { return m_asking; }
    QString prompt() const { return m_prompt; }
    QString user() const { return m_user; }
    bool needsDomain() const { return m_needsDomain; }
    QString domain() const { return m_domain; }
    bool guestAllowed() const { return m_guestAllowed; }
    bool canRemember() const { return m_canRemember; }
    QStringList choices() const { return m_choices; }

    // Mounts the location; `mounted` carries its local GVfs path, or
    // `shared` what a host with no folder of its own shares. A verified
    // location's questions are answered here, with their first choice.
    void mount(const QString &uri, bool verified);

    // Where GVfs keeps its mounts (tests keep theirs in a folder of their
    // own), and the mount `url` is in (its root, where its row is lit):
    // worked out for SFTP, whose mount is named by the URL alone, and known
    // for the rest once mounted; empty otherwise.
    static QString root();
    static void setRoot(const QString &root);
    // The folder of the mount a path under root() is on; empty for a path
    // anywhere else.
    static QString mountOf(const QString &path);
    static QString folderFor(const QString &url);
    // The folder `url` itself opens, inside its mount; empty when unknown.
    static QString destinationFor(const QString &url);
    // Each address mounted this session and the folder GVfs opened for it.
    static QHash<QString, QString> &known();
    // The Windows share a folder under root() is on, as GVfs's folder for
    // its mount says (both in lower case): its host's address (smb://nas/),
    // and its name there. Empty for a folder on any other mount, or none.
    static QString serverOf(const QString &path);
    static QString shareOf(const QString &path);
    // The address of a folder on a Windows share, from the name of GVfs's
    // folder for it alone, so it's known whether or not it's mounted; empty
    // for any other folder.
    static QString shareAddress(const QString &path);
    // Whether `path` is on what `url` names, so a pinned server's row is
    // lit there: for a Windows host on its own, in any of its shares; for a
    // share or a folder, inside it. A share's mount folder says its server
    // and share whoever signed in, so it's read from the path alone, with
    // nothing asked of GVfs.
    Q_INVOKABLE static bool holds(const QString &url, const QString &path);
    // The names of the folders GVfs has its mounts at, under root(). Only
    // the names are read: asking what each is would ask its server, which
    // may have gone.
    static QStringList mounts();
    // Where `url` is mounted already, to go straight there. A Windows
    // share's folder is named for who signed in as well, which its address
    // doesn't say, so it's looked for among GVfs's mounts.
    static QString alreadyAt(const QString &url);
    // The Windows share `url` names, found among `mounts` (the names of the
    // folders under root()), with the folder it names inside the share.
    static QString shareAmong(const QString &url, const QStringList &mounts);
    // The address of a folder on a mount, which is only at its path under
    // root() while it's mounted: the address it was opened by this session,
    // or else what GIO makes of the path. Empty for a folder on no mount.
    static QString addressFor(const QString &path);
    // An address of the folder at `from` as it is of the folder at `to` on
    // the same mount: an address ends as its folder's path on the mount
    // does, and that end is what differs. Empty for one that doesn't.
    static QString addressAt(const QString &address, const QString &from, const QString &to);
    // A folder on a mount has a new name: what was gone into at it, or
    // inside it, this session is known by the address it has now.
    static void renamed(const QString &before, const QString &after);

    // A shared folder a host lists: its name and the address it opens.
    struct Share {
        QString name, uri;
        bool hidden = false;
    };
    // The ones worth listing, by name: not hidden, nor an administrative
    // share (C$, IPC$), whose name ends in $ and which only admins open.
    static QList<Share> offered(QList<Share> shares);
    // The roots of the mounts GVfs has the server at `address` on, going
    // by `mounts` (the names mounts() reads), whichever app mounted them;
    // none while it isn't mounted. A Windows host on its own is on each of
    // its shares that's mounted (GVfs's browser for the host has no
    // folder); a share is on each mount of it, one for each user it's
    // signed in to as when its address names none; any other server is on
    // the mount its address makes. Nothing is asked of GVfs or the server.
    static QStringList serverRoots(const QString &address, const QStringList &mounts);
    // Unmounts what GVfs has at `root`, one of serverRoots()'s; `done`
    // gets GVfs's complaint, or nothing when it went (or had gone
    // already). Not called once `context` is gone.
    static void unmount(const QString &root, QObject *context, std::function<void(const QString &)> done);
    // Looks for `path` on a mount, which waits on its server: GVfs keeps a
    // mount whose server can't be reached any more (another network, a VPN
    // gone), and each look at it then takes seconds. So it's done on a
    // thread of its own, and only an answer that's there at once is had
    // before this returns. `done` gets 0 when it's there, or what's wrong as
    // an errno: ETIMEDOUT when its server isn't answering, as nothing has
    // come for `patience` (tests have less of it), or an error did after
    // seconds and GVfs still has the mount. Not called once `context` is
    // gone.
    static inline int patience = 10000;
    static void look(const QString &path, QObject *context, std::function<void(int)> done);
    // Whether a look at the mount at `root` has had no answer for as long
    // as one is waited for.
    static bool isSilent(const QString &root);
    // Whether what's wrong is with reaching the server, rather than that the
    // folder isn't there.
    static bool isSilence(int problem);
    // How a path is looked for, instead of with stat(): tests have no server
    // to lose. Called on any thread.
    using Looker = std::function<int(const QString &path)>;
    static void setLooker(Looker looker);
    // How a mount is asked for, instead of through GVfs: tests say
    // themselves when it's made.
    using Requester = std::function<void(const QString &url)>;
    static void setRequester(Requester requester);
    // For how many more milliseconds the folder of the mount at `root`
    // isn't to be relied on, the mount having been let go of through
    // unmount() a moment ago: mounted again at once, GVfs's folder for it
    // reads as gone, on and off, for a second or two, and what's listed
    // in it then can come up empty. 0 otherwise.
    static int unsteadyFor(const QString &root);
    // How a mount is let go of, instead of through GVfs: tests, whose
    // mounts are folders of their own, unmount them by their own means.
    using Unmounter = std::function<void(const QString &root, std::function<void(const QString &)> done)>;
    static void setUnmounter(Unmounter unmounter);
    // Calls `changed` when GIO says a mount came, went or changed (a
    // drive's as much as one of GVfs's), until `context` is gone. A mount
    // that goes with a GVfs that's restarted isn't said.
    static void watchMounts(QObject *context, std::function<void()> changed);
    // How GVfs is listened to, instead of through its monitor: tests say
    // when their own mounts change, and no monitor is ever found.
    using Watcher = std::function<void(QObject *context, std::function<void()> changed)>;
    static void setWatcher(Watcher watcher);

    // The user's answer to a password request; remembered for this session,
    // or in the keyring when `remember` is asked for.
    Q_INVOKABLE void providePassword(const QString &user, const QString &password,
                                     const QString &domain = {}, bool remember = false);
    // Connects anonymously when the server allows guest access.
    Q_INVOKABLE void connectAsGuest();
    // The user's answer to a question, by its place among the choices.
    Q_INVOKABLE void choose(int choice);
    // Closes the password request and abandons the mount.
    Q_INVOKABLE void cancel();

signals:
    void askingChanged();
    void mounted(const QString &path);
    // The folders the host at `uri` shares; none, when it shares none.
    void shared(const QString &uri, const QList<Mounter::Share> &shares);
    void failed(const QString &error);

private:
    // GIO's C callbacks, in mounter.cpp.
    friend struct MounterCallbacks;
    friend class PlacesDisksTests;
    void setAsking(bool asking);
    void finish();
    // Lists what the mount at `location` holds: a host's shares.
    void browse(GFile *location);

    GMountOperation *m_operation = nullptr;
    bool m_verified = false;
    QString m_url;
    bool m_asking = false;
    QString m_prompt;
    QString m_user;
    bool m_needsDomain = false;
    QString m_domain;
    bool m_guestAllowed = false;
    bool m_canRemember = false;
    QStringList m_choices;
    bool m_listing = false;
};
