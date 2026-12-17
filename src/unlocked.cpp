#include "unlocked.h"
#include "unlockprotocol.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QMutex>
#include <QWaitCondition>
#include <QPointer>
#include <QProcess>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QThreadPool>
#include <QTimer>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace P = UnlockProtocol;

namespace {

struct Session {
    QString shown, real;
    // Answered with Ready: until then, nothing is asked. Guarded by
    // sessionsLock.
    bool ready = false;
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

// Where `path` is in a folder unlocked and ready, from it: empty for the
// folder itself.
std::shared_ptr<Session> find(const QString &path, QString *relative) {
    if (!path.startsWith('/'))
        return {};
    const QString clean = QDir::cleanPath(path);
    QMutexLocker locker(&sessionsLock);
    for (const auto &session : std::as_const(sessions)) {
        if (!session->ready)
            continue;
        for (const QString &base : {session->real, session->shown}) {
            if (clean == base) {
                relative->clear();
                return session;
            }
            if (clean.startsWith(base + '/')) {
                *relative = clean.mid(base.size() + 1);
                return session;
            }
        }
    }
    return {};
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

int take(Session &session) {
    QMutexLocker locker(&session.lock);
    while (!session.ended && session.idle.isEmpty())
        session.freed.wait(&session.lock);
    return session.ended ? -1 : session.idle.takeLast();
}

void giveBack(Session &session, int fd) {
    QMutexLocker locker(&session.lock);
    session.idle << fd;
    session.freed.wakeOne();
}

// Sends `packet` on `fd`, with a descriptor when `passing` isn't -1, and
// reads the answer: each 'E' goes to `each`, and a descriptor sent with 'K'
// to `received`. 0, or the errno it failed with; -1 when the helper can't
// be talked to any more.
int exchange(int fd, const QByteArray &packet, int passing, const std::function<void(Unlocked::Item &&)> &each,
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
    if (::sendmsg(fd, &request, MSG_NOSIGNAL) != packet.size())
        return -1;
    std::vector<char> buffer(P::maxPacket);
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
            return 0;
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
            if (each)
                each(std::move(item));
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

// Asks the helper; each 'E' goes to `each`, and a descriptor sent with 'K'
// to `received`. False with errno set when it fails.
bool ask(const QString &path, char op, const QStringList &more = {},
         const std::function<void(Unlocked::Item &&)> &each = {}, int *received = nullptr, int passing = -1) {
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
    giveBack(*session, fd);
    if (result < 0) {
        lose(session);
        errno = EIO;
        return false;
    }
    errno = result;
    return result == 0;
}

// The helper's own connection is ready: it starts the others.
bool connectMore(Session &session) {
    const int first = session.all.first();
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

QString copiesRoot() {
    return QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/folio-unlocked-"
           + QString::number(QCoreApplication::applicationPid());
}

// Copies left by a Folio whose watch didn't run; a reboot or logout clears
// them too.
void sweepCopies() {
    const QDir runtime(QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation));
    for (const QString &name : runtime.entryList({"folio-unlocked-*"}, QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool number = false;
        const pid_t pid = name.mid(int(qstrlen("folio-unlocked-"))).toInt(&number);
        if (number && pid != QCoreApplication::applicationPid() && ::kill(pid, 0) != 0 && errno == ESRCH)
            QDir(runtime.filePath(name)).removeRecursively();
    }
}

// The copies go when Folio does, however it ends: a shell waits for the end
// of a pipe only Folio holds, which the kernel closes with it.
void watchCopies(const QString &root) {
    static std::once_flag once;
    std::call_once(once, [&root] {
        int pipe[2];
        if (::pipe2(pipe, O_CLOEXEC) != 0)
            return;
        const QByteArray folder = QFile::encodeName(root);
        const char *argv[] = {"sh", "-c", "read -r _; rm -rf -- \"$1\"", "sh", folder.constData(), nullptr};
        const pid_t pid = ::fork();
        if (pid == 0) {
            ::dup2(pipe[0], STDIN_FILENO);
            ::execv("/bin/sh", const_cast<char *const *>(argv));
            ::_exit(127);
        }
        ::close(pipe[0]);
        if (pid < 0)
            ::close(pipe[1]);
    });
}

// A copy of a file another app was given, whose changes go back to it.
struct Copy {
    QString copy, folder, original;
    // The original when the copy was made or last written back, the copy
    // then, and the copy when it last couldn't be written back. Guarded by
    // copiesLock.
    struct stat source{}, seen{}, tried{};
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

bool same(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size
           && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
           && a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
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

// Writes the copy back when it changed since it was last written back. A
// copy that isn't there (an editor between its steps), isn't a regular file
// of the user's or is a link waits for its next change. One that couldn't
// be is said once, and tried again only when it changes or `last`, as Folio
// quits.
void save(const std::shared_ptr<Copy> &copy, bool last = false) {
    const int fd = ::open(QFile::encodeName(copy->copy).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;
    struct stat now;
    struct stat source;
    {
        QMutexLocker locker(&copiesLock);
        if (::fstat(fd, &now) != 0 || !S_ISREG(now.st_mode) || now.st_uid != ::getuid() || now.st_dev != copy->device
            || same(now, copy->seen) || (!last && same(now, copy->tried))) {
            ::close(fd);
            return;
        }
        source = copy->source;
    }
    const QString name = QFileInfo(copy->original).fileName();
    const auto couldnt = [&name] {
        return Unlocked::tr("Couldn't save %1 in the unlocked folder: %2")
            .arg(name, QString::fromLocal8Bit(::strerror(errno)));
    };
    QString problem;
    Unlocked::Item item;
    if (!Unlocked::stat(copy->original, &item) || !item.ok)
        problem = couldnt();
    else if (!same(item.st, source))
        problem = Unlocked::tr("%1 changed in the unlocked folder after it was opened, so the changes weren't saved there.")
                      .arg(name);
    else if (!Unlocked::replace(copy->original, fd))
        problem = couldnt();
    else if (Unlocked::stat(copy->original, &item) && item.ok) {
        QMutexLocker locker(&copiesLock);
        copy->source = item.st;
    }
    ::close(fd);
    {
        QMutexLocker locker(&copiesLock);
        (problem.isEmpty() ? copy->seen : copy->tried) = now;
    }
    // Said on the main thread, where the context lives, if it still does.
    if (!problem.isEmpty() && copy->unsaved)
        QMetaObject::invokeMethod(Unlocked::instance(), [context = copy->context, unsaved = copy->unsaved, problem] {
            if (context)
                unsaved(problem);
        });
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
    copy->settle = new QTimer(Unlocked::instance());
    copy->settle->setSingleShot(true);
    copy->settle->setInterval(300);
    QObject::connect(copy->settle, &QTimer::timeout, Unlocked::instance(), [copy] {
        // A new file in its place isn't watched yet.
        if (QFileInfo::exists(copy->copy))
            copyWatcher()->addPath(copy->copy);
        savers().start([copy] { save(copy); });
    });
    copyWatcher()->addPaths({copy->folder, copy->copy});
}

// Whether something is tracing Folio, which could read what it shows.
bool traced() {
    QFile status("/proc/self/status");
    if (!status.open(QIODevice::ReadOnly))
        return false;
    for (const QByteArray &line : status.readAll().split('\n'))
        if (line.startsWith("TracerPid:"))
            return line.mid(10).trimmed() != "0";
    return false;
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
    const QString helper = QStringLiteral(FOLIO_UNLOCK_HELPER);
    if (command.isEmpty()) {
        if (const QString problem = untrusted(helper); !problem.isEmpty()) {
            answer(problem, false);
            return;
        }
    }
    // What Folio reads from the folder stays in Folio: no other program of
    // the user's may look into its memory from here on, and none may be
    // doing so already.
    ::prctl(PR_SET_DUMPABLE, 0);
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
    session->real = QDir::cleanPath(real);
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
    const QStringList run = command.isEmpty() ? QStringList{"pkexec", helper} : command;
    process->setProgram(run.first());
    process->setArguments(run.mid(1) << session->real);
    process->setStandardOutputFile(QProcess::nullDevice());
    // The helper's end of the pair becomes its standard input, the one
    // descriptor pkexec passes on; everything else of Folio's closes.
    const int theirs = pair[1];
    process->setChildProcessModifier([theirs] { ::dup2(theirs, STDIN_FILENO); });

    auto *notifier = new QSocketNotifier(pair[0], QSocketNotifier::Read, process);
    connect(notifier, &QSocketNotifier::activated, process, [session, notifier, answer, forget, first = pair[0]] {
        notifier->setEnabled(false);
        char packet[1 + sizeof(std::int32_t)] = {};
        ssize_t size;
        do
            size = ::recv(first, packet, sizeof packet, 0);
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
            answer({}, false);
            return;
        }
        if (size > 0 && packet[0] == P::Failed) {
            std::int32_t error;
            std::memcpy(&error, packet + 1, sizeof error);
            answer(QString::fromLocal8Bit(::strerror(error)), false);
        }
        // Otherwise the helper ended before it was ready: how, its exit says.
    });
    connect(process, &QProcess::finished, instance(), [session, process, answer, forget](int code, QProcess::ExitStatus status) {
        process->deleteLater();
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
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0 || !S_ISREG(st.st_mode))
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

bool Unlocked::list(const QString &folder, QVector<Item> *items) {
    items->clear();
    return ask(folder, P::List, {}, [items](Item &&item) { items->push_back(std::move(item)); });
}

bool Unlocked::stat(const QString &path, Item *item) {
    bool got = false;
    const bool asked = ask(path, P::Stat, {}, [item, &got](Item &&read) {
        *item = std::move(read);
        got = true;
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
    const bool renamed = ask(from, P::Rename, {to});
    if (renamed)
        emit instance()->changed();
    return renamed;
}

bool Unlocked::remove(const QString &path) {
    const bool removed = ask(path, P::Remove);
    if (removed)
        emit instance()->changed();
    return removed;
}

bool Unlocked::replace(const QString &path, int fd) {
    const bool replaced = ask(path, P::Replace, {}, {}, nullptr, fd);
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

bool Unlocked::copyOut(const QString &from, const QString &to, QString *error, const std::function<bool()> &stop,
                       std::atomic<qint64> *bytes) {
    const QString name = QFileInfo(from).fileName();
    Item item;
    if (!stat(from, &item) || !item.ok) {
        *error = QObject::tr("Couldn't read %1.").arg(name);
        return false;
    }
    const mode_t mode = item.st.st_mode;
    if (S_ISDIR(mode)) {
        QVector<Item> items;
        if (!list(from, &items)) {
            *error = QObject::tr("Couldn't read %1.").arg(name);
            return false;
        }
        // Private while it fills, then with the folder's own permissions.
        if (::mkdir(QFile::encodeName(to).constData(), 0700) != 0) {
            *error = QObject::tr("Couldn't create %1.").arg(QFileInfo(to).fileName());
            return false;
        }
        for (const Item &inside : std::as_const(items)) {
            if (stop && stop())
                return false;
            // What a link to a file inside leads to is copied; a link that
            // leads out or nowhere, a link to a folder (which could lead
            // back up, round and round), and anything but files and
            // folders, isn't.
            if (!inside.ok || inside.linkError || (inside.link && S_ISDIR(inside.st.st_mode))
                || (!S_ISDIR(inside.st.st_mode) && !S_ISREG(inside.st.st_mode)))
                continue;
            const QString itemName = QFile::decodeName(inside.name);
            if (!copyOut(from + '/' + itemName, to + '/' + itemName, error, stop, bytes))
                return false;
        }
        ::chmod(QFile::encodeName(to).constData(), (mode & 07777) | S_IRWXU);
        return true;
    }
    if (!S_ISREG(mode))
        return true;
    QFile in;
    if (!open(in, from)) {
        *error = QObject::tr("Couldn't read %1.").arg(name);
        return false;
    }
    QFile out(to);
    if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        *error = QObject::tr("Couldn't create %1.").arg(QFileInfo(to).fileName());
        return false;
    }
    // The owner's alone until it's whole, then as private as the original,
    // and always the user's to read and change.
    out.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    QByteArray chunk(1 << 20, Qt::Uninitialized);
    for (;;) {
        if (stop && stop()) {
            out.remove();
            return false;
        }
        const qint64 read = in.read(chunk.data(), chunk.size());
        if (read == 0)
            break;
        if (read < 0 || out.write(chunk.constData(), read) != read) {
            out.remove();
            *error = QObject::tr("Couldn't copy %1.").arg(name);
            return false;
        }
        if (bytes)
            *bytes += read;
    }
    if (!out.flush()) {
        out.remove();
        *error = QObject::tr("Couldn't copy %1.").arg(name);
        return false;
    }
    ::fchmod(out.handle(), (mode & 0777) | S_IRUSR | S_IWUSR);
    return true;
}

QString Unlocked::shareable(const QString &path, QString *problem, QObject *context,
                            const std::function<void(const QString &)> &unsaved) {
    if (!covers(path))
        return path;
    // As it was before it's copied: a change made to it meanwhile isn't
    // written over.
    Item original;
    if (!stat(path, &original) || !original.ok) {
        *problem = QObject::tr("Couldn't read %1.").arg(QFileInfo(path).fileName());
        return {};
    }
    sweepCopies();
    const QString root = copiesRoot();
    QDir().mkpath(root);
    ::chmod(QFile::encodeName(root).constData(), 0700);
    watchCopies(root);
    // Each in a folder of its own, so the copy keeps the file's name.
    QByteArray folder = QFile::encodeName(root + "/XXXXXX");
    if (!::mkdtemp(folder.data())) {
        *problem = QObject::tr("Couldn't copy %1.").arg(QFileInfo(path).fileName());
        return {};
    }
    const QString copy = QFile::decodeName(folder) + '/' + QFileInfo(path).fileName();
    QString error;
    if (!copyOut(path, copy, &error)) {
        QDir(QFile::decodeName(folder)).removeRecursively();
        *problem = error;
        return {};
    }
    // A file, not a link to one: its changes go back to it.
    struct stat made;
    if (S_ISREG(original.st.st_mode) && !original.link && ::lstat(QFile::encodeName(copy).constData(), &made) == 0) {
        auto watched = std::make_shared<Copy>();
        watched->copy = copy;
        watched->folder = QFile::decodeName(folder);
        watched->original = QDir::cleanPath(path);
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
    // file as it was.
    for (const auto &copy : std::as_const(all))
        savers().start([copy] { save(copy, true); });
    savers().waitForDone(5000);
}

bool Unlocked::isCopy(const QString &path) {
    return path.startsWith(copiesRoot() + '/');
}

void Unlocked::stopAll() {
    // What was saved in another app a moment ago isn't lost.
    saveCopies();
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
    QList<std::shared_ptr<Session>> ended;
    {
        QMutexLocker locker(&sessionsLock);
        ended.swap(sessions);
    }
    // Shutting down Folio's ends is what ends each helper, at once, even
    // with a request under way.
    for (const auto &session : std::as_const(ended))
        end(*session);
    // One still asking for the password is let go of: pkexec, still the
    // user's, is stopped, and a helper it starts finds its socket closed.
    for (QProcess *process : instance()->findChildren<QProcess *>()) {
        process->disconnect();
        process->kill();
        process->waitForFinished(1000);
        delete process;
    }
    QDir(copiesRoot()).removeRecursively();
}
