#include "notifications.h"

#include <QDBusConnection>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QEventLoopLocker>
#include <QGuiApplication>
#include <QVariantMap>
#include <QWindow>
#include <memory>

std::function<uint(const Notifications::Note &)> Notifications::s_sender;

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

void Notifications::send(const Note &note, QObject *receiver, std::function<void()> clicked, Delivery delivery) {
    const auto *focused = QGuiApplication::focusWindow();
    if (delivery == Delivery::BackgroundOnly && focused && focused->isVisible())
        return;
    if (s_sender) {
        if (const uint id = s_sender(note); receiver)
            m_clicks.insert(id, {receiver, std::move(clicked)});
        return;
    }
    // Named as the window is ("Files") and drawn with Folio's icon. "default"
    // is the click on the notification itself.
    QDBusMessage call = QDBusMessage::createMethodCall(service, path, service, "Notify");
    const QVariantMap hints{{"desktop-entry", QGuiApplication::desktopFileName()},
                            {"urgency", QVariant::fromValue<uchar>(note.urgent ? 2 : 1)}};
    const QStringList actions = receiver ? QStringList{"default", tr("Show")} : QStringList{};
    call << tr("Files") << uint(0) << QStringLiteral("folio") << note.summary << body(note.body, markup())
         << actions << hints << int(note.urgent ? 0 : -1);
    // A window can have closed before its work completes. Give Notify a
    // bounded chance to deliver the result before the event loop exits.
    const auto pending = std::make_shared<QEventLoopLocker>();
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(call, 2000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, pending, receiver = QPointer<QObject>(receiver), clicked = std::move(clicked)](QDBusPendingCallWatcher *w) {
                const QDBusPendingReply<uint> reply = *w;
                if (reply.isValid() && receiver)
                    m_clicks.insert(reply.value(), {receiver, clicked});
                w->deleteLater();
            });
}

QString Notifications::body(const QString &text, bool markup) {
    return markup ? text.toHtmlEscaped() : text;
}

bool Notifications::markup() {
    // Asked when first needed, minutes into a burn rather than at start,
    // and given a second at most: a desktop that doesn't answer gets the
    // text as it is.
    if (!m_markup) {
        QDBusMessage ask = QDBusMessage::createMethodCall(service, path, service, "GetCapabilities");
        const QDBusReply<QStringList> reply = QDBusConnection::sessionBus().call(ask, QDBus::Block, 1000);
        m_markup = reply.isValid() && reply.value().contains("body-markup");
    }
    return *m_markup;
}

void Notifications::actionInvoked(uint id, const QString &action) {
    const Click click = m_clicks.take(id);
    if (action == "default" && click.receiver && click.clicked)
        click.clicked();
}

void Notifications::closed(uint id, uint) {
    m_clicks.remove(id);
}
