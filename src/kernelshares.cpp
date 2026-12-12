#include "kernelshares.h"

#include "cifs/rules.h"
#include "keyring.h"
#include "mounttable.h"

#include <QFile>
#include <QRegularExpression>
#include <QHash>
#include <QProcess>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QUrl>
#include <fcntl.h>
#include <pwd.h>
#include <unistd.h>

#ifndef FOLIO_CIFS
#define FOLIO_CIFS "/usr/lib/folio/folio-cifs"
#endif

namespace {

// The share an address names, with the account in it: an SMB URL writes a
// domain as "DOMAIN;user".
struct Parsed {
    cifs::Share share;
    QString folder;
    bool valid = false;
};

Parsed parse(const QString &address, const QVariantMap &options = {}) {
    Parsed parsed;
    const QUrl url(address);
    if (url.scheme() != "smb" || url.host().isEmpty())
        return parsed;
    const QStringList parts = url.path(QUrl::FullyDecoded).split('/', Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return parsed;
    parsed.share.host = url.host().toLower().toStdString();
    parsed.share.share = parts.first().toStdString();
    const QString account = url.userName(QUrl::FullyDecoded);
    const qsizetype semicolon = account.indexOf(';');
    parsed.share.user = (semicolon < 0 ? account : account.mid(semicolon + 1)).toStdString();
    parsed.share.domain = (semicolon < 0 ? QString() : account.left(semicolon)).toStdString();
    if (options.contains("version"))
        parsed.share.version = options.value("version").toString().toStdString();
    parsed.share.seal = options.value("seal").toBool();
    parsed.share.channels = qMax(1, options.value("channels", 1).toInt());
    parsed.share.soft = !options.value("hard").toBool();
    // The folder inside the share: "." stays put and ".." goes up, never
    // above the share (QDir::cleanPath keeps a leading "..").
    QStringList folder;
    for (const QString &part : parts.mid(1)) {
        if (part == "..") {
            if (!folder.isEmpty())
                folder.removeLast();
        } else if (part != ".") {
            folder << part;
        }
    }
    parsed.folder = folder.join('/');
    parsed.valid = !cifs::problem(parsed.share);
    return parsed;
}

// `address` signed in to as `user` (none: a guest) in `domain`.
QString signedIn(const QString &address, const QString &user, const QString &domain) {
    QUrl url(address);
    url.setUserName(user.isEmpty() ? QString() : domain.isEmpty() ? user : domain + ";" + user, QUrl::DecodedMode);
    return url.toString(QUrl::FullyEncoded);
}

// The account a share is signed in to, as GVfs keeps its password.
Keyring::Account accountOf(const QString &address) {
    const cifs::Share share = parse(address).share;
    return {QString::fromStdString(share.host), QStringLiteral("smb"), QString::fromStdString(share.user),
            QString::fromStdString(share.domain)};
}

QStringList argumentsFor(const cifs::Share &share) {
    QStringList args{"--host", QString::fromStdString(share.host), "--share", QString::fromStdString(share.share)};
    if (!share.user.empty())
        args << "--user" << QString::fromStdString(share.user);
    if (!share.domain.empty())
        args << "--domain" << QString::fromStdString(share.domain);
    args << "--version" << QString::fromStdString(share.version);
    if (share.seal)
        args << "--seal";
    if (share.channels > 1)
        args << "--channels" << QString::number(share.channels);
    if (!share.soft)
        args << "--hard";
    return args;
}

// Who's running Folio, as the helper will see them.
cifs::Caller me() {
    cifs::Caller caller;
    caller.uid = ::getuid();
    caller.gid = ::getgid();
    if (const struct passwd *account = ::getpwuid(caller.uid)) {
        caller.gid = account->pw_gid;
        caller.name = account->pw_name ? account->pw_name : "";
    }
    return caller;
}

} // namespace

KernelShares::KernelShares(QObject *parent) : QObject(parent) {
    // The mount table says when anything is mounted or unmounted, by a
    // priority event on it.
    m_mountinfo = ::open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    if (m_mountinfo >= 0) {
        m_watch = new QSocketNotifier(m_mountinfo, QSocketNotifier::Exception, this);
        QObject::connect(m_watch, &QSocketNotifier::activated, this, [this] {
            // Read to the end, so the next change is told again.
            char buffer[4096];
            ::lseek(m_mountinfo, 0, SEEK_SET);
            while (::read(m_mountinfo, buffer, sizeof buffer) > 0) {
            }
            emit changed();
        });
    }
}

KernelShares::~KernelShares() {
    delete m_watch;
    if (m_mountinfo >= 0)
        ::close(m_mountinfo);
    if (m_process)
        m_process->kill();
}

QString KernelShares::mountPoint(const QString &address) {
    const Parsed parsed = parse(address);
    return parsed.valid ? QString::fromStdString(cifs::mountPoint(me(), parsed.share)) : QString();
}

QString KernelShares::folderFor(const QString &address) {
    const Parsed parsed = parse(address);
    if (!parsed.valid)
        return {};
    const QString top = QString::fromStdString(cifs::mountPoint(me(), parsed.share));
    return parsed.folder.isEmpty() ? top : top + '/' + parsed.folder;
}

QHash<QString, QByteArray> KernelShares::mountTable(const QString &table) {
    // Each place's type, the mount on top of it.
    QHash<QString, QByteArray> mounts;
    for (const MountEntry &entry : ::mountTable(true, table))
        mounts.insert(entry.root, entry.type);
    return mounts;
}

bool KernelShares::isMounted(const QString &address, const QString &table) {
    const QString where = mountPoint(address);
    if (where.isEmpty())
        return false;
    const QByteArray type = mountTable(table).value(where);
    return type == "cifs" || type == "smb3";
}

bool KernelShares::kept(const QString &address) {
    const QString where = mountPoint(address);
    return !where.isEmpty()
           && QFile::exists("/etc/systemd/system/" + QString::fromStdString(cifs::escapePath(where.toStdString()))
                            + ".automount");
}

int KernelShares::channels(const QString &address, const QString &debugData) {
    const Parsed parsed = parse(address, {});
    if (!parsed.valid)
        return 0;
    QFile file(debugData);
    if (!file.open(QIODevice::ReadOnly))
        return 0;
    // Servers, each with its sessions, each with its extra channels and then
    // its shares: "\\host\share" (the host as mounted, IPv6 in brackets).
    const QString host = QString::fromStdString(parsed.share.host);
    const QString unc = "\\\\" + (host.contains(':') ? '[' + host + ']' : host) + '\\'
                        + QString::fromStdString(parsed.share.share);
    static const QRegularExpression session(QStringLiteral("^(\\d+\\) ConnectionId:|\\t\\d+\\) Address:)"));
    static const QRegularExpression extra(QStringLiteral("^\\tExtra Channels: (\\d+)"));
    static const QRegularExpression share(QStringLiteral("^\\t\\d+\\) (\\S+) "));
    int extras = 0;
    // Read whole: a file in /proc says it's empty.
    for (const QString &line : QString::fromUtf8(file.readAll()).split('\n')) {
        if (session.match(line).hasMatch()) {
            extras = 0;
        } else if (const QRegularExpressionMatch m = extra.match(line); m.hasMatch()) {
            extras = m.captured(1).toInt();
        } else if (const QRegularExpressionMatch m = share.match(line);
                   m.hasMatch() && m.captured(1).compare(unc, Qt::CaseInsensitive) == 0) {
            return extras + 1;
        }
    }
    return 0;
}

bool KernelShares::clientInstalled(const QStringList &folders) {
    return !QStandardPaths::findExecutable(QStringLiteral("mount.cifs"), folders).isEmpty();
}

QStringList KernelShares::arguments(const QString &address, const QVariantMap &options) {
    const Parsed parsed = parse(address, options);
    return parsed.valid ? argumentsFor(parsed.share) : QStringList();
}

void KernelShares::open(const QString &address, const QVariantMap &options) {
    if (busy()) {
        emit failed(tr("Wait for the share being mounted to finish."));
        return;
    }
    const Parsed parsed = parse(address, options);
    if (!parsed.valid) {
        emit failed(tr("%1 can't be mounted with the kernel's SMB client.").arg(address));
        return;
    }
    // Mounted, or kept and so mounted on the way in: straight there.
    if (isMounted(address) || kept(address)) {
        emit mounted(address, folderFor(address));
        return;
    }
    if (!clientInstalled(m_clientFolders)) {
        emit failed(tr("Mounting with the kernel's SMB client needs cifs-utils, which isn't installed."));
        return;
    }
    m_address = address;
    m_options = options;
    emit busyChanged();
    m_retrying = false;
    m_user = QString::fromStdString(parsed.share.user);
    m_domain = QString::fromStdString(parsed.share.domain);
    m_prompt = tr("Sign in to %1 on %2.").arg(QString::fromStdString(parsed.share.share),
                                               QString::fromStdString(parsed.share.host));
    // A password kept for the session, its own or GVfs's for the same
    // account, is used without asking, as GVfs does; it's asked for when
    // there's none, or the server turns it down.
    // An address that names no user finds the one it was kept for, as
    // GVfs does, and signs in as it.
    m_lookup(accountOf(address), this, [this, address](const Keyring::Account &kept, const QString &password) {
        if (m_address != address || m_asking)
            return;
        if (password.isEmpty() || kept.user.isEmpty()) {
            setAsking(true);
            return;
        }
        m_user = kept.user;
        m_domain = kept.domain;
        run("mount", signedIn(address, m_user, m_domain), m_options, password, true);
    });
}

void KernelShares::providePassword(const QString &user, const QString &password, const QString &domain,
                                   bool remember) {
    if (!m_asking)
        return;
    m_user = user.trimmed();
    m_domain = domain.trimmed();
    setAsking(false);
    // The account as typed, over the address's.
    run(remember ? "keep" : "mount", signedIn(m_address, m_user, m_domain), m_options, password, true);
}

void KernelShares::connectAsGuest() {
    if (!m_asking)
        return;
    setAsking(false);
    QUrl url(m_address);
    url.setUserName({});
    run("mount", url.toString(QUrl::FullyEncoded), m_options, {}, true);
}

void KernelShares::cancel() {
    if (!m_asking)
        return;
    setAsking(false);
    finish();
}

void KernelShares::disconnect(const QString &address, const QVariantMap &options) {
    if (busy()) {
        emit failed(tr("Wait for the share being mounted to finish."));
        return;
    }
    if (!isMounted(address) && !kept(address))
        return;
    m_address = address;
    m_options = options;
    emit busyChanged();
    run("unmount", address, options, {}, false);
}

void KernelShares::forget(const QString &address, const QVariantMap &options) {
    if (busy()) {
        emit failed(tr("Wait for the share being mounted to finish."));
        return;
    }
    if (!isMounted(address) && !kept(address))
        return;
    m_address = address;
    m_options = options;
    emit busyChanged();
    run("forget", address, options, {}, false);
}

void KernelShares::run(const QString &command, const QString &address, const QVariantMap &options,
                       const QString &password, bool asked) {
    const QStringList args = arguments(address, options);
    if (args.isEmpty()) {
        emit failed(tr("%1 can't be mounted with the kernel's SMB client.").arg(address));
        finish();
        return;
    }
    // Said before anything is asked, rather than as mount's own failure.
    if ((command == "mount" || command == "keep") && !clientInstalled(m_clientFolders)) {
        emit failed(tr("Mounting with the kernel's SMB client needs cifs-utils, which isn't installed."));
        finish();
        return;
    }
    // A password with a newline in it would end it early.
    if (password.contains('\n')) {
        emit failed(tr("The password can't have a line break in it."));
        finish();
        return;
    }
    auto *process = new QProcess(this);
    m_process = process;
    QObject::connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        process->deleteLater();
        emit failed(tr("pkexec, which mounts shares with the kernel's SMB client, isn't installed."));
        finish();
    });
    QObject::connect(process, &QProcess::finished, this,
                     [this, process, command, address, asked, password](int code, QProcess::ExitStatus status) {
        process->deleteLater();
        const QString said = QString::fromLocal8Bit(process->readAllStandardError()).trimmed();
        if (status == QProcess::NormalExit && code == 0) {
            const QString opened = m_address;
            // Not remembered, it's kept for the session, as GVfs keeps one,
            // so connecting again doesn't ask; Forget Password lets it go.
            if (command == "mount" && !password.isEmpty())
                m_keepForSession(accountOf(address), password);
            finish();
            emit changed();
            if (command == "mount" || command == "keep")
                emit mounted(opened, folderFor(opened));
            return;
        }
        // pkexec: 126 when the request was dismissed, 127 when it was refused.
        if (code == 126 || code == 127) {
            emit failed(code == 126 ? tr("Mounting the share was cancelled.") : tr("Mounting the share wasn't allowed."));
            finish();
            return;
        }
        // mount.cifs's error 13: the user or password was turned down.
        if (asked && said.contains("error(13)")) {
            m_retrying = true;
            setAsking(true);
            return;
        }
        const QString last = said.section('\n', -1).remove(QStringLiteral("folio-cifs: "));
        emit failed(command == "unmount" || command == "forget"
                        ? tr("Couldn't disconnect %1: %2").arg(address, last)
                        : tr("Couldn't mount %1: %2").arg(address, last));
        finish();
    });
    process->start(m_pkexec, QStringList{QStringLiteral(FOLIO_CIFS), command} + args);
    if (command == "mount" || command == "keep")
        process->write((password + "\n").toUtf8());
    process->closeWriteChannel();
}

void KernelShares::setAsking(bool asking) {
    m_asking = asking;
    emit askingChanged();
}

void KernelShares::finish() {
    m_address.clear();
    m_options.clear();
    m_retrying = false;
    emit busyChanged();
}
