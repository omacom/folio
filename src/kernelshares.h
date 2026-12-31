#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <functional>

#include "keyring.h"

class QProcess;
class QSocketNotifier;

// Windows and Samba shares mounted with the kernel's SMB client rather than
// GVfs: quicker, above all over a VPN, and a real folder every program
// sees. Mounting takes root, so it's done by folio-cifs through pkexec
// (polkit asks who may); here the share is asked for, its password put to
// the user in the window as GVfs's are, and its folder followed.
//
// A share is an smb:// address and its `options`: {version, seal,
// channels, hard}, as Connect to Server sets them. Kept with its password,
// it's mounted on first use from boot on, by systemd; otherwise it's
// mounted when connected to, until it's disconnected or the machine stops.
//
// The sign-in prompt is MountPrompt, which reads the same properties from
// this as from GVfs's Mounter.
class KernelShares : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool asking READ asking NOTIFY askingChanged)
    Q_PROPERTY(QString prompt READ prompt NOTIFY askingChanged)
    Q_PROPERTY(QString user READ user NOTIFY askingChanged)
    Q_PROPERTY(bool retrying READ retrying NOTIFY askingChanged)
    Q_PROPERTY(bool needsDomain READ needsDomain CONSTANT)
    Q_PROPERTY(QString domain READ domain NOTIFY askingChanged)
    Q_PROPERTY(bool guestAllowed READ guestAllowed CONSTANT)
    Q_PROPERTY(bool canRemember READ canRemember CONSTANT)
    Q_PROPERTY(QStringList choices READ choices CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)

public:
    explicit KernelShares(QObject *parent = nullptr);
    ~KernelShares() override;

    bool asking() const { return m_asking; }
    QString prompt() const { return m_prompt; }
    QString user() const { return m_user; }
    bool retrying() const { return m_retrying; }
    bool needsDomain() const { return true; }
    QString domain() const { return m_domain; }
    bool guestAllowed() const { return true; }
    bool canRemember() const { return true; }
    QStringList choices() const { return {}; }
    bool busy() const { return !m_address.isEmpty(); }

    // Where the share `address` names is mounted, mounted or not; empty for
    // an address that isn't one (smb://[domain;][user@]host/share[/folder]).
    static QString mountPoint(const QString &address);
    // The folder `address` opens, inside it.
    static QString folderFor(const QString &address);
    // Whether it's mounted now, and whether it's kept (mounted on first use
    // from boot on, its password with the system).
    // What's mounted where, and its filesystem's type, from a mount table
    // as the kernel writes it.
    static QHash<QString, QByteArray> mountTable(const QString &table = QStringLiteral("/proc/self/mountinfo"));
    // `table`, the mount table read: another for tests.
    static bool isMounted(const QString &address, const QString &table = QStringLiteral("/proc/self/mountinfo"));
    static bool kept(const QString &address);
    // How many connections the share's session got from the server, as the
    // kernel's client says (one, and one more per extra channel); 0 when it
    // isn't there.
    static int channels(const QString &address,
                        const QString &debugData = QStringLiteral("/proc/fs/cifs/DebugData"));
    // What folio-cifs is given for `address` and `options` (its share
    // options, not the command or a password); empty when it isn't one.
    // Static, for tests.
    static QStringList arguments(const QString &address, const QVariantMap &options);
    // Whether mount.cifs, from cifs-utils, is there to mount with: it finds
    // the server and hands the kernel the password. Folders to look in, for
    // tests.
    static bool clientInstalled(const QStringList &folders = {"/usr/bin", "/usr/sbin", "/sbin"});

    // Opens the share: at once when it's mounted or kept, otherwise with the
    // password kept for the session, or after asking for it. `mounted` or
    // `failed` says how it went.
    void open(const QString &address, const QVariantMap &options);
    // Unmounts it (a kept one stays kept, mounted again on next use), or
    // forgets it: no longer kept, its password gone, and unmounted.
    void disconnect(const QString &address, const QVariantMap &options);
    void forget(const QString &address, const QVariantMap &options);

    Q_INVOKABLE void providePassword(const QString &user, const QString &password, const QString &domain = {},
                                     bool remember = false);
    Q_INVOKABLE void connectAsGuest();
    Q_INVOKABLE void choose(int) {}
    Q_INVOKABLE void cancel();

signals:
    void askingChanged();
    void busyChanged();
    // `address` is mounted, and `folder` is the folder it opens.
    void mounted(const QString &address, const QString &folder);
    void failed(const QString &message);
    // Something was mounted or unmounted, here or by anything else.
    void changed();

private:
    friend class ThemeChooserTests;
    friend class CifsTests;
    void setAsking(bool asking);
    void run(const QString &command, const QString &address, const QVariantMap &options, const QString &password,
             bool asked);
    void finish();

    QString m_address;
    QVariantMap m_options;
    bool m_asking = false;
    bool m_retrying = false;
    QString m_prompt, m_user, m_domain;
    QPointer<QProcess> m_process;
    int m_mountinfo = -1;
    // The keyring, pkexec and where mount.cifs is looked for: others in tests.
    std::function<void(const Keyring::Account &, QObject *,
                       std::function<void(const Keyring::Account &, const QString &)>)>
        m_lookup = Keyring::lookup;
    std::function<void(const Keyring::Account &, const QString &)> m_keepForSession = Keyring::keepForSession;
    QString m_pkexec = QStringLiteral("pkexec");
    QStringList m_clientFolders = {"/usr/bin", "/usr/sbin", "/sbin"};
    QSocketNotifier *m_watch = nullptr;
};
