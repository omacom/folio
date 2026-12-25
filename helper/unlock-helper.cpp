// folio-unlock-helper: reads a folder the user may not open, for one Folio
// and only while it runs. Folio starts it through pkexec, which asks for the
// password every time, with a socket pair as its standard input; it answers
// on that socket alone and ends as soon as Folio's end is closed, which the
// kernel does when Folio quits, crashes or is killed. Nothing on disk
// changes: no permission, owner or ACL. Every path Folio sends is resolved
// beneath the folder, so neither "..", an absolute path nor a link reaches
// anything outside it. See src/unlockprotocol.h for what's said.

#include "../src/unlockprotocol.h"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/openat2.h>
#include <pwd.h>
#include <sys/fsuid.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace P = UnlockProtocol;

namespace {

int sock = -1;
int root = -1;
dev_t rootDevice = 0;

int open2(int dir, const std::string &path, int flags, unsigned long long resolve) {
    open_how how{};
    how.flags = std::uint64_t(flags | O_CLOEXEC);
    how.resolve = resolve;
    return int(::syscall(SYS_openat2, dir, path.empty() ? "." : path.c_str(), &how, sizeof how));
}

std::string whereIs(int fd) {
    char path[PATH_MAX];
    const ssize_t length = ::readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), path, sizeof path);
    return length > 0 && length < ssize_t(sizeof path) ? std::string(path, size_t(length)) : std::string();
}

// The real path of what's open as `fd`, from the folder. False when it isn't
// in it.
bool pathInside(int fd, std::string *relative) {
    const std::string base = whereIs(root), path = whereIs(fd);
    if (base.empty() || (path != base && path.compare(0, base.size() + 1, base + '/') != 0))
        return false;
    *relative = path == base ? std::string() : path.substr(base.size() + 1);
    return true;
}

std::string joined(const std::string &folder, const std::string &name) {
    return folder.empty() ? name : folder + '/' + name;
}

// The real path of `path`, from the folder, for one with an absolute link on
// the way. Each link is read, and never gone by: one that leads out may lead
// to a drive that never answers. False with errno set when it leaves the
// folder.
bool follow(const std::string &path, std::string *real) {
    const std::string base = whereIs(root);
    std::string left = path;
    real->clear();
    for (int links = 0; !left.empty();) {
        const size_t slash = left.find('/');
        const std::string name = left.substr(0, slash);
        left = slash == std::string::npos ? std::string() : left.substr(slash + 1);
        if (name.empty() || name == ".")
            continue;
        if (name == "..") {
            if (real->empty()) {
                errno = EXDEV;
                return false;
            }
            const size_t up = real->rfind('/');
            real->erase(up == std::string::npos ? 0 : up);
            continue;
        }
        // What's mounted there isn't entered either.
        *real = joined(*real, name);
        const int at = open2(root, *real, O_PATH | O_NOFOLLOW,
                             RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV);
        if (at < 0)
            return false;
        char target[PATH_MAX];
        const ssize_t length = ::readlinkat(at, "", target, sizeof target);
        struct stat st;
        const bool folder = ::fstat(at, &st) == 0 && S_ISDIR(st.st_mode);
        ::close(at);
        if (length < 0) {
            // Only a folder has something after it, ".." too.
            if (slash != std::string::npos && !folder) {
                errno = ENOTDIR;
                return false;
            }
            continue;
        }
        std::string to(target, size_t(length));
        if (++links > 40 || length == ssize_t(sizeof target)) {
            errno = ELOOP;
            return false;
        }
        if (to[0] == '/') {
            if (base.empty() || (to != base && to.compare(0, base.size() + 1, base + '/') != 0)) {
                errno = EXDEV;
                return false;
            }
            to.erase(0, base.size());
            real->clear();
        } else {
            const size_t up = real->rfind('/');
            real->erase(up == std::string::npos ? 0 : up);
        }
        left = slash == std::string::npos ? to : to + '/' + left;
    }
    return true;
}

// Beneath the folder, and on its own mount: links are followed only while
// they stay inside it, and a drive or a folder mounted inside isn't entered.
int beneath(const std::string &path, int flags) {
    const int fd = open2(root, path, flags, RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV);
    if (fd >= 0 || errno != EXDEV)
        return fd;
    if (path[0] == '/')
        return -1;
    // An absolute link leaves the folder even when it leads back into it.
    std::string real;
    if (!follow(path, &real))
        return -1;
    return open2(root, real, flags, RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV);
}

bool sendPacket(const void *data, size_t size, int fd = -1) {
    iovec iov{const_cast<void *>(data), size};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
    if (fd >= 0) {
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(c), &fd, sizeof fd);
    }
    ssize_t sent;
    do
        sent = ::sendmsg(sock, &msg, MSG_NOSIGNAL);
    while (sent < 0 && errno == EINTR);
    return sent == ssize_t(size);
}

bool done(int fd = -1) {
    const char k = P::Done;
    return sendPacket(&k, 1, fd);
}

bool failed(int error) {
    char packet[1 + sizeof(std::int32_t)];
    packet[0] = P::Failed;
    const std::int32_t e = error;
    std::memcpy(packet + 1, &e, sizeof e);
    return sendPacket(packet, sizeof packet);
}

bool sendItem(const P::Item &item, const char *name) {
    const size_t length = std::strlen(name);
    std::vector<char> packet(1 + sizeof item + length);
    packet[0] = P::Entry;
    std::memcpy(packet.data() + 1, &item, sizeof item);
    std::memcpy(packet.data() + 1 + sizeof item, name, length);
    return sendPacket(packet.data(), packet.size());
}

// An item's last name, never "." or "..", and the folder it's in, opened
// beneath the unlocked one.
int parentOf(const std::string &path, std::string *leaf) {
    const size_t slash = path.rfind('/');
    *leaf = slash == std::string::npos ? path : path.substr(slash + 1);
    if (leaf->empty() || *leaf == "." || *leaf == "..") {
        errno = EINVAL;
        return -1;
    }
    return beneath(slash == std::string::npos ? std::string() : path.substr(0, slash), O_PATH | O_DIRECTORY);
}

// What `name` in `folder` (open as `dir`) is, a link followed only inside.
P::Item itemAt(int dir, const std::string &folder, const char *name) {
    P::Item item{};
    struct stat own{};
    const int itself = open2(dir, name, O_PATH | O_NOFOLLOW, RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV);
    if (itself < 0 && errno == EXDEV) {
        // Something mounted here: a folder that can't be entered. It isn't
        // asked about, as a drive that never answers would hold this up.
        item.ok = 1;
        item.linkError = EXDEV;
        item.st.st_mode = S_IFDIR;
        return item;
    }
    const bool known = itself >= 0 && ::fstat(itself, &own) == 0;
    const int why = errno;
    if (itself >= 0)
        ::close(itself);
    if (!known) {
        item.linkError = why;
        return item;
    }
    item.ok = 1;
    item.st = own;
    item.link = S_ISLNK(own.st_mode);
    if (!item.link)
        return item;
    if (const int fd = beneath(joined(folder, name), O_PATH); fd >= 0) {
        if (::fstat(fd, &own) == 0)
            item.st = own;
        ::close(fd);
    } else {
        item.linkError = errno;
    }
    return item;
}

bool list(const std::string &folder) {
    const int fd = beneath(folder, O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        return failed(errno);
    DIR *dir = ::fdopendir(fd);
    if (!dir) {
        const int error = errno;
        ::close(fd);
        return failed(error);
    }
    for (;;) {
        errno = 0;
        const dirent *entry = ::readdir(dir);
        if (!entry)
            break;
        const char *name = entry->d_name;
        if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0)
            continue;
        if (!sendItem(itemAt(::dirfd(dir), folder, name), name)) {
            ::closedir(dir);
            return false;
        }
        // Folio says nothing while it's answered but that it has enough.
        char said;
        if (::recv(sock, &said, 1, MSG_PEEK | MSG_DONTWAIT) == 1 && said == P::Stop) {
            ::recv(sock, &said, 1, 0);
            ::closedir(dir);
            return failed(ECANCELED);
        }
    }
    const int error = errno;
    ::closedir(dir);
    return error ? failed(error) : done();
}

bool stat(const std::string &path) {
    if (path.empty()) {
        P::Item item{};
        item.ok = ::fstat(root, &item.st) == 0;
        return sendItem(item, "") && done();
    }
    std::string leaf;
    const int parent = parentOf(path, &leaf);
    if (parent < 0)
        return failed(errno);
    const size_t slash = path.rfind('/');
    const P::Item item = itemAt(parent, slash == std::string::npos ? std::string() : path.substr(0, slash), leaf.c_str());
    ::close(parent);
    if (!item.ok)
        return failed(item.linkError ? item.linkError : ENOENT);
    // Its real path too, by which it's followed when it's renamed.
    std::string real;
    if (const int fd = beneath(path, O_PATH); fd >= 0) {
        if (!pathInside(fd, &real))
            real.clear();
        ::close(fd);
    }
    return sendItem(item, real.c_str()) && done();
}

// Opens for reading what `path` (opened with O_PATH, and closed here) is, a
// regular file alone: opening a device or a FIFO would do something. -1
// with errno set otherwise.
int readable(int path) {
    if (path < 0)
        return -1;
    struct stat st{};
    int fd = -1;
    int error = 0;
    if (::fstat(path, &st) != 0)
        error = errno;
    else if (!S_ISREG(st.st_mode))
        error = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
    else if ((fd = ::open(("/proc/self/fd/" + std::to_string(path)).c_str(), O_RDONLY | O_CLOEXEC)) < 0)
        error = errno;
    ::close(path);
    errno = error;
    return fd;
}

bool open(const std::string &path) {
    const int fd = readable(beneath(path, O_PATH));
    if (fd < 0)
        return failed(errno);
    const bool sent = done(fd);
    ::close(fd);
    return sent;
}

// Takes back what setfsuid() to anyone but root gives up: the right to work
// in a folder whatever its permissions.
bool overridePermissions() {
    __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3, 0};
    __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3] = {};
    if (::syscall(SYS_capget, &header, data) != 0)
        return false;
    data[0].effective |= data[0].permitted & (1u << CAP_DAC_OVERRIDE);
    return ::syscall(SYS_capset, &header, data) == 0;
}

bool makeFolder(const std::string &path) {
    std::string leaf;
    const int parent = parentOf(path, &leaf);
    if (parent < 0)
        return failed(errno);
    // Its owner's and as private as the folder it's in, not root's: made as
    // that owner, so it's never opened again by a name that may be another
    // folder's by then.
    struct stat st{};
    int error = ::fstat(parent, &st) != 0 ? errno : 0;
    if (!error) {
        // With an ACL, the group's bits are the most anyone named in it may
        // do, not what the group may.
        const std::string itself = "/proc/self/fd/" + std::to_string(parent);
        if (::getxattr(itself.c_str(), "system.posix_acl_access", nullptr, 0) >= 0
            && ::getxattr(itself.c_str(), "system.posix_acl_default", nullptr, 0) < 0)
            st.st_mode &= ~mode_t(S_IRWXG);
        const uid_t user = ::geteuid();
        const gid_t group = ::getegid();
        const mode_t mask = ::umask(0);
        ::setfsgid(st.st_gid);
        ::setfsuid(st.st_uid);
        if (user == 0 && (uid_t(::setfsuid(uid_t(-1))) != st.st_uid || gid_t(::setfsgid(gid_t(-1))) != st.st_gid
                          || !overridePermissions()))
            error = EPERM;
        else if (::mkdirat(parent, leaf.c_str(), (st.st_mode & 0777) | S_IRWXU) != 0)
            error = errno;
        ::setfsuid(user);
        ::setfsgid(group);
        ::umask(mask);
    }
    ::close(parent);
    return error ? failed(error) : done();
}

bool rename(const std::string &from, const std::string &to) {
    std::string fromLeaf, toLeaf;
    const int fromParent = parentOf(from, &fromLeaf);
    if (fromParent < 0)
        return failed(errno);
    const int toParent = parentOf(to, &toLeaf);
    if (toParent < 0) {
        const int error = errno;
        ::close(fromParent);
        return failed(error);
    }
    const bool renamed = ::syscall(SYS_renameat2, fromParent, fromLeaf.c_str(), toParent, toLeaf.c_str(),
                                   RENAME_NOREPLACE) == 0;
    const int error = errno;
    ::close(fromParent);
    ::close(toParent);
    return renamed ? done() : failed(error);
}

// The attributes `from` has given to `to` too, or why one couldn't be:
// what's written is never less than the original in more than its contents.
// Not a file capability, which what's written now isn't trusted with, nor
// what the kernel signed the old contents with.
int copyAttributes(int from, int to) {
    std::vector<char> names(65536), value(65536), there(65536);
    const ssize_t size = ::flistxattr(from, names.data(), names.size());
    if (size < 0)
        return errno == EOPNOTSUPP ? 0 : errno;
    for (ssize_t i = 0; i < size; i += ssize_t(std::strlen(names.data() + i)) + 1) {
        const std::string name = names.data() + i;
        if (name == "security.capability" || name == "security.ima" || name == "security.evm")
            continue;
        const ssize_t length = ::fgetxattr(from, name.c_str(), value.data(), value.size());
        if (length < 0)
            return errno;
        // A label the new file was given already may not be ours to set.
        if (::fgetxattr(to, name.c_str(), there.data(), there.size()) == length
            && std::memcmp(value.data(), there.data(), size_t(length)) == 0)
            continue;
        if (::fsetxattr(to, name.c_str(), value.data(), size_t(length), 0) != 0)
            return errno;
    }
    return 0;
}

// The names of the attributes of what's open as `fd`.
std::string attributeNames(int fd) {
    std::string names(65536, '\0');
    const ssize_t size = ::flistxattr(fd, names.data(), names.size());
    names.resize(size > 0 ? size_t(size) : 0);
    return names;
}

// Whether `to` still has the attributes copyAttributes() gave it from `from`:
// who may do what with it, and its labels.
bool sameAttributes(int from, int to) {
    std::vector<char> a(65536), b(65536);
    const std::string names = attributeNames(from);
    for (size_t i = 0; i < names.size(); i = names.find('\0', i) + 1) {
        const std::string name = names.c_str() + i;
        if (name == "security.capability" || name == "security.ima" || name == "security.evm")
            continue;
        const ssize_t length = ::fgetxattr(from, name.c_str(), a.data(), a.size());
        if (length < 0 || ::fgetxattr(to, name.c_str(), b.data(), b.size()) != length
            || std::memcmp(a.data(), b.data(), size_t(length)) != 0)
            return false;
    }
    return true;
}

bool sameFile(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size
           && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
           && a.st_mode == b.st_mode && a.st_uid == b.st_uid && a.st_gid == b.st_gid;
}

// Nor has anything else about it changed, an ACL say. Renaming it counts.
bool untouched(const struct stat &a, const struct stat &b) {
    return sameFile(a, b) && a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

int exchange(int from, const char *a, int to, const char *b) {
    return ::syscall(SYS_renameat2, from, a, to, b, RENAME_EXCHANGE) == 0 ? 0 : errno;
}

// While it's there, being told to end waits (see main()).
struct Unbroken {
    sigset_t before;
    Unbroken() {
        sigset_t end;
        ::sigemptyset(&end);
        ::sigaddset(&end, SIGTERM);
        ::sigprocmask(SIG_BLOCK, &end, &before);
    }
    ~Unbroken() { ::sigprocmask(SIG_SETMASK, &before, nullptr); }
};

// Puts what `data` holds in place of the regular file `leaf` in `parent`,
// as long as that's still as `expected`: written as a file with no name,
// given the original's owner, permissions and attributes, then named, in a
// folder only root can use, and swapped with it, so it's whole or not changed
// at all. One that holds the same already is left as it is. Another name for
// the same file keeps what it held. `made` gets what the file is after.
int replaceAt(int parent, const std::string &leaf, int data, const struct stat &expected, struct stat *made) {
    const int original = readable(::openat(parent, leaf.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (original < 0)
        return errno;
    struct stat st;
    if (::fstat(original, &st) != 0 || !S_ISREG(st.st_mode) || st.st_dev != rootDevice) {
        ::close(original);
        return EINVAL;
    }
    // Checked on the file opened here, so no change to it can come between.
    if (!untouched(st, expected)) {
        ::close(original);
        return ESTALE;
    }
    const int out = ::openat(parent, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600);
    if (out < 0) {
        const int error = errno;
        ::close(original);
        return error;
    }
    int error = 0;
    struct stat before{}, after{};
    if (::fstat(data, &before) != 0)
        error = errno;
    std::vector<char> buffer(1 << 20), held(1 << 20);
    bool changed = before.st_size != st.st_size;
    for (off_t at = 0; !error;) {
        const ssize_t got = ::pread(data, buffer.data(), buffer.size(), at);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0) {
            error = got < 0 ? errno : 0;
            break;
        }
        changed = changed || ::pread(original, held.data(), size_t(got), at) != got
                  || std::memcmp(buffer.data(), held.data(), size_t(got)) != 0;
        for (ssize_t put = 0; put < got && !error;) {
            const ssize_t written = ::write(out, buffer.data() + put, size_t(got - put));
            if (written > 0)
                put += written;
            else if (errno != EINTR)
                error = written < 0 ? errno : EIO;
        }
        at += got;
    }
    // Written to while it was read: half of one version and half of the next.
    if (!error && (::fstat(data, &after) != 0 || !sameFile(before, after)))
        error = EAGAIN;
    if (!error && !changed) {
        *made = st;
        ::close(original);
        ::close(out);
        return 0;
    }
    if (!error && ::fchown(out, st.st_uid, st.st_gid) != 0)
        error = errno;
    // Not the ACL the folder gives new files: the original's, or none.
    if (!error && ::fremovexattr(out, "system.posix_acl_access") != 0 && errno != ENODATA && errno != EOPNOTSUPP)
        error = errno;
    // Never set-user or set-group ID: what's written now wasn't trusted with it.
    if (!error && ::fchmod(out, st.st_mode & 0777) != 0)
        error = errno;
    const std::string attributes = attributeNames(original);
    if (!error)
        error = copyAttributes(original, out);
    if (!error && ::fsync(out) != 0)
        error = errno;
    struct stat written{};
    if (!error && ::fstat(out, &written) != 0)
        error = errno;
    // Still the file that was opened, as it was: nothing changed it meanwhile.
    struct stat now;
    if (!error && (::fstatat(parent, leaf.c_str(), &now, AT_SYMLINK_NOFOLLOW) != 0 || !untouched(now, st)))
        error = ESTALE;
    const Unbroken unbroken;
    std::string aside;
    int in = -1;
    bool own = false;
    for (int tries = 0; !error && in < 0 && tries < 16; ++tries) {
        unsigned char bytes[6];
        if (::getrandom(bytes, sizeof bytes, 0) != ssize_t(sizeof bytes)) {
            error = EIO;
            break;
        }
        char hex[2 * sizeof bytes + 1];
        for (size_t i = 0; i < sizeof bytes; ++i)
            std::snprintf(hex + 2 * i, 3, "%02x", bytes[i]);
        aside = std::string(".folio-") + hex;
        if (::mkdirat(parent, aside.c_str(), 0700) != 0) {
            if (errno != EEXIST)
                error = errno;
            continue;
        }
        struct stat there;
        in = open2(parent, aside, O_RDONLY | O_DIRECTORY | O_NOFOLLOW,
                   RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV);
        own = in >= 0 && ::fstat(in, &there) == 0 && there.st_uid == ::geteuid() && !(there.st_mode & (S_IRWXG | S_IRWXO));
        // The ACL the folder gives new ones may have left less.
        if (!own || ::fchmod(in, 0700) != 0)
            error = in < 0 ? errno : ESTALE;
    }
    if (!error && in < 0)
        error = EEXIST;
    const std::string self = "/proc/self/fd/" + std::to_string(out);
    if (!error && ::linkat(AT_FDCWD, self.c_str(), in, "file", AT_SYMLINK_FOLLOW) != 0)
        error = errno;
    const bool named = !error;
    // Swapped rather than renamed over it, so what was there can be looked at
    // once nothing else can take its name: when it or its permissions aren't
    // as they were looked at, it's put back. Something put in its place after
    // the swap is a later change, as any save may have after it.
    bool kept = false;
    if (!error && (error = exchange(in, "file", parent, leaf.c_str())) == 0
        && (::fstatat(in, "file", &now, AT_SYMLINK_NOFOLLOW) != 0 || !sameFile(now, st)
            || attributeNames(original) != attributes || !sameAttributes(original, out))) {
        error = ESTALE;
        // Only what was written here is removed, as it was written: anything
        // else that came back from there, or couldn't be put back, stays.
        kept = exchange(in, "file", parent, leaf.c_str()) != 0 || ::fstatat(in, "file", &now, AT_SYMLINK_NOFOLLOW) != 0
               || !sameFile(now, written);
    }
    if (named && !kept)
        ::unlinkat(in, "file", 0);
    if (in >= 0) {
        ::close(in);
        if (own)
            ::unlinkat(parent, aside.c_str(), AT_REMOVEDIR);
    }
    // As it was written: a change made since isn't taken for Folio's own.
    if (!error && ::fstat(out, made) != 0)
        error = errno;
    made->st_mode = written.st_mode;
    made->st_uid = written.st_uid;
    made->st_gid = written.st_gid;
    made->st_size = written.st_size;
    made->st_mtim = written.st_mtim;
    ::close(original);
    ::close(out);
    return error;
}

bool replace(const std::string &path, int data, const struct stat &expected) {
    struct stat in;
    if (::fstat(data, &in) != 0 || !S_ISREG(in.st_mode))
        return failed(EINVAL);
    // By its real path: a link's file is replaced, not the link.
    const int file = beneath(path, O_PATH);
    if (file < 0)
        return failed(errno);
    std::string real, leaf;
    const bool inside = pathInside(file, &real);
    ::close(file);
    const int parent = inside ? parentOf(real, &leaf) : -1;
    if (parent < 0)
        return failed(inside ? errno : EXDEV);
    P::Item item{};
    item.ok = 1;
    const int error = replaceAt(parent, leaf, data, expected, &item.st);
    ::close(parent);
    return error ? failed(error) : sendItem(item, "") && done();
}

int removeAt(int parent, const char *name);

// Removes what's in the folder open as `fd`, which is closed.
int empty(int fd) {
    DIR *dir = ::fdopendir(fd);
    if (!dir) {
        const int error = errno;
        ::close(fd);
        return error;
    }
    int error = 0;
    for (;;) {
        errno = 0;
        const dirent *entry = ::readdir(dir);
        if (!entry) {
            error = errno;
            break;
        }
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
            continue;
        if ((error = removeAt(::dirfd(dir), entry->d_name)) != 0)
            break;
    }
    ::closedir(dir);
    return error;
}

// Removes `name` in `parent`, a folder with all it holds. Links are removed,
// never followed, and another drive mounted inside is left alone.
int removeAt(int parent, const char *name) {
    struct stat st;
    // What's mounted there isn't asked about.
    const int at = open2(parent, name, O_PATH | O_NOFOLLOW, RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV);
    if (at < 0)
        return errno;
    const bool known = ::fstat(at, &st) == 0;
    const int why = errno;
    ::close(at);
    if (!known)
        return why;
    if (!S_ISDIR(st.st_mode))
        return ::unlinkat(parent, name, 0) == 0 ? 0 : errno;
    if (st.st_dev != rootDevice)
        return EXDEV;
    // Only the folder itself: not a link put in its place, nor a mount.
    const int fd = open2(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW,
                         RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV);
    if (fd < 0)
        return errno;
    struct stat opened;
    if (::fstat(fd, &opened) != 0 || opened.st_dev != st.st_dev || opened.st_ino != st.st_ino) {
        ::close(fd);
        return EAGAIN;
    }
    if (const int error = empty(fd))
        return error;
    // Its name may be another's by now.
    if (::fstatat(parent, name, &opened, AT_SYMLINK_NOFOLLOW) != 0)
        return errno;
    if (opened.st_dev != st.st_dev || opened.st_ino != st.st_ino)
        return EAGAIN;
    return ::unlinkat(parent, name, AT_REMOVEDIR) == 0 ? 0 : errno;
}

bool remove(const std::string &path) {
    // The folder itself is the user's to remove, once it's empty.
    if (path.empty()) {
        const int fd = beneath(path, O_RDONLY | O_DIRECTORY);
        const int error = fd < 0 ? errno : empty(fd);
        return error ? failed(error) : done();
    }
    std::string leaf;
    const int parent = parentOf(path, &leaf);
    if (parent < 0)
        return failed(errno);
    const int error = removeAt(parent, leaf.c_str());
    ::close(parent);
    return error ? failed(error) : done();
}

void serve();

// Another helper, for another of Folio's threads, on the socket it sent.
// It goes with this one, which goes with Folio.
bool connect(int fd) {
    int type = 0;
    socklen_t length = sizeof type;
    if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) != 0 || type != SOCK_SEQPACKET) {
        ::close(fd);
        return failed(EINVAL);
    }
    const pid_t parent = ::getpid();
    const pid_t child = ::fork();
    if (child < 0) {
        const int error = errno;
        ::close(fd);
        return failed(error);
    }
    if (child == 0) {
        ::close(sock);
        sock = fd;
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != parent)
            ::_exit(0);
        serve();
        ::_exit(0);
    }
    ::close(fd);
    return done();
}

// Answers until Folio's end of the socket is closed.
void serve() {
    std::vector<char> packet(P::maxPacket + 1);
    for (;;) {
        iovec iov{packet.data(), size_t(P::maxPacket)};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        const ssize_t size = ::recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
        if (size < 0 && errno == EINTR)
            continue;
        if (size <= 0)
            return;
        int passed = -1;
        for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
                std::memcpy(&passed, CMSG_DATA(c), sizeof passed);
        if (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) {
            if (passed >= 0)
                ::close(passed);
            if (!failed(E2BIG))
                return;
            continue;
        }
        // The paths, each ended by a NUL; whatever follows the last is dropped.
        std::vector<std::string> paths;
        size_t start = 1;
        for (size_t i = 1; i < size_t(size); ++i)
            if (packet[i] == '\0') {
                paths.emplace_back(packet.data() + start, i - start);
                start = i + 1;
            }
        // What Replace adds after its path.
        struct stat expected;
        const bool replacing = packet[0] == P::Replace && passed >= 0 && !paths.empty()
                               && size_t(size) == 1 + paths[0].size() + 1 + sizeof expected;
        if (replacing)
            std::memcpy(&expected, packet.data() + size_t(size) - sizeof expected, sizeof expected);
        const auto path = [&paths](size_t i) { return i < paths.size() ? paths[i] : std::string(); };
        bool answered;
        switch (packet[0]) {
        case P::List: answered = list(path(0)); break;
        case P::Stat: answered = stat(path(0)); break;
        case P::Open: answered = paths.size() == 1 ? open(path(0)) : failed(EINVAL); break;
        case P::MakeFolder: answered = paths.size() == 1 ? makeFolder(path(0)) : failed(EINVAL); break;
        case P::Rename: answered = paths.size() == 2 ? rename(path(0), path(1)) : failed(EINVAL); break;
        case P::Remove: answered = paths.size() == 1 ? remove(path(0)) : failed(EINVAL); break;
        case P::Replace: answered = replacing ? replace(path(0), passed, expected) : failed(EINVAL); break;
        // Said as the last answer was already on its way: nothing to stop.
        case P::Stop: answered = true; break;
        case P::Connect:
            answered = passed >= 0 ? connect(passed) : failed(EINVAL);
            passed = -1;
            break;
        default: answered = failed(ENOSYS);
        }
        if (passed >= 0)
            ::close(passed);
        if (!answered)
            return;
    }
}

} // namespace

int main(int argc, char **argv) {
    // Only a socket pair as standard input: anything else wasn't Folio.
    int type = 0;
    socklen_t length = sizeof type;
    if (argc != 2 || ::getsockopt(STDIN_FILENO, SOL_SOCKET, SO_TYPE, &type, &length) != 0 || type != SOCK_SEQPACKET)
        return 2;
    sock = ::fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
    if (const int null = ::open("/dev/null", O_RDWR | O_CLOEXEC); null >= 0) {
        ::dup2(null, STDIN_FILENO);
        ::dup2(null, STDOUT_FILENO);
        if (null > STDERR_FILENO)
            ::close(null);
    }
    // pkexec runs it in Folio's place, so Folio is its parent: it goes with
    // Folio even if the socket were somehow held elsewhere. Not by SIGKILL,
    // which can't wait for a file being put in place.
    ::signal(SIGTERM, SIG_DFL);
    sigset_t none;
    ::sigemptyset(&none);
    ::sigprocmask(SIG_SETMASK, &none, nullptr);
    ::prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (::getppid() == 1)
        return 0;
    ::signal(SIGPIPE, SIG_IGN);
    // The helpers it starts for Folio's other threads are reaped by the kernel.
    ::signal(SIGCHLD, SIG_IGN);
    ::umask(022);

    // As root, only a folder in the home of the user who gave the password,
    // as pkexec says who that was. Run as anyone else (the tests), it can
    // reach no more than they can anyway.
    std::string base = "/";
    if (::getuid() == 0) {
        const char *uid = std::getenv("PKEXEC_UID");
        char *end = nullptr;
        const uid_t id = uid ? uid_t(std::strtoul(uid, &end, 10)) : 0;
        const passwd *user = uid && *uid && !*end ? ::getpwuid(id) : nullptr;
        char real[PATH_MAX];
        if (!user || !::realpath(user->pw_dir, real)) {
            failed(EPERM);
            return 1;
        }
        base = real;
    }
    const std::string folder = argv[1];
    const std::string prefix = base == "/" ? base : base + '/';
    if (folder.compare(0, prefix.size(), prefix) != 0 || folder.size() == prefix.size()) {
        failed(EPERM);
        return 1;
    }
    // The real path, link by link: none may be on the way, nor in home a
    // mount, by which a folder from anywhere can be there. Opened to be read,
    // so a folder it can't read either is said at once.
    const int baseFd = ::open(base.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    root = baseFd < 0 ? -1
                      : open2(baseFd, folder.substr(prefix.size()), O_RDONLY | O_DIRECTORY,
                              RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS
                                  | (base == "/" ? 0 : RESOLVE_NO_XDEV));
    struct stat st;
    if (root < 0 || ::fstat(root, &st) != 0) {
        failed(errno);
        return 1;
    }
    rootDevice = st.st_dev;
    // Never home itself, by a "." or ".." on the way.
    struct stat home;
    if (::fstat(baseFd, &home) != 0 || (home.st_dev == st.st_dev && home.st_ino == st.st_ino)) {
        failed(EPERM);
        return 1;
    }
    ::close(baseFd);
    const char ready = P::Ready;
    if (!sendPacket(&ready, 1))
        return 1;
    serve();
    return 0;
}
