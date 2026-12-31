// folio-cifs's rules: what the helper that mounts shares as root accepts,
// and what it builds from it. The helper itself needs root and a server;
// everything it decides is here.

#include "../src/cifs/process.h"
#include "../src/cifs/rules.h"
#include "../src/kernelshares.h"
#include "../src/keyring.h"
#include "../src/mounttable.h"

#include <QElapsedTimer>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QtTest>
#include <csignal>
#include <cerrno>
#include <pwd.h>
#include <unistd.h>

namespace {

cifs::Share share(const std::string &host = "nas.local", const std::string &name = "Projects")
{
    cifs::Share s;
    s.host = host;
    s.share = name;
    s.user = "me";
    return s;
}

QString text(const std::string &s) { return QString::fromStdString(s); }

const cifs::Caller me{1000, 1000, "miguel"};

} // namespace

class CifsTests : public QObject {
    Q_OBJECT

private slots:
    void sharesAreCheckedBeforeAnythingIsDone()
    {
        QVERIFY(!cifs::problem(share()));
        QVERIFY(!cifs::problem(share("192.168.200.200", "contas 2026")));
        QVERIFY(!cifs::problem(share("fe80::1", "x")));
        QVERIFY(!cifs::problem(share("file-server", "Média")));
        // Nothing that could lead elsewhere, or split an option or a line.
        for (const char *host : {"", "-nas", "nas-", "a..b", "nas/x", "nas share", "nas,uid=0", "nas\nx"})
            QVERIFY2(cifs::problem(share(host)), host);
        // Nor a space at either end, which a unit's line would lose.
        for (const char *name : {"", ".", "..", "a/b", "a\\b", "a,b", "a\"b", "50%", "a\nb", "a\x7f", " data", "data "})
            QVERIFY2(cifs::problem(share("nas", name)), name);
        cifs::Share s = share();
        s.user = "me,uid=0";
        QVERIFY(cifs::problem(s));
        s.user = "me\npassword=x";
        QVERIFY(cifs::problem(s));
        s = share();
        s.domain = "CORP=1";
        QVERIFY(cifs::problem(s));
        s = share();
        s.version = "1.0";
        QVERIFY(cifs::problem(s));
        s.version = "2.1";
        s.seal = true;
        QVERIFY(cifs::problem(s));
        s = share();
        s.channels = 17;
        QVERIFY(cifs::problem(s));
    }

    void onlyItsOwnOptionsAreTaken()
    {
        std::string why;
        auto parsed = cifs::parse({"--host", "nas", "--share", "data", "--user", "me", "--domain", "CORP",
                                   "--version", "3.0", "--seal", "--channels", "4", "--hard"}, &why);
        QVERIFY2(parsed, why.c_str());
        QCOMPARE(text(parsed->host), QString("nas"));
        QCOMPARE(text(parsed->domain), QString("CORP"));
        QCOMPARE(text(parsed->version), QString("3.0"));
        QVERIFY(parsed->seal && !parsed->soft);
        QCOMPARE(parsed->channels, 4);
        // A server's name in any case is one folder.
        parsed = cifs::parse({"--host", "NAS.Local", "--share", "data"}, &why);
        QVERIFY(parsed && parsed->host == "nas.local");
        // Defaults: SMB 3.1.1, no encryption, one channel, soft.
        parsed = cifs::parse({"--host", "nas", "--share", "data"}, &why);
        QVERIFY(parsed && parsed->version == "3.1.1" && !parsed->seal && parsed->channels == 1 && parsed->soft);
        // Anything else is refused: a mount point, raw options, a user to act for.
        for (const std::vector<std::string> &args :
             std::vector<std::vector<std::string>>{{"--host", "nas", "--share", "data", "--options", "uid=0"},
                                                   {"--host", "nas", "--share", "data", "--where", "/etc"},
                                                   {"--host", "nas", "--share", "data", "--uid", "0"},
                                                   {"--host", "nas", "--share", "data", "--channels", "x"},
                                                   {"--host", "nas", "--share", "data", "--channels", "-1"},
                                                   {"--host", "nas", "--share"},
                                                   {"--share", "data"}}) {
            QVERIFY(!cifs::parse(args, &why));
            QVERIFY(!why.empty());
        }
    }

    void sharesGoUnderTheCallersOwnFolder()
    {
        QCOMPARE(text(cifs::userFolder(me)), QString("/mnt/network/cifs-kernel/miguel"));
        QCOMPARE(text(cifs::mountPoint(me, share())), QString("/mnt/network/cifs-kernel/miguel/nas.local:Projects"));
        QCOMPARE(text(cifs::mountPoint(me, share("192.168.1.2", "contas 2026"))),
                 QString("/mnt/network/cifs-kernel/miguel/192.168.1.2:contas 2026"));
        // An IPv6 address's colons, kept apart from the share's.
        QCOMPARE(text(cifs::mountPoint(me, share("fe80::1", "x"))), QString("/mnt/network/cifs-kernel/miguel/[fe80::1]:x"));
        // A name that would lead elsewhere names no folder.
        QVERIFY(!cifs::problem(me));
        QVERIFY(!cifs::problem(cifs::Caller{1001, 1001, "ana.silva"}));
        QVERIFY(!cifs::problem(cifs::Caller{1002, 1002, "host$"}));
        for (const char *name : {"", ".", "..", "a/b", "-x", "a b", "a$b", "a\nb"})
            QVERIFY2(cifs::problem(cifs::Caller{1003, 1003, name}), name);
        QCOMPARE(text(cifs::source(share())), QString("//nas.local/Projects"));
        QCOMPARE(text(cifs::source(share("fe80::1", "x"))), QString("//[fe80::1]/x"));
    }

    void optionsMakeTheCallerTheOwnerAndNothingMore()
    {
        cifs::Share s = share();
        const QString plain = text(cifs::options(me, s, "/run/c"));
        QVERIFY(plain.startsWith("credentials=/run/c,"));
        for (const char *option : {"uid=1000", "forceuid", "gid=1000", "forcegid", "nosuid", "nodev", "vers=3.1.1", "soft",
                                   "echo_interval=10", "file_mode=0600", "dir_mode=0700"})
            QVERIFY2(plain.split(',').contains(option), option);
        QVERIFY(!plain.contains("seal") && !plain.contains("multichannel") && !plain.contains("guest"));
        s.seal = true;
        s.channels = 4;
        s.soft = false;
        s.version = "default";
        const QString chosen = text(cifs::options(cifs::Caller{1000, 100, "miguel"}, s, "/run/c"));
        for (const char *option : {"seal", "multichannel", "max_channels=4", "hard", "gid=100"})
            QVERIFY2(chosen.split(',').contains(option), option);
        QVERIFY(!chosen.contains("vers="));
        // A guest reads no credentials.
        s.user.clear();
        QVERIFY(text(cifs::options(me, s, "/run/c")).startsWith("guest,"));
        QCOMPARE(text(cifs::credentials(s, "x")), QString());
    }

    void credentialsHoldTheAccount()
    {
        cifs::Share s = share();
        s.domain = "CORP";
        QCOMPARE(text(cifs::credentials(s, "p@ss word")), QString("username=me\npassword=p@ss word\ndomain=CORP\n"));
        // Kept with root, one file per share, a name with nothing to escape.
        const QString path = text(cifs::credentialsPath(me, s));
        QVERIFY(path.startsWith("/etc/folio-cifs/1000/") && path.endsWith(".cred"));
        QCOMPARE(text(cifs::credentialsPath(me, share())), path);
        QVERIFY(text(cifs::credentialsPath(me, share("nas.local", "Other"))) != path);
        QVERIFY(text(cifs::credentialsPath(cifs::Caller{1001, 1001, "ana"}, s)) != path);
    }

    void unitsAreNamedAsSystemdNamesThem()
    {
        const QString tool = QStandardPaths::findExecutable("systemd-escape");
        if (tool.isEmpty())
            QSKIP("systemd-escape isn't installed");
        for (const char *path : {"/mnt/network/cifs-kernel/miguel/nas.local:Projects",
                                 "/mnt/network/cifs-kernel/miguel/192.168.1.2:contas 2026",
                                 "/mnt/network/cifs-kernel/miguel/[fe80::1]:x", "/mnt/network/cifs-kernel/miguel/nas:Média",
                                 "/mnt/network/cifs-kernel/ana.silva/nas:.hidden", "/mnt/network/cifs-kernel/host$/nas:a-b_c"}) {
            QProcess escape;
            escape.start(tool, {"--path", QString::fromUtf8(path)});
            QVERIFY(escape.waitForFinished());
            QCOMPARE(text(cifs::escapePath(path)), QString::fromUtf8(escape.readAllStandardOutput()).trimmed());
        }
    }

    void keptSharesMountOnFirstUse()
    {
        cifs::Share s = share("nas.local", "contas 2026");
        const QString mount = text(cifs::mountUnit(me, s));
        QVERIFY(mount.contains("\nWhat=//nas.local/contas 2026\n"));
        QVERIFY(mount.contains("\nWhere=/mnt/network/cifs-kernel/miguel/nas.local:contas 2026\n"));
        QVERIFY(mount.contains("\nType=cifs\n"));
        QVERIFY(mount.contains("credentials=" + text(cifs::credentialsPath(me, s)) + ","));
        QVERIFY(mount.contains(",_netdev\n"));
        QVERIFY(mount.contains("After=network-online.target"));
        // Given up on, a server that isn't there, as a direct mount is.
        QVERIFY(mount.contains("\nTimeoutSec=" + QString::number(cifs::mountSeconds) + "\n"));
        const QString automount = text(cifs::automountUnit(me, s));
        QVERIFY(automount.contains("\nWhere=/mnt/network/cifs-kernel/miguel/nas.local:contas 2026\n"));
        QVERIFY(automount.contains("WantedBy=multi-user.target"));
        // Nothing systemd would read as a specifier.
        QVERIFY(!mount.contains('%') && !automount.contains('%'));
    }

    void theHelperReadsTheMountTable()
    {
        const std::string where = "/mnt/network/cifs-kernel/miguel/nas:My Photos";
        const std::string root = "24 1 0:22 / / rw - btrfs /dev/x rw\n";
        const std::string autofs = "90 33 0:50 / /mnt/network/cifs-kernel/miguel/nas:My\\040Photos rw shared:1 - autofs systemd-1 rw\n";
        const std::string share = "91 90 0:51 / /mnt/network/cifs-kernel/miguel/nas:My\\040Photos rw shared:2 - cifs //nas/My\\040Photos rw\n";
        // A kept share's automount, waiting: not mounted.
        QVERIFY(!cifs::sharedMountAt(root + autofs, where));
        // Mounted on top of it, or on its own: mounted.
        QVERIFY(cifs::sharedMountAt(root + autofs + share, where));
        QVERIFY(cifs::sharedMountAt(share, where));
        // Some other folder, or nothing.
        QVERIFY(!cifs::sharedMountAt(root + share, "/mnt/network/cifs-kernel/miguel/nas:My"));
        QVERIFY(!cifs::sharedMountAt("", where));
        // A line cut short.
        QVERIFY(!cifs::sharedMountAt("91 90 0:51 / " + where, where));
    }

    void theHelperStopsAMountThatWaitsTooLong()
    {
        // As it would a mount.cifs held up by a server that isn't there:
        // stopped when its time is up, with what it started.
        QTemporaryDir dir;
        const QString started = dir.filePath("started");
        QElapsedTimer clock;
        clock.start();
        QCOMPARE(cifs::run({"/usr/bin/sh", "-c", ("sleep 30 & echo $! > '" + started + "'; wait").toStdString()}, 1),
                 cifs::timedOut);
        QVERIFY(clock.elapsed() < 5000);
        // Within it, its own answer.
        QCOMPARE(cifs::run({"/usr/bin/sh", "-c", "exit 3"}, 5), 3);
        QCOMPARE(cifs::run({"/usr/bin/true"}), 0);
        QCOMPARE(cifs::run({"/nonexistent/program"}), 127);
        // The sleep it started went with it.
        QFile pidFile(started);
        QVERIFY(pidFile.open(QIODevice::ReadOnly));
        const pid_t sleeper = pidFile.readAll().trimmed().toInt();
        QVERIFY(sleeper > 0);
        // Gone, or dead and waiting to be reaped: in a container whose first
        // process doesn't reap, what it leaves stays a zombie.
        const auto gone = [sleeper] {
            if (::kill(sleeper, 0) != 0 && errno == ESRCH)
                return true;
            QFile stat(QStringLiteral("/proc/%1/stat").arg(sleeper));
            if (!stat.open(QIODevice::ReadOnly))
                return true;
            const QByteArray line = stat.readAll();
            return line.mid(line.lastIndexOf(')') + 2, 1) == "Z";
        };
        QTRY_VERIFY(gone());
    }

    void folioReadsTheChannelsTheServerGave()
    {
        QTemporaryDir dir;
        const QString data = dir.filePath("DebugData");
        QFile file(data);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("Servers: \n"
                   "1) ConnectionId: 0x14e0 Hostname: 192.168.200.200 \n"
                   "\tSessions: \n"
                   "\t1) Address: 192.168.200.200 Uses: 1 Capability: 0x30004f\tSession Status: 1 \n"
                   "\tShares: \n"
                   "\t0) IPC: \\\\192.168.200.200\\IPC$ Mounts: 1 DevInfo: 0x0 Attributes: 0x0\n"
                   "\t1) \\\\192.168.200.200\\office Mounts: 1 DevInfo: 0x20 Attributes: 0x1006f\n"
                   "2) ConnectionId: 0x2f Hostname: nas \n"
                   "\tSessions: \n"
                   "\t1) Address: 192.168.200.128 Uses: 1 Capability: 0x30006f\tSession Status: 1 \n"
                   "\tExtra Channels: 15 \n"
                   "\t\tChannel: 2 ConnectionId: 0x30\n"
                   "\tShares: \n"
                   "\t1) \\\\nas\\Media Mounts: 1 DevInfo: 0x20 Attributes: 0x1006f\n");
        file.close();
        // Extra channels count with the first; none, just the first.
        QCOMPARE(KernelShares::channels("smb://NAS/media", data), 16);
        QCOMPARE(KernelShares::channels("smb://192.168.200.200/office/Photos", data), 1);
        // The first server's count isn't the second's, nor a share not there.
        QCOMPARE(KernelShares::channels("smb://nas/other", data), 0);
        QCOMPARE(KernelShares::channels("smb://nas/media", dir.filePath("missing")), 0);
    }

    // Folio's side: what it reads from an address and hands the helper.
    void foliotakesTheShareFromItsAddress()
    {
        const QString user = QString::fromLocal8Bit(::getpwuid(::getuid())->pw_name);
        const QString top = "/mnt/network/cifs-kernel/" + user + "/nas.local:Projects";
        QCOMPARE(KernelShares::mountPoint("smb://NAS.local/Projects/2026/q1"), top);
        QCOMPARE(KernelShares::folderFor("smb://nas.local/Projects/2026/q1"), top + "/2026/q1");
        QCOMPARE(KernelShares::folderFor("smb://nas.local/Projects/"), top);
        // ".." in the folder stays inside the share.
        QCOMPARE(KernelShares::folderFor("smb://nas.local/Projects/../../etc"), top + "/etc");
        QCOMPARE(KernelShares::folderFor("smb://nas.local/Projects/a/./b/../c"), top + "/a/c");
        // Not a share: no server, no share, another scheme, or a name the helper refuses.
        for (const char *address : {"smb://nas.local", "smb://nas.local/", "sftp://nas.local/x", "smb:///x",
                                    "smb://nas.local/a%2Cb"})
            QVERIFY2(KernelShares::mountPoint(address).isEmpty(), address);
    }

    void folioHandsTheHelperOnlyTheShareAndItsOptions()
    {
        QCOMPARE(KernelShares::arguments("smb://CORP;me@nas.local/data/x", {}),
                 QStringList({"--host", "nas.local", "--share", "data", "--user", "me", "--domain", "CORP",
                              "--version", "3.1.1"}));
        QCOMPARE(KernelShares::arguments("smb://nas/data", {{"version", "3.0"}, {"seal", true}, {"channels", 4},
                                                            {"hard", true}}),
                 QStringList({"--host", "nas", "--share", "data", "--version", "3.0", "--seal", "--channels", "4",
                              "--hard"}));
        // Options the helper would refuse make nothing to run.
        QVERIFY(KernelShares::arguments("smb://nas/data", {{"version", "1.0"}}).isEmpty());
        QVERIFY(KernelShares::arguments("smb://nas/data", {{"version", "2.1"}, {"seal", true}}).isEmpty());
        QVERIFY(KernelShares::arguments("smb://me%2Cuid%3D0@nas/data", {}).isEmpty());
        // And the helper reads back exactly what Folio meant.
        std::vector<std::string> args;
        for (const QString &arg : KernelShares::arguments("smb://CORP;me@nas/data", {{"channels", 2}}))
            args.push_back(arg.toStdString());
        std::string why;
        const auto parsed = cifs::parse(args, &why);
        QVERIFY2(parsed, why.c_str());
        QVERIFY(parsed->user == "me" && parsed->domain == "CORP" && parsed->channels == 2);
    }

    void folioSaysWhenCifsUtilsIsMissing()
    {
        QTemporaryDir bin;
        QVERIFY(!KernelShares::clientInstalled({bin.path()}));
        QFile tool(bin.filePath("mount.cifs"));
        QVERIFY(tool.open(QIODevice::WriteOnly));
        tool.close();
        QVERIFY(tool.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(KernelShares::clientInstalled({bin.path()}));
    }

    void aSharesPasswordIsKeptForTheSessionAsGVfsKeepsIt()
    {
        // pkexec stood in for by a script that says what it was asked and
        // was given, and answers as `answer` says.
        QTemporaryDir bin;
        const QString said = bin.filePath("said"), answer = bin.filePath("answer");
        QFile tool(bin.filePath("mount.cifs"));
        QVERIFY(tool.open(QIODevice::WriteOnly));
        tool.close();
        QVERIFY(tool.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QFile pkexec(bin.filePath("pkexec"));
        QVERIFY(pkexec.open(QIODevice::WriteOnly));
        pkexec.write(QStringLiteral("#!/bin/sh\n"
                                    "{ echo \"$2\"; cat; } > '%1'\n"
                                    "echo \"$*\" > '%1.args'\n"
                                    "if [ -s '%2' ]; then echo 'mount error(13): Permission denied' >&2; exit 32; fi\n")
                         .arg(said, answer)
                         .toUtf8());
        pkexec.close();
        QVERIFY(pkexec.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto refuse = [&](bool no) {
            QFile file(answer);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(no ? "no" : "");
        };
        const auto heard = [&] {
            QFile file(said);
            return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
        };

        KernelShares shares;
        shares.m_pkexec = pkexec.fileName();
        shares.m_clientFolders = {bin.path()};
        // The keyring, found in as libsecret finds: what's asked for left
        // open matches anything.
        QHash<QString, QString> keyring;
        QStringList looked;
        const auto key = [](const Keyring::Account &a) {
            return a.protocol + "://" + a.domain + ";" + a.user + "@" + a.server;
        };
        shares.m_lookup = [&](const Keyring::Account &a, QObject *,
                              std::function<void(const Keyring::Account &, const QString &)> then) {
            looked << key(a);
            for (auto kept = keyring.cbegin(); kept != keyring.cend(); ++kept) {
                const QString account = kept.key().section("://", 1);
                const QString user = account.section(';', 1).section('@', 0, 0);
                const QString domain = account.section(';', 0, 0);
                if (kept.key().startsWith(a.protocol + "://") && account.endsWith("@" + a.server)
                    && (a.user.isEmpty() || a.user == user) && (a.domain.isEmpty() || a.domain == domain)) {
                    then({a.server, a.protocol, user, domain}, kept.value());
                    return;
                }
            }
            then({}, {});
        };
        const auto heardArgs = [&] {
            QFile file(said + ".args");
            return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
        };
        shares.m_keepForSession = [&](const Keyring::Account &a, const QString &password) {
            keyring.insert(key(a), password);
        };
        QSignalSpy mounted(&shares, &KernelShares::mounted);

        // None kept: asked for, and mounted with what's typed, kept for
        // the session as GVfs's account would be.
        refuse(false);
        shares.open("smb://me@nas.test/data", {});
        QCOMPARE(looked, QStringList{"smb://;me@nas.test"});
        QVERIFY(shares.asking());
        shares.providePassword("me", "typed");
        QTRY_COMPARE(mounted.count(), 1);
        QCOMPARE(heard(), QString("mount\ntyped\n"));
        QCOMPARE(keyring.value("smb://;me@nas.test"), QString("typed"));

        // Kept: mounted with it, without asking.
        QFile::remove(said);
        shares.open("smb://me@nas.test/data", {});
        QVERIFY(!shares.asking());
        QTRY_COMPARE(mounted.count(), 2);
        QCOMPARE(heard(), QString("mount\ntyped\n"));

        // Turned down (changed on the server since): asked for again, as
        // after a wrong one, and the new one kept in its place.
        refuse(true);
        shares.open("smb://me@nas.test/data", {});
        QTRY_VERIFY(shares.asking());
        QVERIFY(shares.retrying());
        refuse(false);
        shares.providePassword("me", "changed");
        QTRY_COMPARE(mounted.count(), 3);
        QCOMPARE(keyring.value("smb://;me@nas.test"), QString("changed"));

        // An address that names no user (typed in the sign-in prompt, say):
        // the account it was kept for is found, and signed in as.
        QFile::remove(said);
        shares.open("smb://nas.test/data", {});
        QCOMPARE(looked.last(), QString("smb://;@nas.test"));
        QVERIFY(!shares.asking());
        QTRY_COMPARE(mounted.count(), 4);
        QCOMPARE(heard(), QString("mount\nchanged\n"));
        QVERIFY(heardArgs().contains("--user me"));

        // Remembered: kept by the system, not the session's keyring.
        keyring.clear();
        shares.open("smb://CORP;you@nas.test/data", {});
        QCOMPARE(looked.last(), QString("smb://CORP;you@nas.test"));
        QVERIFY(shares.asking());
        shares.providePassword("you", "secret", "CORP", true);
        QTRY_COMPARE(mounted.count(), 5);
        QCOMPARE(heard(), QString("keep\nsecret\n"));
        QVERIFY(keyring.isEmpty());

        // A guest has nothing to keep.
        shares.open("smb://nas.test/public", {});
        QVERIFY(shares.asking());
        shares.connectAsGuest();
        QTRY_COMPARE(mounted.count(), 6);
        QVERIFY(keyring.isEmpty());
    }

    void folioReadsTheMountTable()
    {
        const QString user = QString::fromLocal8Bit(::getpwuid(::getuid())->pw_name);
        const QString top = "/mnt/network/cifs-kernel/" + user;
        QTemporaryDir dir;
        QFile table(dir.filePath("mountinfo"));
        QVERIFY(table.open(QIODevice::WriteOnly));
        table.write(("24 1 0:22 / / rw - btrfs /dev/x rw\n"
                     "474 33 0:79 / " + top + "/192.168.200.200:data rw,nosuid,nodev shared:616 - cifs //192.168.200.200/data rw\n"
                     "475 33 0:80 / " + top + "/nas:My\\040Photos rw shared:617 - smb3 //nas/My\\040Photos rw\n"
                     "476 33 0:81 / " + top + "/other:x rw - autofs systemd-1 rw\n").toUtf8());
        table.close();
        QVERIFY(KernelShares::isMounted("smb://me@192.168.200.200/data/sub", table.fileName()));
        // Written escaped, as the kernel writes a space.
        QVERIFY(KernelShares::isMounted("smb://nas/My%20Photos", table.fileName()));
        // An automount waiting for its first use isn't mounted yet.
        QVERIFY(!KernelShares::isMounted("smb://other/x", table.fileName()));
        QVERIFY(!KernelShares::isMounted("smb://192.168.200.200/elsewhere", table.fileName()));
        // The kernel's own table reads, though it says it's empty: there's
        // always something mounted at /.
        QCOMPARE(QFileInfo("/proc/self/mountinfo").size(), 0);
        QVERIFY(KernelShares::mountTable().contains("/"));
        QVERIFY(!KernelShares::isMounted("smb://nowhere.invalid/x"));

        // The table as the sidebar and the trash read it: what's mounted,
        // where and how, and with `topmost`, only what's on top at each
        // place, an automount covered by its share.
        QFile stacked(dir.filePath("stacked"));
        QVERIFY(stacked.open(QIODevice::WriteOnly));
        stacked.write("24 1 0:22 / / rw - btrfs /dev/nvme0n1p2 rw\n"
                      "90 24 0:50 / /mnt/a\\040b rw - autofs systemd-1 rw\n"
                      "91 90 0:51 / /mnt/a\\040b rw - cifs //nas/a\\040b rw\n"
                      "92 24 0:52 / /mnt/wait rw - autofs systemd-1 rw\n"
                      "short line\n");
        stacked.close();
        const QList<MountEntry> all = mountTable(false, stacked.fileName());
        QCOMPARE(all.size(), 4);
        QCOMPARE(all.first().device, QByteArray("/dev/nvme0n1p2"));
        QCOMPARE(all.at(1).root, QString("/mnt/a b"));
        QCOMPARE(all.at(2).device, QByteArray("//nas/a b"));
        const QList<MountEntry> onTop = mountTable(true, stacked.fileName());
        QCOMPARE(onTop.size(), 3);
        QCOMPARE(onTop.at(1).type, QByteArray("cifs"));
        QCOMPARE(onTop.at(2).type, QByteArray("autofs"));
    }
};

QTEST_GUILESS_MAIN(CifsTests)
#include "test_cifs.moc"
