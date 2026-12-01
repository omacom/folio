#include "notifications.h"

#include <QDBusConnection>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QGuiApplication>
#include <QVariantMap>

std::function<void(const Notifications::Note &)> Notifications::s_sender;

static const QString service = QStringLiteral("org.freedesktop.Notifications");
static const QString path = QStringLiteral("/org/freedesktop/Notifications");

Notifications *Notifications::instance() {
    static Notifications *notifications = new Notifications;
    return notifications;
}

Notifications::Notifications() {
    if (s_sender)
        return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    bus.connect(service, path, service, "ActionInvoked", this, SLOT(actionInvoked(uint, QString)));
    bus.connect(service, path, service, "NotificationClosed", this, SLOT(closed(uint, uint)));
}

void Notifications::send(const Note &note, QObject *receiver, std::function<void()> clicked) {
    // A Folio window with the focus says it already.
    if (QGuiApplication::focusWindow())
        return;
    if (s_sender) {
        s_sender(note);
        return;
    }
    // Named as the window is ("Files") and drawn with Folio's icon. "default"
    // is the click on the notification itself.
    QDBusMessage call = QDBusMessage::createMethodCall(service, path, service, "Notify");
    const QVariantMap hints{{"desktop-entry", QGuiApplication::desktopFileName()},
                            {"urgency", QVariant::fromValue<uchar>(note.urgent ? 2 : 1)}};
    call << tr("Files") << uint(0) << QStringLiteral("folio") << note.summary << note.body
         << QStringList{"default", tr("Show")} << hints << int(note.urgent ? 0 : -1);
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, receiver = QPointer<QObject>(receiver), clicked = std::move(clicked)](QDBusPendingCallWatcher *w) {
                const QDBusPendingReply<uint> reply = *w;
                if (reply.isValid() && receiver)
                    m_clicks.insert(reply.value(), {receiver, clicked});
                w->deleteLater();
            });
}

void Notifications::actionInvoked(uint id, const QString &action) {
    const Click click = m_clicks.take(id);
    if (action == "default" && click.receiver && click.clicked)
        click.clicked();
}

void Notifications::closed(uint id, uint) {
    m_clicks.remove(id);
}
