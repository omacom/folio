// folio-cifs: mounts a Windows or Samba share with the kernel's SMB client
// for the user who asked, through pkexec, which says who that is
// (PKEXEC_UID) after polkit has let them.
//
//   folio-cifs mount   <share options>   the password on standard input
//   folio-cifs keep    <share options>   the same, kept: mounted on first use
//                                        from boot on, its password with root
//   folio-cifs unmount --host H --share S
//   folio-cifs forget  --host H --share S   no longer kept, password gone
//
// It takes nothing else: no paths, no mount options, no user to act for.
// Where a share goes and how it's mounted follow from rules.h, and every
// file it writes or removes is one of the caller's own there. It runs mount,
// umount and systemctl by their full paths, with a clean environment, never
// through a shell.

#include "process.h"
#include "rules.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sstream>
#include <fstream>
#include <pwd.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

int fail(const std::string &why) {
    std::cerr << "folio-cifs: " << why << "\n";
    return 1;
}

using cifs::run;

// Makes each folder of `path` below `top`, root's and readable by all
// (`mode`), refusing one that's a link or someone else's.
bool makeFolders(const std::string &top, const std::string &path, mode_t mode) {
    std::string at = top;
    std::string rest = path.substr(top.size());
    size_t from = 0;
    while (from <= rest.size()) {
        const size_t slash = rest.find('/', from + 1);
        at = top + rest.substr(0, slash == std::string::npos ? rest.size() : slash);
        struct stat st{};
        if (lstat(at.c_str(), &st) == 0) {
            if (!S_ISDIR(st.st_mode) || st.st_uid != 0)
                return false;
        } else if (errno != ENOENT || mkdir(at.c_str(), mode) != 0 || chmod(at.c_str(), mode) != 0) {
            // chmod: the umask set in main would take the others' bits away,
            // and with them the caller's way to their own shares.
            return false;
        }
        if (slash == std::string::npos)
            break;
        from = slash;
    }
    return true;
}

// Writes `text` to `path` (new or replaced), root's, `mode`, never through
// a link.
bool writeFile(const std::string &path, const std::string &text, mode_t mode) {
    const std::string temporary = path + ".new";
    unlink(temporary.c_str());
    const int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0)
        return false;
    const bool written = write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size())
                         && fchmod(fd, mode) == 0 && fsync(fd) == 0;
    close(fd);
    if (!written || rename(temporary.c_str(), path.c_str()) != 0) {
        unlink(temporary.c_str());
        return false;
    }
    return true;
}

// The password, the first line of standard input: no newline in it, as it
// would end the line it's written on.
bool readPassword(std::string *password) {
    std::string line;
    std::getline(std::cin, line);
    if (line.find('\0') != std::string::npos || line.size() > 256)
        return false;
    *password = line;
    return true;
}

// Whether the share is mounted there now, as the kernel's table says: not
// by looking at the folder, which for a kept share is an automount that
// looking would set off, and which looks mounted while it waits.
bool mounted(const std::string &where) {
    std::ifstream file("/proc/self/mountinfo");
    std::stringstream table;
    table << file.rdbuf();
    return cifs::sharedMountAt(table.str(), where);
}

std::string unitPath(const std::string &where, const char *kind) {
    return "/etc/systemd/system/" + cifs::escapePath(where) + "." + kind;
}

// The caller's own folder: root's, so nothing in it can be swapped for a
// link, and the caller's group's, 0750, so they see their shares and no one
// else does. The folders above it, root's and open to all.
bool makeUserFolder(const cifs::Caller &caller) {
    if (!makeFolders("/mnt", cifs::top, 0755))
        return false;
    const std::string folder = cifs::userFolder(caller);
    struct stat st{};
    if (lstat(folder.c_str(), &st) != 0) {
        if (errno != ENOENT || mkdir(folder.c_str(), 0700) != 0)
            return false;
    } else if (!S_ISDIR(st.st_mode) || st.st_uid != 0) {
        return false;
    }
    return chown(folder.c_str(), 0, caller.gid) == 0 && chmod(folder.c_str(), 0750) == 0;
}

int mountNow(const cifs::Caller &caller, const cifs::Share &share, const std::string &password) {
    const std::string where = cifs::mountPoint(caller, share);
    if (mounted(where))
        return 0;
    if (!makeUserFolder(caller) || !makeFolders(cifs::userFolder(caller), where, 0755))
        return fail("couldn't make " + where);
    // The password for this mount alone, in a file root alone reads, gone
    // once mount has read it.
    if (!makeFolders("/run", "/run/folio-cifs/.credentials", 0700))
        return fail("couldn't make a place for the password");
    const std::string file = "/run/folio-cifs/.credentials/" + std::to_string(getpid());
    if (!writeFile(file, cifs::credentials(share, password), 0600))
        return fail("couldn't write the password for mount");
    const int status = run({"/usr/bin/mount", "-t", "cifs", cifs::source(share), where, "-o",
                            cifs::options(caller, share, file)},
                           cifs::mountSeconds);
    unlink(file.c_str());
    if (status != 0) {
        rmdir(where.c_str());
        return fail(status == cifs::timedOut
                        ? "the server didn't answer in " + std::to_string(cifs::mountSeconds) + " seconds"
                        : "mount failed");
    }
    return 0;
}

// Whether the share has units of its own, kept from boot on.
bool hasUnits(const std::string &where) {
    struct stat st{};
    return lstat(unitPath(where, "automount").c_str(), &st) == 0 || lstat(unitPath(where, "mount").c_str(), &st) == 0;
}

// Its units and kept password gone, systemd told.
void dropKept(const cifs::Caller &caller, const cifs::Share &share) {
    const std::string where = cifs::mountPoint(caller, share);
    const std::string unit = cifs::escapePath(where);
    if (hasUnits(where)) {
        run({"/usr/bin/systemctl", "disable", "--now", unit + ".automount"});
        run({"/usr/bin/systemctl", "stop", unit + ".mount"});
        unlink(unitPath(where, "automount").c_str());
        unlink(unitPath(where, "mount").c_str());
        run({"/usr/bin/systemctl", "daemon-reload"});
    }
    unlink(cifs::credentialsPath(caller, share).c_str());
}

int keep(const cifs::Caller &caller, const cifs::Share &share, const std::string &password) {
    const std::string where = cifs::mountPoint(caller, share);
    const std::string unit = cifs::escapePath(where);
    // systemd names a unit in 255 bytes at most.
    if (unit.size() + sizeof ".automount" > 256)
        return fail("its server and share are too long a name to keep it");
    // Kept already: its automount and mount let go of, to try again, and
    // set going again as they were should the new password be turned down.
    const bool wasKept = hasUnits(where);
    if (wasKept) {
        run({"/usr/bin/systemctl", "stop", unit + ".automount"});
        run({"/usr/bin/systemctl", "stop", unit + ".mount"});
    }
    const auto restore = [&] {
        if (wasKept)
            run({"/usr/bin/systemctl", "start", unit + ".automount"});
    };
    if (mounted(where) && run({"/usr/bin/umount", where}) != 0) {
        restore();
        return fail("couldn't unmount it to mount it again");
    }
    // Tried first as a plain mount, so a wrong password is said as mount
    // says it (and asked again), and nothing is kept that wouldn't work.
    if (const int status = mountNow(caller, share, password)) {
        restore();
        return status;
    }
    if (run({"/usr/bin/umount", where}) != 0) {
        restore();
        return fail("couldn't hand it to systemd");
    }
    // From here, what fails takes what was kept with it: half a kept share
    // would mount from boot on with what's left.
    const auto undo = [&](const std::string &why) {
        dropKept(caller, share);
        rmdir(where.c_str());
        return fail(why);
    };
    const std::string credentials = cifs::credentialsPath(caller, share);
    const std::string folder = credentials.substr(0, credentials.rfind('/'));
    if (!makeFolders("/etc", folder, 0700) || !writeFile(credentials, cifs::credentials(share, password), 0600))
        return undo("couldn't keep the password");
    if (!writeFile(unitPath(where, "mount"), cifs::mountUnit(caller, share), 0644)
        || !writeFile(unitPath(where, "automount"), cifs::automountUnit(caller, share), 0644))
        return undo("couldn't write the share's units");
    if (run({"/usr/bin/systemctl", "daemon-reload"}) != 0)
        return undo("systemctl daemon-reload failed");
    // Its automount set up now, not only from the next boot, so it mounts
    // again on next use after a Disconnect; and mounted now, through its
    // unit, as it will be from now on.
    if (run({"/usr/bin/systemctl", "enable", "--now", unit + ".automount"}) != 0)
        return undo("couldn't keep it mounted from now on");
    if (run({"/usr/bin/systemctl", "start", unit + ".mount"}) != 0)
        return undo("mount failed");
    return 0;
}

int unmount(const cifs::Caller &caller, const cifs::Share &share) {
    const std::string where = cifs::mountPoint(caller, share);
    const std::string unit = cifs::escapePath(where);
    // A kept one is stopped through its unit, its automount left to mount
    // it again on next use.
    if (hasUnits(where))
        return run({"/usr/bin/systemctl", "stop", unit + ".mount"}) == 0 ? 0 : fail("couldn't unmount it");
    if (!mounted(where))
        return 0;
    if (run({"/usr/bin/umount", where}) != 0)
        return fail("couldn't unmount it");
    rmdir(where.c_str());
    return 0;
}

int forget(const cifs::Caller &caller, const cifs::Share &share) {
    const std::string where = cifs::mountPoint(caller, share);
    dropKept(caller, share);
    if (mounted(where) && run({"/usr/bin/umount", where}) != 0)
        return fail("couldn't unmount it");
    rmdir(where.c_str());
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (geteuid() != 0)
        return fail("run through pkexec");
    // Who asked, as pkexec says; never what's on the command line.
    const char *asked = getenv("PKEXEC_UID");
    if (!asked || !*asked)
        return fail("run through pkexec");
    char *end = nullptr;
    errno = 0;
    const unsigned long id = strtoul(asked, &end, 10);
    if (errno != 0 || *end != 0 || id == 0 || id > 4000000000UL)
        return fail("pkexec named no ordinary user");
    const uid_t uid = static_cast<uid_t>(id);
    const struct passwd *account = getpwuid(uid);
    if (!account)
        return fail("no such user");
    const cifs::Caller caller{uid, account->pw_gid, account->pw_name ? account->pw_name : ""};
    if (const auto why = cifs::problem(caller))
        return fail(*why);
    umask(077);

    if (argc < 2)
        return fail("mount, keep, unmount or forget");
    const std::string command = argv[1];
    std::string why;
    const std::optional<cifs::Share> share = cifs::parse(std::vector<std::string>(argv + 2, argv + argc), &why);
    if (!share)
        return fail(why);
    if (command == "mount" || command == "keep") {
        std::string password;
        if (!readPassword(&password))
            return fail("the password can't be used");
        return command == "mount" ? mountNow(caller, *share, password) : keep(caller, *share, password);
    }
    if (command == "unmount")
        return unmount(caller, *share);
    if (command == "forget")
        return forget(caller, *share);
    return fail("mount, keep, unmount or forget");
}
