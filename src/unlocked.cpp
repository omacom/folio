#include "unlocked.h"
#include "unlockprotocol.h"
#include "fileops.h"
#include "notifications.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QMutex>
#include <QWaitCondition>
#include <QProcess>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QThreadPool>
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <unistd.h>

namespace P = UnlockProtocol;

namespace {

struct Session {
    QString shown, real;
    // Answered with Ready: until then, nothing is asked. Guarded by
    // sessionsLock.
    bool ready = false;
    // The folder the helper opened. Another put at its path since isn't it.
    struct stat folder{};
    // Folio's ends of its socket pairs, the first the helper's own and each
    // of the others a helper of its own, so a long request (a folder deleted
    // with all it holds) doesn't hold up the window's. A connection is used
    // by one request at a time. They're shut down when the session ends and
    // closed only once nothing uses them, so ending it never waits.
    QMutex lock;
    QWaitCondition freed;
    QList<int> all, idle;
    bool ended = false;

    ~Session() {
        for (int fd : std::as_const(all))
            ::close(fd);
    }
};

// Connections each folder gets: as many as Folio reads with at once.
constexpr int connections = 4;

QMutex sessionsLock;
QList<std::shared_ptr<Session>> sessions;

#ifndef FOLIO_UNLOCK_HELPER
#define FOLIO_UNLOCK_HELPER "/usr/lib/folio/folio-unlock-helper"
#endif

// Whether the folder at `base` is still the one the helper opened, as far as
// Folio may look.
bool stillThere(const Session &session, const QString &base) {
    struct stat now;
    if (::stat(QFile::encodeName(base).constData(), &now) != 0)
        return errno != ENOENT;
    return now.st_dev == session.folder.st_dev && now.st_ino == session.folder.st_ino;
}

// Where `path` is in a folder unlocked and ready, from it: empty for the
// folder itself.
std::shared_ptr<Session> find(const QString &path, QString *relative) {
    if (!path.startsWith('/'))
        return {};
    const QString clean = QDir::cleanPath(path);
    QList<std::pair<std::shared_ptr<Session>, QString>> in;
    {
        QMutexLocker locker(&sessionsLock);
        for (const auto &session : std::as_const(sessions))
            for (const QString &base : {session->real, session->shown})
                if (session->ready && (clean == base || clean.startsWith(base + '/')))
                    in.append({session, base});
    }
    // Looked at without the lock: a drive that never answers holds up only
    // who asks about it.
    for (const auto &[session, base] : std::as_const(in))
        if (stillThere(*session, base)) {
            *relative = clean.mid(base.size() + 1);
            return session;
        }
    return {};
}

// A name as the helper gave it, or null when text can't hold it. decodeName()
// drops a leading U+FEFF, which is part of a name.
QString exactName(const QByteArray &name) {
    const QString text = QFile::decodeName('/' + name).mid(1);
    return QFile::encodeName(text) == name ? text : QString();
}

// Ends the session's helpers: each sees its socket close, and a request
// waiting for an answer gets none.
void end(Session &session) {
    QMutexLocker locker(&session.lock);
    session.ended = true;
    for (int fd : std::as_const(session.all))
        ::shutdown(fd, SHUT_RDWR);
    session.freed.wakeAll();
}

// The helper's gone (it ended, or said something it shouldn't): the folder
// is locked again.
void lose(const std::shared_ptr<Session> &session) {
    end(*session);
    {
        QMutexLocker locker(&sessionsLock);
        if (!sessions.removeAll(session))
            return;
    }
    QMetaObject::invokeMethod(Unlocked::instance(), &Unlocked::changed, Qt::QueuedConnection);
}

// The last idle connection is the window's: work off its thread, however long
// and however much of it there is, never holds the window up.
int take(Session &session) {
    const int spare = QThread::currentThread() == QCoreApplication::instance()->thread() ? 0 : 1;
    QMutexLocker locker(&session.lock);
    while (!session.ended && session.idle.size() <= spare)
        session.freed.wait(&session.lock);
    return session.ended ? -1 : session.idle.takeLast();
}

void giveBack(Session &session, int fd) {
    QMutexLocker locker(&session.lock);
    session.idle << fd;
    session.freed.wakeAll();
}

// Sends `packet` on `fd`, with a descriptor when `passing` isn't -1, and
// reads the answer: each 'E' goes to `each`, and a descriptor sent with 'K'
// to `received`. 0, or the errno it failed with, ECANCELED once `each`
// returned false; -1 when the helper can't be talked to any more.
int exchange(int fd, const QByteArray &packet, int passing, const std::function<bool(Unlocked::Item &&)> &each,
             int *received) {
    iovec out{const_cast<char *>(packet.constData()), size_t(packet.size())};
    alignas(cmsghdr) char sent[CMSG_SPACE(sizeof(int))];
    msghdr request{};
    request.msg_iov = &out;
    request.msg_iovlen = 1;
    if (passing >= 0) {
        request.msg_control = sent;
        request.msg_controllen = sizeof sent;
        cmsghdr *c = CMSG_FIRSTHDR(&request);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(c), &passing, sizeof passing);
    }
    ssize_t written;
    do
        written = ::sendmsg(fd, &request, MSG_NOSIGNAL);
    while (written < 0 && errno == EINTR);
    if (written != packet.size())
        return -1;
    std::vector<char> buffer(P::maxPacket);
    bool enough = false;
    for (;;) {
        iovec iov{buffer.data(), buffer.size()};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        const ssize_t size = ::recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
        if (size < 0 && errno == EINTR)
            continue;
        int got = -1;
        if (size > 0)
            for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
                    std::memcpy(&got, CMSG_DATA(c), sizeof got);
        const char kind = size > 0 ? buffer[0] : 0;
        if (kind == P::Done) {
            if (received)
                *received = got;
            else if (got >= 0)
                ::close(got);
            return enough ? ECANCELED : 0;
        }
        if (got >= 0)
            ::close(got);
        if (kind == P::Entry && size_t(size) >= 1 + sizeof(P::Item)) {
            P::Item raw;
            std::memcpy(&raw, buffer.data() + 1, sizeof raw);
            Unlocked::Item item;
            item.st = raw.st;
            item.ok = raw.ok != 0;
            item.link = raw.link != 0;
            item.linkError = raw.linkError;
            item.name = QByteArray(buffer.data() + 1 + sizeof raw, qsizetype(size_t(size) - 1 - sizeof raw));
            // What was sent before it's heard is still read.
            if (each && !enough && !each(std::move(item))) {
                enough = true;
                const char stop = P::Stop;
                ssize_t said;
                do
                    said = ::send(fd, &stop, 1, MSG_NOSIGNAL);
                while (said < 0 && errno == EINTR);
                if (said != 1)
                    return -1;
            }
            continue;
        }
        if (kind == P::Failed && size_t(size) >= 1 + sizeof(std::int32_t)) {
            std::int32_t error;
            std::memcpy(&error, buffer.data() + 1, sizeof error);
            return error ? error : EIO;
        }
        return -1;
    }
}

// Asks the helper, `extra` following the paths; each 'E' goes to `each`, and
// a descriptor sent with 'K' to `received`. False with errno set when it fails.
bool ask(const QString &path, char op, const QStringList &more = {},
         const std::function<bool(Unlocked::Item &&)> &each = {}, int *received = nullptr, int passing = -1,
         const QByteArray &extra = {}) {
    QString relative;
    const auto session = find(path, &relative);
    if (!session) {
        errno = EACCES;
        return false;
    }
    QByteArray packet(1, op);
    packet += QFile::encodeName(relative) + '\0';
    for (const QString &other : more) {
        QString otherRelative;
        if (find(other, &otherRelative) != session) {
            errno = EXDEV;
            return false;
        }
        packet += QFile::encodeName(otherRelative) + '\0';
    }
    packet += extra;
    if (packet.size() > P::maxPacket) {
        errno = ENAMETOOLONG;
        return false;
    }
    const int fd = take(*session);
    if (fd < 0) {
        errno = EIO;
        return false;
    }
    const int result = exchange(fd, packet, passing, each, received);
    // Not given back: the rest of an answer may still be on its way.
    if (result < 0) {
        lose(session);
        errno = EIO;
        return false;
    }
    giveBack(*session, fd);
    errno = result;
    return result == 0;
}

// The helper's own connection is ready: it says which folder it opened, and
// starts the others.
bool connectMore(Session &session) {
    const int first = session.all.first();
    bool known = false;
    const QByteArray itself{"S\0", 2};
    if (exchange(first, itself, -1, [&](Unlocked::Item &&item) { session.folder = item.st; return known = item.ok; }, nullptr) != 0
        || !known)
        return false;
    for (int i = 1; i < connections; ++i) {
        int pair[2];
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0)
            return false;
        const int result = exchange(first, QByteArray(1, P::Connect), pair[1], {}, nullptr);
        ::close(pair[1]);
        if (result != 0) {
            ::close(pair[0]);
            return false;
        }
        QMutexLocker locker(&session.lock);
        session.all << pair[0];
        session.idle << pair[0];
    }
    return true;
}

// This Folio's own folder for copies, empty until there is one. Its name is
// never another Folio's, not even a later one's with the same process ID.
QMutex copiesRootLock;
QString copiesRootMade;

QString copiesRoot() {
    QMutexLocker locker(&copiesRootLock);
    return copiesRootMade;
}

// A copy's folder, or one of copies, that holds the only copy of an edit is
// sticky, and nothing clears it up. Said by its permissions, as a full drive
// has no room for a file that says so.
bool holdsEdits(const QString &folder) {
    struct stat st;
    return ::lstat(QFile::encodeName(folder).constData(), &st) == 0 && (st.st_mode & S_ISVTX);
}

// Removes a copy's folder. A link put in its place goes alone.
void removeCopy(const QString &folder) {
    if (::unlink(QFile::encodeName(folder).constData()) != 0)
        QDir(folder).removeRecursively();
}

// Removes a folder of copies but for those that hold an edit.
void clearCopies(const QString &root) {
    const QDir dir(root);
    for (const QString &name : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden))
        if (!holdsEdits(dir.filePath(name)))
            removeCopy(dir.filePath(name));
    ::rmdir(QFile::encodeName(root).constData());
}

// Copies left by a Folio whose watch didn't run; a reboot or logout clears
// them too.
void sweepCopies(const QString &runtime) {
    const QDir dir(runtime);
    for (const QString &name : dir.entryList({"folio-unlocked-*"}, QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool number = false;
        const pid_t pid = name.section('-', 2, 2).toInt(&number);
        if (number && pid > 0 && pid != QCoreApplication::applicationPid() && ::kill(pid, 0) != 0 && errno == ESRCH
            // As a Folio before this one said it holds an edit.
            && !holdsEdits(dir.filePath(name)) && !QFileInfo::exists(dir.filePath(name + "/keep")))
            clearCopies(dir.filePath(name));
    }
}

// The copies go when Folio does, however it ends: a shell waits for the end
// of a pipe only Folio holds, which the kernel closes with it.
void watchCopies(const QString &root) {
    // The one before has nothing to wait for: its folder is gone.
    static int held = -1;
    if (held >= 0)
        ::close(held);
    held = -1;
    int pipe[2];
    if (::pipe2(pipe, O_CLOEXEC) != 0)
        return;
    const QByteArray folder = QFile::encodeName(root);
    const char *argv[] = {"sh", "-c", "read -r _; for d in \"$1\"/*; do [ -k \"$d\" ] || rm -rf -- \"$d\"; done; rmdir -- \"$1\" 2>/dev/null", "sh", folder.constData(), nullptr};
    const pid_t pid = ::fork();
    if (pid == 0) {
        // Already there when Folio was started without one.
        if (pipe[0] == STDIN_FILENO)
            ::fcntl(pipe[0], F_SETFD, 0);
        else
            ::dup2(pipe[0], STDIN_FILENO);
        ::execv("/bin/sh", const_cast<char *const *>(argv));
        ::_exit(127);
    }
    ::close(pipe[0]);
    if (pid < 0)
        ::close(pipe[1]);
    else
        held = pipe[1];
}

// Makes it, when it isn't there. Empty when it can't be made.
QString makeCopiesRoot() {
    // One at a time, while the window can still ask where it is.
    static QMutex making;
    QMutexLocker maker(&making);
    struct stat st;
    if (const QString root = copiesRoot(); !root.isEmpty()
        && ::lstat(QFile::encodeName(root).constData(), &st) == 0 && S_ISDIR(st.st_mode))
        return root;
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    sweepCopies(runtime);
    QByteArray made = QFile::encodeName(runtime + "/folio-unlocked-" + QString::number(QCoreApplication::applicationPid()) + "-XXXXXX");
    if (!::mkdtemp(made.data()))
        return {};
    const QString root = QFile::decodeName(made);
    watchCopies(root);
    QMutexLocker locker(&copiesRootLock);
    return copiesRootMade = root;
}

struct Copy {
    QString copy, folder;
    // Where the file is, followed when Folio renames it. Guarded by
    // copiesLock.
    QString original;
    // The original when the copy was made or last written back, the copy
    // then, and the copy when it last couldn't be written back. Guarded by
    // copiesLock.
    struct stat source{}, seen{}, tried{};
    // Where what couldn't be written back is kept, and that file as Folio
    // left it: one changed since is left alone. Only save() uses them.
    QString kept;
    struct stat keptAs{};
    // The copy when it was kept there.
    struct stat keptOf{};
    // Whether it has been said that it couldn't be. Guarded by copiesLock.
    bool told = false;
    // It's the only place a change is, so it outlives Folio. Only stay() and
    // stopAll() use it.
    bool stays = false;
    // The drive Folio's copies are on: a copy found elsewhere (its folder
    // swapped for a link) isn't read, as a drive that never answers would
    // hold Folio up.
    dev_t device = 0;
    QPointer<QObject> context;
    std::function<void(const QString &)> unsaved;
    // On the main thread: an editor's save is a few steps (a new file, a
    // rename, a backup removed), so it's looked at once they've settled.
    QTimer *settle = nullptr;
};

QMutex copiesLock;
QList<std::shared_ptr<Copy>> copies;

// But for when its name or permissions last changed.
bool sameContents(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size
           && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec;
}

bool same(const struct stat &a, const struct stat &b) {
    return sameContents(a, b) && a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

// One at a time, in the order they're asked for.
QThreadPool &savers() {
    static QThreadPool *pool = [] {
        auto *made = new QThreadPool(Unlocked::instance());
        made->setMaxThreadCount(1);
        return made;
    }();
    return *pool;
}

// Whether what was kept of an earlier change is still as Folio left it.
bool keptUntouched(const Copy &copy) {
    struct stat now;
    return !copy.kept.isEmpty() && ::lstat(QFile::encodeName(copy.kept).constData(), &now) == 0 && same(now, copy.keptAs);
}

// Whether what's open as `fd` is the user's alone. Where a drive or server
// keeps no permissions of its own, what they're said to be is no promise.
bool onlyTheUsers(int fd) {
    struct stat st;
    struct statfs drive;
    if (fd < 0 || ::fstat(fd, &st) != 0 || ::fstatfs(fd, &drive) != 0)
        return false;
    // exFAT, NTFS (both drivers) and SMB 2, which linux/magic.h may not name.
    constexpr quint32 without[] = {MSDOS_SUPER_MAGIC, 0x2011BAB0, 0x5346544E, 0x7366746E, SMB_SUPER_MAGIC,
                                   0xFF534D42, 0xFE534D42, V9FS_MAGIC, 0x65735546 /* FUSE */};
    if (std::find(std::begin(without), std::end(without), quint32(drive.f_type)) != std::end(without))
        return false;
    return st.st_uid == ::getuid() && !(st.st_mode & (S_IRWXG | S_IRWXO));
}

int move(const QString &from, const QString &to, unsigned flags) {
    return ::syscall(SYS_renameat2, AT_FDCWD, QFile::encodeName(from).constData(), AT_FDCWD, QFile::encodeName(to).constData(), flags) == 0
               ? 0 : errno;
}

// Gives what's at `from` a free name in `folder`, never over anything.
QString nameFreely(const QString &from, const QString &folder, const QString &name) {
    for (int tries = 0; tries < 16; ++tries) {
        const QString path = folder + '/' + FileOps::freeName(folder, name);
        int error = move(from, path, RENAME_NOREPLACE);
        // Where a drive can't do that, by a second name for it.
        if (error == EINVAL) {
            error = ::link(QFile::encodeName(from).constData(), QFile::encodeName(path).constData()) == 0 ? 0 : errno;
            if (!error)
                ::unlink(QFile::encodeName(from).constData());
        }
        if (!error)
            return path;
        if (error != EEXIST)
            break;
    }
    return {};
}

// Keeps what the copy, open as `fd`, holds in the user's own files, in place
// of an earlier change to it kept there. False when it can't be.
bool keep(Copy &copy, const QString &name, int fd) {
    const QString folder = Unlocked::unsavedFolder();
    QDir().mkpath(folder);
    ::chmod(QFile::encodeName(folder).constData(), 0700);
    QByteArray written = QFile::encodeName(folder + "/.folio-XXXXXX");
    const int out = ::mkostemp(written.data(), O_CLOEXEC);
    if (out < 0)
        return false;
    // As private as the folder it came from, or not there.
    if (!onlyTheUsers(out)) {
        ::close(out);
        ::unlink(written.constData());
        return false;
    }
    const QString temporary = QFile::decodeName(written);
    QByteArray chunk(1 << 20, Qt::Uninitialized);
    bool whole = false;
    // Again when it was written to while it was read: half of one version and
    // half of the next is neither.
    for (int tries = 0; !whole && tries < 3; ++tries) {
        struct stat before, after;
        whole = ::fstat(fd, &before) == 0 && ::ftruncate(out, 0) == 0 && ::lseek(out, 0, SEEK_SET) == 0;
        for (off_t at = 0; whole;) {
            const ssize_t got = ::pread(fd, chunk.data(), size_t(chunk.size()), at);
            if (got < 0 && errno == EINTR)
                continue;
            if (got == 0)
                break;
            whole = got > 0;
            for (ssize_t put = 0; whole && put < got;) {
                const ssize_t more = ::write(out, chunk.constData() + put, size_t(got - put));
                if (more > 0)
                    put += more;
                else
                    whole = more < 0 && errno == EINTR;
            }
            at += got;
        }
        whole = whole && ::fstat(fd, &after) == 0 && sameContents(before, after);
    }
    struct stat mine, named;
    whole = whole && ::fsync(out) == 0 && ::fstat(out, &mine) == 0;
    if (whole && keptUntouched(copy) && move(temporary, copy.kept, RENAME_EXCHANGE) == 0) {
        // Swapped, so a change the user made to it at that moment isn't lost:
        // it gets a name of its own.
        struct stat before;
        if (::lstat(written.constData(), &before) == 0 && sameContents(before, copy.keptAs))
            ::unlink(written.constData());
        else
            nameFreely(temporary, folder, name);
    } else {
        const QString kept = whole ? nameFreely(temporary, folder, name) : QString();
        whole = !kept.isEmpty();
        if (whole)
            copy.kept = kept;
        else
            ::unlink(written.constData());
    }
    // As it was written, but for its new name: a change the user made since
    // isn't taken for Folio's own.
    if (whole)
        copy.keptAs = ::fstat(out, &named) == 0 && sameContents(named, mine) ? named : mine;
    ::close(out);
    return whole;
}

// What couldn't be written back as Folio quits, said once its windows no
// longer can. Guarded by copiesLock.
QStringList unsaid;

void notifyUnsaved(const QString &problem) {
    Notifications::instance()->sendNow({Unlocked::tr("Changes not saved"), problem, true});
}

// Marks whether the copy holds what's nowhere else: it then stays where it is,
// however Folio ends.
void stay(Copy &copy, bool stays) {
    if (copy.stays == stays)
        return;
    copy.stays = stays;
    ::chmod(QFile::encodeName(copy.folder).constData(), stays ? 01700 : 0700);
}

bool emptyFolder(const QString &path) {
    return QDir(path).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
}

// Writes the copy back when it changed since it was last written back. A
// copy that isn't there (an editor between its steps), isn't a regular file
// of the user's or is a link waits for its next change. One that couldn't
// be is kept in the user's own files and said once, and tried again only
// when it changes or `last`, as Folio quits.
void save(const std::shared_ptr<Copy> &copy, bool last = false) {
    const auto open = [&copy] {
        return ::open(QFile::encodeName(copy->copy).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    };
    int fd = open();
    // The last look gives an editor time for its next step, when it left
    // something there.
    if (fd < 0 && last && errno == ENOENT && !emptyFolder(copy->folder)) {
        QThread::msleep(300);
        fd = open();
    }
    if (fd < 0) {
        const int why = errno;
        // It's there but can't be read, so what it holds can't be told.
        if (last && why != ENOENT && why != ELOOP) {
            stay(*copy, true);
            QMutexLocker locker(&copiesLock);
            unsaid << Unlocked::tr("Couldn't save %1 in the unlocked folder: %2. Your changes are in %3.")
                          .arg(QFileInfo(copy->original).fileName(), qt_error_string(why), copy->copy);
        }
        return;
    }
    const auto closing = qScopeGuard([fd] { ::close(fd); });
    struct stat now;
    struct stat source;
    QString original;
    bool again, told;
    {
        QMutexLocker locker(&copiesLock);
        if (::fstat(fd, &now) != 0 || !S_ISREG(now.st_mode) || now.st_uid != ::getuid() || now.st_dev != copy->device
            || same(now, copy->seen))
            return;
        again = same(now, copy->tried);
        if (again && !last)
            return;
        told = copy->told;
        source = copy->source;
        original = copy->original;
    }
    if (Unlocked::replace(original, fd, &source)) {
        // What was kept of an earlier change is in the file by now.
        if (keptUntouched(*copy))
            QFile::remove(copy->kept);
        copy->kept.clear();
        stay(*copy, false);
        QMutexLocker locker(&copiesLock);
        copy->source = source;
        copy->seen = now;
        return;
    }
    const int why = errno;
    // Still being written: its next change is waited for.
    if (why == EAGAIN && !last)
        return;
    if (again && told && same(now, copy->keptOf) && keptUntouched(*copy))
        return;
    const QString name = QFileInfo(original).fileName();
    QString where = copy->copy;
    const bool saidWhere = again && told && copy->stays;
    const bool isKept = keep(*copy, name, fd);
    if (isKept) {
        where = copy->kept;
        copy->keptOf = now;
    }
    // With nowhere else to put it, it's left.
    stay(*copy, !isKept);
    if (saidWhere && !isKept)
        return;
    const QString problem =
        why == ESTALE
            ? Unlocked::tr("%1 changed in the unlocked folder after it was opened. Your changes are in %2.").arg(name, where)
            : Unlocked::tr("Couldn't save %1 in the unlocked folder: %2. Your changes are in %3.")
                  .arg(name, qt_error_string(why), where);
    {
        QMutexLocker locker(&copiesLock);
        copy->tried = now;
        // As Folio quits, stopAll() says it.
        copy->told = last;
        if (last) {
            unsaid << problem;
            return;
        }
    }
    // Said on the main thread, where the context lives, if it still does.
    QMetaObject::invokeMethod(Unlocked::instance(), [copy, problem] {
        {
            QMutexLocker locker(&copiesLock);
            copy->told = true;
        }
        if (copy->context && copy->unsaved)
            copy->unsaved(problem);
        else
            notifyUnsaved(problem);
    });
}

// Whether the copy can go: what it holds now is in the file or kept. When it
// changed since, or an editor is still at it, it stays, and that's said.
bool canGo(Copy &copy) {
    if (copy.stays)
        return false;
    struct stat now;
    const bool there = ::lstat(QFile::encodeName(copy.copy).constData(), &now) == 0;
    if (there ? S_ISLNK(now.st_mode) || same(now, copy.seen) || (same(now, copy.keptOf) && !copy.kept.isEmpty())
              : emptyFolder(copy.folder))
        return true;
    stay(copy, true);
    QMutexLocker locker(&copiesLock);
    unsaid << Unlocked::tr("Couldn't save %1 in the unlocked folder: %2. Your changes are in %3.")
                  .arg(QFileInfo(copy.original).fileName(), qt_error_string(EBUSY), there ? copy.copy : copy.folder);
    return false;
}

QFileSystemWatcher *copyWatcher() {
    static QFileSystemWatcher *watcher = [] {
        auto *made = new QFileSystemWatcher(Unlocked::instance());
        const auto changed = [](const QString &path) {
            QMutexLocker locker(&copiesLock);
            for (const auto &copy : std::as_const(copies))
                if (copy->settle && (copy->copy == path || copy->folder == path))
                    copy->settle->start();
        };
        QObject::connect(made, &QFileSystemWatcher::fileChanged, made, changed);
        QObject::connect(made, &QFileSystemWatcher::directoryChanged, made, changed);
        return made;
    }();
    return watcher;
}

// On the main thread: the copy's folder is watched for an editor that
// writes a new file in its place, and the copy for one that writes into it.
void watch(const std::shared_ptr<Copy> &copy) {
    // Folio may have begun to quit since it was made.
    {
        QMutexLocker locker(&copiesLock);
        if (!copies.contains(copy))
            return;
    }
    copy->settle = new QTimer(Unlocked::instance());
    copy->settle->setSingleShot(true);
    copy->settle->setInterval(300);
    QObject::connect(copy->settle, &QTimer::timeout, Unlocked::instance(), [copy] {
        // A new file in its place isn't watched yet: the watch may still be
        // on the one before.
        copyWatcher()->removePath(copy->copy);
        if (QFileInfo::exists(copy->copy))
            copyWatcher()->addPath(copy->copy);
        savers().start([copy] { save(copy); });
    });
    copyWatcher()->addPaths({copy->folder, copy->copy});
    // What changed before it was watched.
    copy->settle->start();
}

// Whether something is tracing Folio, any of its threads, which could read
// what it shows; or that can't be told.
bool traced() {
    const QDir threads("/proc/self/task");
    const QStringList ids = threads.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &id : ids) {
        QFile status(threads.filePath(id + "/status"));
        if (!status.open(QIODevice::ReadOnly)) {
            // One that has ended since.
            if (!threads.exists(id))
                continue;
            return true;
        }
        for (const QByteArray &line : status.readAll().split('\n'))
            if (line.startsWith("TracerPid:") && line.mid(10).trimmed() != "0")
                return true;
    }
    return ids.isEmpty();
}

// `path` by its real path, inside an unlocked folder: a link in it, or to it,
// may have led there.
QString realInside(const QString &path) {
    QString relative;
    Unlocked::Item item;
    const QString folder = QFileInfo(path).path();
    const auto session = find(folder, &relative);
    if (!session || !Unlocked::stat(folder, &item) || !item.ok || item.linkError)
        return path;
    const QString real = exactName(item.name);
    if (real.isNull())
        return path;
    QMutexLocker locker(&sessionsLock);
    return session->real + '/' + (real.isEmpty() ? real : real + '/') + QFileInfo(path).fileName();
}

// Whether the user could remove the folder at `path` once it's empty.
bool removable(const QString &path) {
    const QString parent = QFileInfo(path).path();
    const QByteArray encoded = QFile::encodeName(path), above = QFile::encodeName(parent);
    struct statx own{}, holds{};
    if (::statx(AT_FDCWD, encoded.constData(), AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS, &own) != 0
        || ::statx(AT_FDCWD, above.constData(), 0, STATX_BASIC_STATS, &holds) != 0
        || ::access(above.constData(), W_OK | X_OK) != 0)
        return false;
    errno = EPERM;
    constexpr auto fixed = STATX_ATTR_IMMUTABLE | STATX_ATTR_APPEND;
    if ((own.stx_attributes & (fixed | STATX_ATTR_MOUNT_ROOT)) || (holds.stx_attributes & fixed))
        return false;
    return !(holds.stx_mode & S_ISVTX) || own.stx_uid == ::getuid() || holds.stx_uid == ::getuid();
}

} // namespace

Unlocked *Unlocked::instance() {
    static Unlocked *unlocked = [] {
        auto *made = new Unlocked;
        if (auto *app = QCoreApplication::instance())
            connect(app, &QCoreApplication::aboutToQuit, made, &Unlocked::stopAll);
        return made;
    }();
    return unlocked;
}

void Unlocked::start(const QString &shown, const QString &real, QObject *context, const Done &done) {
    QPointer<QObject> guard(context);
    const auto answered = std::make_shared<bool>(false);
    const auto answer = [guard, done, answered](const QString &problem, bool dismissed) {
        if (*answered)
            return;
        *answered = true;
        if (guard)
            done(problem, dismissed);
    };
    // Being unlocked from another window: that one's password is enough, and
    // changed() says when it's ready.
    {
        QMutexLocker locker(&sessionsLock);
        for (const auto &session : std::as_const(sessions))
            if (session->real == QDir::cleanPath(real) && !session->ready) {
                locker.unlock();
                answer({}, true);
                return;
            }
    }
    // By its path: one found by $PATH could be anyone's.
    const QString helper = QStringLiteral(FOLIO_UNLOCK_HELPER), pkexec = QStringLiteral("/usr/bin/pkexec");
    if (command.isEmpty()) {
        for (const QString &program : {pkexec, helper})
            if (const QString problem = untrusted(program); !problem.isEmpty()) {
                answer(problem, false);
                return;
            }
    }
    // What Folio reads from the folder stays in Folio: no other program of
    // the user's may look into its memory from here on, and none may be
    // doing so already.
    if (::prctl(PR_SET_DUMPABLE, 0) != 0) {
        answer(qt_error_string(errno), false);
        return;
    }
    if (traced()) {
        answer(tr("another program is tracing Folio"), false);
        return;
    }
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) {
        answer(QString::fromLocal8Bit(::strerror(errno)), false);
        return;
    }
    auto session = std::make_shared<Session>();
    session->shown = QDir::cleanPath(shown);
    // Followed from here on when it's moved, on any thread.
    const QString folder = session->real = QDir::cleanPath(real);
    session->all << pair[0];
    session->idle << pair[0];
    {
        QMutexLocker locker(&sessionsLock);
        sessions << session;
    }
    const auto forget = [session] {
        end(*session);
        QMutexLocker locker(&sessionsLock);
        sessions.removeAll(session);
    };

    auto *process = new QProcess(instance());
    const QStringList run = command.isEmpty() ? QStringList{pkexec, helper} : command;
    process->setProgram(run.first());
    process->setArguments(run.mid(1) << folder);
    process->setStandardOutputFile(QProcess::nullDevice());
    // The helper's end of the pair becomes its standard input, the one
    // descriptor pkexec passes on; everything else of Folio's closes.
    // It's above the three standard ones, which QProcess sets up first.
    const int theirs = ::fcntl(pair[1], F_DUPFD_CLOEXEC, 3);
    ::close(pair[1]);
    process->setChildProcessModifier([theirs] { ::dup2(theirs, STDIN_FILENO); });

    auto *notifier = new QSocketNotifier(pair[0], QSocketNotifier::Read, process);
    const auto hear = [session, notifier, answer, forget, first = pair[0]] {
        notifier->setEnabled(false);
        char packet[1 + sizeof(std::int32_t)] = {};
        ssize_t size;
        do
            size = ::recv(first, packet, sizeof packet, MSG_DONTWAIT);
        while (size < 0 && errno == EINTR);
        if (size > 0 && packet[0] == P::Ready) {
            if (!connectMore(*session)) {
                forget();
                answer(tr("access denied"), false);
                return;
            }
            {
                QMutexLocker locker(&sessionsLock);
                session->ready = true;
            }
            emit instance()->changed();
            answer({}, false);
            return;
        }
        if (size == ssize_t(sizeof packet) && packet[0] == P::Failed) {
            std::int32_t error;
            std::memcpy(&error, packet + 1, sizeof error);
            forget();
            answer(error == EXDEV ? tr("it's on another drive") : qt_error_string(error), false);
        }
        // Otherwise the helper ended before it was ready: how, its exit says.
    };
    connect(notifier, &QSocketNotifier::activated, process, hear);
    connect(process, &QProcess::finished, instance(), [session, process, notifier, hear, answer, forget](int code, QProcess::ExitStatus status) {
        process->deleteLater();
        // Its end may be heard of before what it said.
        if (notifier->isEnabled())
            hear();
        bool ready;
        {
            QMutexLocker locker(&sessionsLock);
            ready = session->ready;
        }
        if (ready) {
            lose(session);
            return;
        }
        forget();
        // 126: the password prompt was dismissed; 127: not allowed.
        const QString said = QString::fromLocal8Bit(process->readAllStandardError()).trimmed().section('\n', -1);
        if (status == QProcess::NormalExit && code == 126)
            answer({}, true);
        else
            answer(said.isEmpty() ? tr("access denied") : said, false);
    });
    connect(process, &QProcess::errorOccurred, instance(), [process, answer, forget](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        process->deleteLater();
        forget();
        answer(process->errorString(), false);
    });
    process->start();
    ::close(theirs);
}

QString Unlocked::untrusted(const QString &path) {
    struct stat st;
    if (!path.startsWith('/') || ::lstat(QFile::encodeName(path).constData(), &st) != 0 || !S_ISREG(st.st_mode))
        return tr("%1 isn't installed.").arg(path);
    for (QString at = path;; at = QFileInfo(at).path()) {
        if (::lstat(QFile::encodeName(at).constData(), &st) != 0 || st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH))
            || S_ISLNK(st.st_mode))
            return tr("%1 could be changed by someone other than root.").arg(at);
        if (at == "/")
            return {};
    }
}

bool Unlocked::covers(const QString &path) {
    QString relative;
    return find(path, &relative) != nullptr;
}

bool Unlocked::contains(const QString &path) {
    QString relative;
    return find(path, &relative) && !relative.isEmpty();
}

bool Unlocked::leadsInto(const QString &path) {
    // Without one, nothing is looked at: the drive may be slow.
    {
        QMutexLocker locker(&sessionsLock);
        if (sessions.isEmpty())
            return false;
    }
    if (covers(path))
        return true;
    // What's beyond a link into one can't be seen, so as far as it can be.
    for (QString at = QDir::cleanPath(path); at.startsWith('/'); at = QFileInfo(at).path()) {
        const QFileInfo info(at);
        if (covers(info.symLinkTarget()))
            return true;
        if (const QString real = info.canonicalFilePath(); !real.isEmpty())
            return covers(real);
    }
    return false;
}

bool Unlocked::within(const QString &folder) {
    const QString base = QDir::cleanPath(folder);
    const QString prefix = base.endsWith('/') ? base : base + '/';
    QMutexLocker locker(&sessionsLock);
    return std::any_of(sessions.cbegin(), sessions.cend(), [&prefix](const auto &session) {
        return session->ready && (session->real.startsWith(prefix) || session->shown.startsWith(prefix));
    });
}

bool Unlocked::list(const QString &folder, const std::function<bool(Item &&)> &each) {
    return ask(folder, P::List, {}, each) || errno == ECANCELED;
}

bool Unlocked::list(const QString &folder, QVector<Item> *items, const std::function<bool()> &stop) {
    items->clear();
    return list(folder, [&](Item &&item) {
        items->push_back(std::move(item));
        return !stop || !stop();
    });
}

bool Unlocked::stat(const QString &path, Item *item) {
    bool got = false;
    const bool asked = ask(path, P::Stat, {}, [item, &got](Item &&read) {
        *item = std::move(read);
        return got = true;
    });
    if (asked && !got)
        errno = EIO;
    return asked && got;
}

int Unlocked::open(const QString &path) {
    int fd = -1;
    if (!ask(path, P::Open, {}, {}, &fd))
        return -1;
    if (fd < 0)
        errno = EIO;
    return fd;
}

bool Unlocked::makeFolder(const QString &path) {
    const bool made = ask(path, P::MakeFolder);
    if (made)
        emit instance()->changed();
    return made;
}

bool Unlocked::rename(const QString &from, const QString &to) {
    Item before, after;
    const bool known = stat(from, &before) && before.ok && !before.link;
    if (!ask(from, P::Rename, {to}))
        return false;
    moved(from, to);
    // Renaming a file isn't a change to what it holds. One made before that
    // still is.
    if (known && stat(to, &after) && after.ok && sameContents(before.st, after.st)
        && before.st.st_mode == after.st.st_mode && before.st.st_uid == after.st.st_uid && before.st.st_gid == after.st.st_gid) {
        QMutexLocker locker(&copiesLock);
        for (const auto &copy : std::as_const(copies))
            if (same(copy->source, before.st))
                copy->source = after.st;
    }
    emit instance()->changed();
    return true;
}

void Unlocked::moved(const QString &from, const QString &to) {
    {
        QMutexLocker locker(&sessionsLock);
        if (sessions.isEmpty())
            return;
    }
    const QString was = QDir::cleanPath(from), now = QDir::cleanPath(to);
    const auto follow = [](QString &path, const QString &was, const QString &now) {
        if (path == was || path.startsWith(was + '/'))
            path = now + path.mid(was.size());
    };
    // By its real path too, when the folder it's in was reached by a link.
    const auto real = [](const QString &path) {
        const QFileInfo info(path);
        return QDir(QFileInfo(info.path()).canonicalFilePath()).filePath(info.fileName());
    };
    const QString realWas = real(was), realNow = real(now);
    {
        QMutexLocker locker(&sessionsLock);
        for (const auto &session : std::as_const(sessions)) {
            follow(session->shown, was, now);
            follow(session->real, realWas, realNow);
        }
    }
    const QString insideWas = realInside(was), insideNow = realInside(now);
    QMutexLocker locker(&copiesLock);
    for (const auto &copy : std::as_const(copies)) {
        follow(copy->original, realWas, realNow);
        follow(copy->original, insideWas, insideNow);
    }
}

bool Unlocked::remove(const QString &path) {
    bool removed;
    if (contains(path)) {
        removed = ask(path, P::Remove);
    } else {
        const QByteArray encoded = QFile::encodeName(QDir::cleanPath(path));
        struct stat own;
        if (::lstat(encoded.constData(), &own) == 0 && S_ISLNK(own.st_mode)) {
            // A link to it goes alone.
            removed = ::unlink(encoded.constData()) == 0;
        } else {
            // Emptied only when it can go too, and it's still the folder
            // there when it does.
            QString relative;
            const auto session = find(path, &relative);
            removed = session && removable(QDir::cleanPath(path)) && ask(path, P::Remove)
                      && stillThere(*session, QDir::cleanPath(path)) && ::rmdir(encoded.constData()) == 0;
            // Nothing's left for its helpers to do.
            if (removed)
                lose(session);
        }
    }
    if (removed)
        emit instance()->changed();
    return removed;
}

bool Unlocked::replace(const QString &path, int fd, struct stat *known) {
    const QByteArray expected(reinterpret_cast<const char *>(known), sizeof *known);
    const bool replaced = ask(path, P::Replace, {}, [known](Item &&item) { *known = item.st; return true; }, nullptr, fd, expected);
    if (replaced)
        emit instance()->changed();
    return replaced;
}

bool Unlocked::isFolder(const QString &path) {
    if (!covers(path))
        return QFileInfo(path).isDir();
    Item item;
    return stat(path, &item) && item.ok && S_ISDIR(item.st.st_mode);
}

bool Unlocked::open(QFile &file, const QString &path) {
    if (!covers(path)) {
        file.setFileName(path);
        return file.open(QIODevice::ReadOnly);
    }
    const int fd = open(path);
    if (fd < 0)
        return false;
    if (file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle))
        return true;
    ::close(fd);
    return false;
}

// Removes what was made at `path`, open as `fd`, unless its name is
// another's by now.
static void unmake(const QString &path, int fd) {
    struct stat own, there;
    const QByteArray encoded = QFile::encodeName(path);
    if (::fstat(fd, &own) == 0 && ::lstat(encoded.constData(), &there) == 0 && own.st_dev == there.st_dev
        && own.st_ino == there.st_ino)
        ::unlink(encoded.constData());
}

bool Unlocked::copyOut(const QString &from, const QString &to, QString *error, const std::function<bool()> &stop,
                       std::atomic<qint64> *bytes, bool *made) {
    bool whole = true;
    QString problem;
    if (!copyTree(from, to, &problem, stop, bytes, made, &whole)) {
        // Empty when it was stopped, whatever was said of an item before.
        *error = problem;
        return false;
    }
    if (!whole)
        *error = QObject::tr("Some items weren't copied: links to folders or out of the unlocked folder, and what couldn't be read.");
    return true;
}

bool Unlocked::copyTree(const QString &from, const QString &to, QString *error, const std::function<bool()> &stop,
                        std::atomic<qint64> *bytes, bool *made, bool *whole) {
    if (made)
        *made = false;
    const QString name = QFileInfo(from).fileName();
    Item item;
    if (!stat(from, &item) || !item.ok) {
        *error = QObject::tr("Couldn't read %1.").arg(name);
        return false;
    }
    const mode_t mode = item.st.st_mode;
    if (S_ISDIR(mode)) {
        QVector<Item> items;
        if (!list(from, &items, stop)) {
            *error = QObject::tr("Couldn't read %1.").arg(name);
            return false;
        }
        if (stop && stop())
            return false;
        // The user's alone, as is each file: the folder it comes out of kept
        // everyone else away from it, whatever its own permissions.
        if (::mkdir(QFile::encodeName(to).constData(), 0700) != 0) {
            *error = QObject::tr("Couldn't create %1.").arg(QFileInfo(to).fileName());
            return false;
        }
        const int folder = ::open(QFile::encodeName(to).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const bool alone = onlyTheUsers(folder);
        if (folder >= 0)
            ::close(folder);
        if (!alone) {
            ::rmdir(QFile::encodeName(to).constData());
            *error = QObject::tr("Others could read %1 there, so it wasn't copied.").arg(name);
            return false;
        }
        if (made)
            *made = true;
        for (const Item &inside : std::as_const(items)) {
            if (stop && stop())
                return false;
            // What a link to a file inside leads to is copied; a link that
            // leads out or nowhere, a link to a folder (which could lead
            // back up, round and round), and anything but files and
            // folders, isn't.
            if (!inside.ok || inside.linkError || (inside.link && S_ISDIR(inside.st.st_mode))
                || (!S_ISDIR(inside.st.st_mode) && !S_ISREG(inside.st.st_mode))) {
                *whole = false;
                continue;
            }
            const QString itemName = exactName(inside.name);
            // A name that can't be read as text would be another item's.
            if (itemName.isNull()) {
                *error = QObject::tr("Couldn't copy %1.").arg(QFile::decodeName(inside.name));
                return false;
            }
            if (!copyTree(from + '/' + itemName, to + '/' + itemName, error, stop, bytes, nullptr, whole))
                return false;
        }
        return true;
    }
    // A link that leads out or nowhere, or something that isn't a file.
    if (!S_ISREG(mode)) {
        *error = QObject::tr("Couldn't copy %1.").arg(name);
        return false;
    }
    if (!copyFile(from, to, mode, error, stop, bytes))
        return false;
    if (made)
        *made = true;
    return true;
}

bool Unlocked::copyFile(const QString &from, const QString &to, mode_t mode, QString *error,
                        const std::function<bool()> &stop, std::atomic<qint64> *bytes) {
    const QString name = QFileInfo(from).fileName();
    QFile in;
    if (!open(in, from)) {
        *error = QObject::tr("Couldn't read %1.").arg(name);
        return false;
    }
    // Made the user's alone, so there's no moment when it's anyone else's.
    const int fd = ::open(QFile::encodeName(to).constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                          S_IRUSR | S_IWUSR | (mode & S_IXUSR));
    QFile out;
    if (fd < 0 || !out.open(fd, QIODevice::WriteOnly, QFileDevice::AutoCloseHandle)) {
        if (fd >= 0) {
            unmake(to, fd);
            ::close(fd);
        }
        *error = QObject::tr("Couldn't create %1.").arg(QFileInfo(to).fileName());
        return false;
    }
    if (!onlyTheUsers(fd)) {
        unmake(to, fd);
        *error = QObject::tr("Others could read %1 there, so it wasn't copied.").arg(name);
        return false;
    }
    QByteArray chunk(1 << 20, Qt::Uninitialized);
    for (;;) {
        if (stop && stop()) {
            unmake(to, fd);
            return false;
        }
        const qint64 read = in.read(chunk.data(), chunk.size());
        if (read == 0)
            break;
        if (read < 0 || out.write(chunk.constData(), read) != read) {
            unmake(to, fd);
            *error = QObject::tr("Couldn't copy %1.").arg(name);
            return false;
        }
        if (bytes)
            *bytes += read;
    }
    if (!out.flush()) {
        unmake(to, fd);
        *error = QObject::tr("Couldn't copy %1.").arg(name);
        return false;
    }
    return true;
}

QString Unlocked::unsavedFolder() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/folio/unsaved";
}

QString Unlocked::shareable(const QString &path, QString *problem, const QPointer<QObject> &context,
                            const std::function<void(const QString &)> &unsaved, const std::function<bool()> &stop,
                            std::atomic<qint64> *bytes) {
    if (!covers(path))
        return path;
    // As it was before it's copied: a change made to it meanwhile isn't
    // written over.
    Item original;
    if (!stat(path, &original) || !original.ok) {
        *problem = QObject::tr("Couldn't read %1.").arg(QFileInfo(path).fileName());
        return {};
    }
    // Changes to what's in a folder's copy couldn't all be written back.
    if (S_ISDIR(original.st.st_mode)) {
        *problem = tr("A folder in an unlocked folder can't be opened in another app.");
        return {};
    }
    // Where it really is, for a link to it or one on the way; by the link when
    // text can't hold its name.
    QString file = QDir::cleanPath(path), relative;
    if (const auto session = find(file, &relative)) {
        const QString real = exactName(original.name);
        QMutexLocker locker(&sessionsLock);
        file = session->real + '/' + (real.isEmpty() ? relative : real);
    }
    // Opened before, and neither it nor its copy changed since: the same copy.
    {
        QMutexLocker locker(&copiesLock);
        struct stat now;
        for (const auto &copy : std::as_const(copies))
            if (copy->original == file && same(copy->source, original.st)
                && ::lstat(QFile::encodeName(copy->copy).constData(), &now) == 0 && same(now, copy->seen))
                return copy->copy;
    }
    const QString root = makeCopiesRoot();
    if (root.isEmpty()) {
        *problem = QObject::tr("Couldn't copy %1.").arg(QFileInfo(path).fileName());
        return {};
    }
    // The runtime folder is small, and other apps need it too.
    if (QStorageInfo(root).bytesAvailable() / 2 < original.st.st_size) {
        *problem = tr("There isn't enough free space to open %1.").arg(QFileInfo(path).fileName());
        return {};
    }
    // Each in a folder of its own, so the copy keeps the file's name.
    QByteArray folder = QFile::encodeName(root + "/XXXXXX");
    if (!::mkdtemp(folder.data())) {
        *problem = QObject::tr("Couldn't copy %1.").arg(QFileInfo(path).fileName());
        return {};
    }
    const QString copy = QFile::decodeName(folder) + '/' + QFileInfo(path).fileName();
    QString error;
    // The file alone: a folder put in its place since isn't handed over.
    if (!copyFile(path, copy, original.st.st_mode, &error, stop, bytes)) {
        QDir(QFile::decodeName(folder)).removeRecursively();
        *problem = error;
        return {};
    }
    // Its changes go back to it.
    struct stat made;
    if (S_ISREG(original.st.st_mode) && ::lstat(QFile::encodeName(copy).constData(), &made) == 0) {
        auto watched = std::make_shared<Copy>();
        watched->copy = copy;
        watched->folder = QFile::decodeName(folder);
        watched->original = file;
        watched->source = original.st;
        watched->seen = made;
        watched->device = made.st_dev;
        watched->context = context;
        watched->unsaved = unsaved;
        {
            QMutexLocker locker(&copiesLock);
            copies << watched;
        }
        QMetaObject::invokeMethod(instance(), [watched] { watch(watched); });
    }
    return copy;
}

void Unlocked::saveCopies() {
    QList<std::shared_ptr<Copy>> all;
    {
        QMutexLocker locker(&copiesLock);
        all = copies;
    }
    // After what's under way, each once more. A few seconds at most: ending
    // the helpers then ends what's still being written, which leaves the
    // file as it was, and the change is kept in the user's own files.
    for (const auto &copy : std::as_const(all))
        savers().start([copy] { save(copy, true); });
    savers().waitForDone(5000);
}

bool Unlocked::isCopy(const QString &path) {
    const QString root = copiesRoot();
    return !root.isEmpty() && path.startsWith(root + '/');
}

void Unlocked::stopAll() {
    // What was saved in another app a moment ago isn't lost.
    saveCopies();
    QList<std::shared_ptr<Session>> ended;
    {
        QMutexLocker locker(&sessionsLock);
        ended.swap(sessions);
    }
    // Shutting down Folio's ends is what ends each helper, at once, even
    // with a request under way.
    for (const auto &session : std::as_const(ended))
        end(*session);
    // What couldn't be written back in time is kept before the copies go.
    savers().waitForDone();
    QList<std::shared_ptr<Copy>> forgotten;
    {
        QMutexLocker locker(&copiesLock);
        forgotten.swap(copies);
    }
    for (const auto &copy : std::as_const(forgotten)) {
        delete copy->settle;
        copy->settle = nullptr;
        copyWatcher()->removePaths({copy->copy, copy->folder});
    }
    // One still asking for the password is let go of: pkexec, still the
    // user's, is stopped, and a helper it starts finds its socket closed.
    for (QProcess *process : instance()->findChildren<QProcess *>()) {
        process->disconnect();
        process->kill();
        // One root already runs can't be stopped: it goes with Folio, which
        // doesn't wait for it.
        if (process->waitForFinished(1000))
            delete process;
        else
            process->setParent(nullptr);
    }
    // Each looked at once more as it goes: another app may have saved it
    // while the others were written back.
    for (const auto &copy : std::as_const(forgotten)) {
        if (!copy->stays)
            save(copy, true);
        if (canGo(*copy))
            removeCopy(copy->folder);
    }
    if (const QString root = copiesRoot(); !root.isEmpty())
        clearCopies(root);
    QStringList problems;
    {
        QMutexLocker locker(&copiesLock);
        problems.swap(unsaid);
    }
    for (const QString &problem : std::as_const(problems))
        notifyUnsaved(problem);
}
