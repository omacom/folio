#include "mounter.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QPointer>
#include <QTimer>
#include <QUrl>
#include <cerrno>
#include <chrono>
#include <future>
#include <memory>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

struct MounterCallbacks {
    // GMountOperation's own handlers run after these and answer
    // "unhandled" at once, which GVfs reports as a cancelled login; stopping
    // the emission leaves the operation waiting for the user's reply.

    // GVfs's SFTP backend asks two questions, about a host seen for the
    // first time and about a host whose key differs from the key for its IP
    // address, and both list "Log In Anyway" first. A verified machine (one
    // on a tailnet, reached over WireGuard and already authenticated by
    // Tailscale) gets yes. A changed key for a known machine never gets
    // here: ssh refuses it outright. Any other server's questions (a WebDAV
    // server's certificate that can't be verified, too) are the user's.
    static void question(GMountOperation *op, const char *message, const char **choices, gpointer data) {
        g_signal_stop_emission_by_name(op, "ask-question");
        auto *self = static_cast<Mounter *>(data);
        if (self->m_verified) {
            g_mount_operation_set_choice(op, 0);
            g_mount_operation_reply(op, G_MOUNT_OPERATION_HANDLED);
            return;
        }
        self->m_prompt = QString::fromUtf8(message).trimmed();
        self->m_choices.clear();
        for (const char **choice = choices; choice && *choice; ++choice)
            self->m_choices << QString::fromUtf8(*choice);
        self->setAsking(true);
    }

    static void password(GMountOperation *op, const char *message, const char *user, const char *domain,
                         GAskPasswordFlags flags, gpointer data) {
        g_signal_stop_emission_by_name(op, "ask-password");
        auto *self = static_cast<Mounter *>(data);
        self->m_prompt = QString::fromUtf8(message).trimmed();
        self->m_user = QString::fromUtf8(user ? user : "");
        self->m_needsDomain = (flags & G_ASK_PASSWORD_NEED_DOMAIN) != 0;
        self->m_domain = QString::fromUtf8(domain ? domain : "");
        self->m_guestAllowed = (flags & G_ASK_PASSWORD_ANONYMOUS_SUPPORTED) != 0;
        self->m_canRemember = (flags & G_ASK_PASSWORD_SAVING_SUPPORTED) != 0;
        self->m_choices.clear();
        self->setAsking(true);
    }

    // GVfs gave up waiting for an answer.
    static void aborted(GMountOperation *, gpointer data) {
        static_cast<Mounter *>(data)->setAsking(false);
    }

    static void mounted(GObject *source, GAsyncResult *result, gpointer data) {
        auto *guard = static_cast<QPointer<Mounter> *>(data);
        Mounter *self = guard->data();
        delete guard;
        GError *error = nullptr;
        const bool ok = g_file_mount_enclosing_volume_finish(G_FILE(source), result, &error);
        if (self) {
            // Mounted earlier (by Folio or another app) is as good as now.
            const bool already = error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED);
            if (ok || already) {
                char *path = g_file_get_path(G_FILE(source));
                const QString local = QString::fromUtf8(path ? path : "");
                g_free(path);
                // Where GVfs put it, for the address it was asked for: only
                // SFTP's folder can be worked out ahead of time.
                if (local.startsWith(Mounter::root() + "/"))
                    Mounter::known()[self->m_url] = local;
                self->finish();
                if (local.isEmpty())
                    emit self->failed(QObject::tr("GVfs gave no local folder for the mount"));
                else
                    emit self->mounted(local);
            } else {
                const bool cancelled = error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED);
                const QString message = cancelled ? QString() : QString::fromUtf8(error ? error->message : "");
                self->finish();
                emit self->failed(message);
            }
        }
        if (error)
            g_error_free(error);
    }
};

Mounter::Mounter(QObject *parent) : QObject(parent) {}

Mounter::~Mounter() {
    // A prompt nobody will answer any more would keep GVfs waiting.
    cancel();
    if (m_operation)
        g_signal_handlers_disconnect_by_data(m_operation, this);
    finish();
}

QString Mounter::root() {
    return QStringLiteral("/run/user/%1/gvfs").arg(getuid());
}

QHash<QString, QString> &Mounter::known() {
    static QHash<QString, QString> roots;
    return roots;
}

namespace {
Mounter::Looker &lookerInstead() {
    static Mounter::Looker looker;
    return looker;
}
} // namespace

void Mounter::setLooker(Looker looker) {
    lookerInstead() = std::move(looker);
}

bool Mounter::isSilence(int problem) {
    switch (problem) {
    case EIO:
    case ETIMEDOUT:
    case ENOTCONN:
    case ECONNABORTED:
    case ECONNREFUSED:
    case ECONNRESET:
    case EHOSTDOWN:
    case EHOSTUNREACH:
    case ENETDOWN:
    case ENETUNREACH:
        return true;
    default:
        return false;
    }
}

void Mounter::look(const QString &path, QObject *context, std::function<void(int)> done) {
    auto answer = std::make_shared<std::promise<int>>();
    std::shared_future<int> problem = answer->get_future().share();
    // Not one of the pool's: there's no calling it off, and neither the
    // pool's other work nor quitting should wait for it.
    std::thread([answer, path, looker = lookerInstead()] {
        struct stat there;
        answer->set_value(looker ? looker(path) : ::stat(QFile::encodeName(path).constData(), &there) == 0 ? 0 : errno);
    }).detach();
    // A server that's there answers before anyone would notice a wait.
    if (problem.wait_for(std::chrono::milliseconds(50)) == std::future_status::ready) {
        done(problem.get());
        return;
    }
    auto *timer = new QTimer(context);
    QElapsedTimer since;
    since.start();
    QObject::connect(timer, &QTimer::timeout, context, [timer, problem, since, done = std::move(done)] {
        const bool answered = problem.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        if (!answered && since.elapsed() < patience)
            return;
        timer->stop();
        timer->deleteLater();
        done(answered ? problem.get() : ETIMEDOUT);
    });
    timer->start(50);
}

QString Mounter::folderFor(const QString &url) {
    const QUrl parsed(url);
    if (parsed.scheme() != "sftp" || parsed.host().isEmpty())
        return known().value(url).section('/', 0, 5);
    // GVfs keeps a mount's parts sorted by key: host, port, user.
    return root() + "/sftp:host=" + parsed.host() + (parsed.port() < 0 ? QString() : ",port=" + QString::number(parsed.port()))
           + (parsed.userName().isEmpty() ? QString() : ",user=" + parsed.userName());
}

QString Mounter::destinationFor(const QString &url) {
    if (known().contains(url))
        return known().value(url);
    const QString mount = folderFor(url);
    // The address's path is read from the server's top, where ".." goes no
    // higher, as GVfs reads it. Joined first and cleaned after, it would
    // climb out of the mount to a local folder ("sftp://nas/../../tmp");
    // QDir::cleanPath keeps a leading "..", so the steps are taken here.
    if (mount.isEmpty())
        return {};
    QStringList parts;
    for (const QString &part : QUrl(url).path().split('/', Qt::SkipEmptyParts)) {
        if (part == "..") {
            if (!parts.isEmpty())
                parts.removeLast();
        } else if (part != ".") {
            parts << part;
        }
    }
    return parts.isEmpty() ? mount : mount + '/' + parts.join('/');
}

void Mounter::mount(const QString &uri, bool verified) {
    if (m_operation)
        return;
    m_verified = verified;
    m_url = uri;
    GFile *file = g_file_new_for_uri(uri.toUtf8().constData());
    m_operation = g_mount_operation_new();
    g_signal_connect(m_operation, "ask-question", G_CALLBACK(MounterCallbacks::question), this);
    g_signal_connect(m_operation, "ask-password", G_CALLBACK(MounterCallbacks::password), this);
    g_signal_connect(m_operation, "aborted", G_CALLBACK(MounterCallbacks::aborted), this);
    // Qt runs on GLib's main loop on Linux, so the reply arrives on the UI
    // thread like any other event. The window can close before GVfs answers,
    // and GIO calls back regardless, so the callback gets a guard, not `this`.
    g_file_mount_enclosing_volume(file, G_MOUNT_MOUNT_NONE, m_operation, nullptr,
                                  MounterCallbacks::mounted, new QPointer<Mounter>(this));
    // The pending mount holds its own reference to the file.
    g_object_unref(file);
}

void Mounter::providePassword(const QString &user, const QString &password,
                              const QString &domain, bool remember) {
    if (!m_operation || !m_asking)
        return;
    const bool savePermanently = remember && m_canRemember;
    // GVfs asks again on the same operation after a failed login, so a
    // domain cleared since then is set empty rather than left as it was.
    const bool setDomain = m_needsDomain;
    setAsking(false);
    g_mount_operation_set_anonymous(m_operation, FALSE);
    if (!user.isEmpty())
        g_mount_operation_set_username(m_operation, user.toUtf8().constData());
    if (setDomain)
        g_mount_operation_set_domain(m_operation, domain.toUtf8().constData());
    g_mount_operation_set_password(m_operation, password.toUtf8().constData());
    g_mount_operation_set_password_save(m_operation,
                                        savePermanently ? G_PASSWORD_SAVE_PERMANENTLY
                                                        : G_PASSWORD_SAVE_FOR_SESSION);
    g_mount_operation_reply(m_operation, G_MOUNT_OPERATION_HANDLED);
}

void Mounter::connectAsGuest() {
    if (!m_operation || !m_asking || !m_guestAllowed)
        return;
    setAsking(false);
    g_mount_operation_set_anonymous(m_operation, TRUE);
    g_mount_operation_reply(m_operation, G_MOUNT_OPERATION_HANDLED);
}

void Mounter::choose(int choice) {
    if (!m_operation || !m_asking || choice < 0 || choice >= m_choices.size())
        return;
    setAsking(false);
    g_mount_operation_set_choice(m_operation, choice);
    g_mount_operation_reply(m_operation, G_MOUNT_OPERATION_HANDLED);
}

void Mounter::cancel() {
    if (!m_operation || !m_asking)
        return;
    setAsking(false);
    g_mount_operation_reply(m_operation, G_MOUNT_OPERATION_ABORTED);
}

void Mounter::setAsking(bool asking) {
    m_asking = asking;
    if (!asking) {
        m_prompt.clear();
        m_needsDomain = false;
        m_domain.clear();
        m_guestAllowed = false;
        m_canRemember = false;
        m_choices.clear();
    }
    emit askingChanged();
}

void Mounter::finish() {
    if (m_asking)
        setAsking(false);
    if (m_operation) {
        g_object_unref(m_operation);
        m_operation = nullptr;
    }
}
