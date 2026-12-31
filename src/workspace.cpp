#include "workspace.h"

#include <QCoreApplication>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QSettings>

#include "windows.h"

static const QString servicePrefix = QStringLiteral("org.omarchy.folio.Windows.p");
static const QString objectPath = QStringLiteral("/org/omarchy/folio/Windows");
static const QString interfaceName = QStringLiteral("org.omarchy.folio.Windows");

WorkspaceService::WorkspaceService(Windows *windows, const QDBusConnection &bus, QObject *parent)
    : QDBusAbstractAdaptor(parent), m_windows(windows), m_bus(bus) {}

bool WorkspaceService::registerOn(Windows *windows, QDBusConnection bus) {
    if (!bus.isConnected())
        return false;
    auto *object = new QObject(windows);
    new WorkspaceService(windows, bus, object);
    if (bus.registerObject(objectPath, object)
        && bus.registerService(servicePrefix + QString::number(QCoreApplication::applicationPid())))
        return true;
    delete object;
    return false;
}

QDBusMessage WorkspaceService::showMessage(qint64 pid, const QString &folder, const QString &select,
                                           Windows::Asked asked) {
    QDBusMessage message = QDBusMessage::createMethodCall(servicePrefix + QString::number(pid), objectPath,
                                                          interfaceName, QStringLiteral("Show"));
    message << folder << select << qlonglong(asked.focus) << qlonglong(asked.until);
    return message;
}

bool WorkspaceService::Show(const QString &folder, const QString &select, qlonglong focus, qlonglong until,
                            const QDBusMessage &message) {
    // Answered once the window is known, which can take the keyboard
    // arriving there.
    message.setDelayedReply(true);
    if (!folder.startsWith('/')) {
        m_bus.send(message.createReply(false));
        return false;
    }
    m_windows->showHere(folder, select, {focus, until}, [bus = m_bus, message](bool shown) { bus.send(message.createReply(shown)); });
    return false;
}

Workspace::Workspace(const QString &socket, const QDBusConnection &bus) : m_socket(socket), m_bus(bus) {}

QString Workspace::runningSocket() {
    const QString instance = qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE");
    if (instance.isEmpty() || !QGuiApplication::platformName().startsWith("wayland"))
        return {};
    if (!QSettings().value("reuseWindow", true).toBool())
        return {};
    return qEnvironmentVariable("XDG_RUNTIME_DIR") + "/hypr/" + instance + "/.socket.sock";
}

QByteArray Workspace::ask(const QByteArray &request) const {
    QLocalSocket socket;
    socket.connectToServer(m_socket);
    if (!socket.waitForConnected(patience))
        return {};
    socket.write(request);
    // Hyprland hangs up once it has answered.
    QByteArray answer;
    QElapsedTimer timer;
    timer.start();
    while (socket.state() == QLocalSocket::ConnectedState && timer.elapsed() < patience)
        if (socket.waitForReadyRead(int(qMax<qint64>(1, patience - timer.elapsed()))))
            answer += socket.readAll();
    return answer + socket.readAll();
}

Workspace::Window Workspace::folio(const QByteArray &monitors, const QByteArray &clients) {
    // A special workspace covers the monitor's own while it's shown, and is
    // where a new window would go.
    QJsonValue front;
    for (const QJsonValue &monitor : QJsonDocument::fromJson(monitors).array()) {
        if (!monitor["focused"].toBool())
            continue;
        const QJsonValue special = monitor["specialWorkspace"];
        front = special["name"].toString().isEmpty() ? monitor["activeWorkspace"] : special;
    }
    const QString name = front["name"].toString();
    if (name.isEmpty())
        return {};

    Window found;
    int nearest = -1;
    for (const QJsonValue &client : QJsonDocument::fromJson(clients).array()) {
        // Not a chooser's window nor a preview, which have their own class.
        if (client["class"].toString() != "folio" || client["workspace"]["name"].toString() != name
            || !client["mapped"].toBool(true))
            continue;
        // 0 has the keyboard, 1 had it before, and so on.
        const int recent = client["focusHistoryID"].toInt(-1);
        if (recent < 0 || (nearest >= 0 && recent > nearest))
            continue;
        nearest = recent;
        found = {client["address"].toString(), client["pid"].toInteger(), recent == 0};
    }
    return found;
}

void Workspace::show(Windows *windows, const QString &folder, const QString &select,
                     std::function<void(bool)> done) const {
    const Window window = m_socket.isEmpty() ? Window() : folio(ask("j/monitors"), ask("j/clients"));
    if (window.address.isEmpty() || window.pid <= 0) {
        done(false);
        return;
    }
    // Wayland doesn't let a process know which of its windows this is, so
    // it's given the keyboard, as it should have anyway, and its Folio shows
    // the folder in the window that has it. Hyprland takes this in Lua, or
    // the older way when its config isn't.
    // A window that had the keyboard before this isn't it, though word that
    // it's lost it may still be on its way.
    Windows::Asked asked;
    if (!window.focused)
        asked.focus = Windows::now();
    if (!window.focused
        && ask("dispatch hl.dsp.focus({ window = \"address:" + window.address.toLatin1() + "\" })").trimmed() != "ok")
        ask("dispatch focuswindow address:" + window.address.toLatin1());

    if (windows && window.pid == QCoreApplication::applicationPid()) {
        windows->showHere(folder, select, asked, std::move(done));
        return;
    }
    // Held up for longer than it's waited for, it mustn't go there once it's
    // back: a window has been opened instead. With time for its answer.
    asked.until = Windows::now() + folioPatience - 100;
    auto *watcher = new QDBusPendingCallWatcher(
        m_bus.asyncCall(WorkspaceService::showMessage(window.pid, folder, select, asked), folioPatience), qApp);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, qApp, [watcher, done = std::move(done)] {
        watcher->deleteLater();
        const QDBusPendingReply<bool> reply = *watcher;
        done(!reply.isError() && reply.value());
    });
}
