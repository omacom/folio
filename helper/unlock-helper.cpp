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
#include <linux/openat2.h>
#include <pwd.h>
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

// Beneath the folder, and on its own mount: links are followed only while
// they stay inside it, and a drive or a folder mounted inside isn't entered.
int beneath(const std::string &path, int flags) {
    return open2(root, path, flags, RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV);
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
    return ::sendmsg(sock, &msg, MSG_NOSIGNAL) == ssize_t(size);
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

std::string joined(const std::string &folder, const char *name) {
    return folder.empty() ? std::string(name) : folder + '/' + name;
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
    struct stat own;
    if (::fstatat(dir, name, &own, AT_SYMLINK_NOFOLLOW) != 0) {
        item.linkError = errno;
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
    return sendItem(item, "") && done();
}

bool open(const std::string &path) {
    // Not blocking, so a FIFO can't hold the helper up; only a regular file
    // is handed over.
    const int fd = beneath(path, O_RDONLY | O_NOCTTY | O_NONBLOCK);
    if (fd < 0)
        return failed(errno);
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return failed(S_ISDIR(st.st_mode) ? EISDIR : EINVAL);
    }
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    const bool sent = done(fd);
    ::close(fd);
    return sent;
}

bool makeFolder(const std::string &path) {
    std::string leaf;
    const int parent = parentOf(path, &leaf);
    if (parent < 0)
        return failed(errno);
    const bool made = ::mkdirat(parent, leaf.c_str(), 0777) == 0;
    const int error = errno;
    ::close(parent);
    return made ? done() : failed(error);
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

// The attributes `from` has, an ACL among them, given to `to` too; not a
// file capability, which what's written now isn't trusted with.
void copyAttributes(int from, int to) {
    std::vector<char> names(65536), value(65536);
    const ssize_t size = ::flistxattr(from, names.data(), names.size());
    for (ssize_t i = 0; i < size; i += ssize_t(std::strlen(names.data() + i)) + 1) {
        const char *name = names.data() + i;
        if (std::strcmp(name, "security.capability") == 0)
            continue;
        const ssize_t length = ::fgetxattr(from, name, value.data(), value.size());
        if (length >= 0)
            ::fsetxattr(to, name, value.data(), size_t(length), 0);
    }
}

bool sameFile(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size
           && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec;
}

// Puts what `data` holds in place of the regular file `leaf` in `parent`:
// written as a file with no name, given the original's owner, permissions
// and attributes, then named and renamed over it, so it's whole or not
// changed at all, and a helper killed partway leaves nothing behind.
// Another name for the same file keeps what it held.
int replaceAt(int parent, const std::string &leaf, int data) {
    const int original = ::openat(parent, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (original < 0)
        return errno;
    struct stat st;
    if (::fstat(original, &st) != 0 || !S_ISREG(st.st_mode) || st.st_dev != rootDevice) {
        ::close(original);
        return EINVAL;
    }
    const int out = ::openat(parent, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600);
    if (out < 0) {
        const int error = errno;
        ::close(original);
        return error;
    }
    int error = 0;
    std::vector<char> buffer(1 << 20);
    for (off_t at = 0; !error;) {
        const ssize_t got = ::pread(data, buffer.data(), buffer.size(), at);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0) {
            error = got < 0 ? errno : 0;
            break;
        }
        for (ssize_t put = 0; put < got && !error;) {
            const ssize_t written = ::write(out, buffer.data() + put, size_t(got - put));
            if (written > 0)
                put += written;
            else if (errno != EINTR)
                error = written < 0 ? errno : EIO;
        }
        at += got;
    }
    if (!error && ::fchown(out, st.st_uid, st.st_gid) != 0)
        error = errno;
    // Not the ACL the folder gives new files: the original's, or none.
    if (!error && ::fremovexattr(out, "system.posix_acl_access") != 0 && errno != ENODATA && errno != EOPNOTSUPP)
        error = errno;
    // Never set-user or set-group ID: what's written now wasn't trusted with it.
    if (!error && ::fchmod(out, st.st_mode & 0777) != 0)
        error = errno;
    if (!error) {
        copyAttributes(original, out);
        if (::fsync(out) != 0)
            error = errno;
    }
    // Still the file that was opened, as it was: nothing changed it meanwhile.
    struct stat now;
    if (!error && (::fstatat(parent, leaf.c_str(), &now, AT_SYMLINK_NOFOLLOW) != 0 || !sameFile(now, st)))
        error = EBUSY;
    std::string temporary;
    bool named = false;
    const std::string self = "/proc/self/fd/" + std::to_string(out);
    for (int tries = 0; !error && !named && tries < 16; ++tries) {
        unsigned char bytes[6];
        if (::getrandom(bytes, sizeof bytes, 0) != ssize_t(sizeof bytes)) {
            error = EIO;
            break;
        }
        char hex[2 * sizeof bytes + 1];
        for (size_t i = 0; i < sizeof bytes; ++i)
            std::snprintf(hex + 2 * i, 3, "%02x", bytes[i]);
        temporary = std::string(".folio-") + hex;
        if (::linkat(AT_FDCWD, self.c_str(), parent, temporary.c_str(), AT_SYMLINK_FOLLOW) == 0)
            named = true;
        else if (errno != EEXIST)
            error = errno;
    }
    if (!error && !named)
        error = EEXIST;
    ::close(original);
    if (::close(out) != 0 && !error)
        error = errno;
    if (!error && ::renameat(parent, temporary.c_str(), parent, leaf.c_str()) != 0)
        error = errno;
    if (error && named)
        ::unlinkat(parent, temporary.c_str(), 0);
    return error;
}

bool replace(const std::string &path, int data) {
    struct stat in;
    if (::fstat(data, &in) != 0 || !S_ISREG(in.st_mode))
        return failed(EINVAL);
    std::string leaf;
    const int parent = parentOf(path, &leaf);
    if (parent < 0)
        return failed(errno);
    const int error = replaceAt(parent, leaf, data);
    ::close(parent);
    return error ? failed(error) : done();
}

// Removes `name` in `parent`, a folder with all it holds. Links are removed,
// never followed, and another drive mounted inside is left alone.
int removeAt(int parent, const char *name) {
    struct stat st;
    if (::fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
        return errno;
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
    if (error)
        return error;
    return ::unlinkat(parent, name, AT_REMOVEDIR) == 0 ? 0 : errno;
}

bool remove(const std::string &path) {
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
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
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
        const auto path = [&paths](size_t i) { return i < paths.size() ? paths[i] : std::string(); };
        bool answered;
        switch (packet[0]) {
        case P::List: answered = list(path(0)); break;
        case P::Stat: answered = stat(path(0)); break;
        case P::Open: answered = paths.size() == 1 ? open(path(0)) : failed(EINVAL); break;
        case P::MakeFolder: answered = paths.size() == 1 ? makeFolder(path(0)) : failed(EINVAL); break;
        case P::Rename: answered = paths.size() == 2 ? rename(path(0), path(1)) : failed(EINVAL); break;
        case P::Remove: answered = paths.size() == 1 ? remove(path(0)) : failed(EINVAL); break;
        case P::Replace: answered = paths.size() == 1 && passed >= 0 ? replace(path(0), passed) : failed(EINVAL); break;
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
    }
    // pkexec runs it in Folio's place, so Folio is its parent: it goes with
    // Folio even if the socket were somehow held elsewhere.
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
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
        const passwd *user = uid ? ::getpwuid(uid_t(std::strtoul(uid, nullptr, 10))) : nullptr;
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
    // The real path, link by link: none may be on the way. Opened to be
    // read, so a folder it can't read either is said at once.
    const int baseFd = ::open(base.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    root = baseFd < 0 ? -1
                      : open2(baseFd, folder.substr(prefix.size()), O_RDONLY | O_DIRECTORY,
                              RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS);
    struct stat st;
    if (root < 0 || ::fstat(root, &st) != 0) {
        failed(errno);
        return 1;
    }
    rootDevice = st.st_dev;
    if (baseFd >= 0)
        ::close(baseFd);
    const char ready = P::Ready;
    if (!sendPacket(&ready, 1))
        return 1;
    serve();
    return 0;
}
