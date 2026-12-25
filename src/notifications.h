#pragma once

#include <QDBusMessage>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <functional>
#include <optional>

// Desktop notifications, through org.freedesktop.Notifications, for work
// that ends while no Folio window is in use (a burn takes minutes, long
// enough to have gone elsewhere). In use, the window says it already.
class Notifications : public QObject {
    Q_OBJECT

public:
    struct Note {
        QString summary;
        QString body;
        // Stays until dismissed, for what went wrong.
        bool urgent = false;
    };

    static Notifications *instance();

    // Sends `note` unless Folio is the app in use. Clicking it calls
    // `clicked`, as long as `receiver` is still there.
    void send(const Note &note, QObject *receiver, std::function<void()> clicked);

    // Sends `note` whether or not Folio is in use, and before it returns: what
    // no window is left to say, as Folio quits.
    void sendNow(const Note &note);

    // Tests take what would go to the desktop instead, answering with the
    // id the desktop would give it.
    static void setSender(std::function<uint(const Note &)> sender) { s_sender = std::move(sender); }

    // The body as it's sent: where the desktop reads markup, a drive named
    // "Tom & Jerry" or an error quoting <a path> stays as written.
    static QString body(const QString &text, bool markup);

    // From the desktop: a notification was clicked (action "default"), or
    // went away.
    Q_SLOT void actionInvoked(uint id, const QString &action);
    Q_SLOT void closed(uint id, uint reason);

private:
    Notifications();
    // Whether the desktop reads markup in bodies, asked once.
    bool markup();
    std::optional<bool> m_markup;
    QDBusMessage message(const Note &note);

    struct Click {
        QPointer<QObject> receiver;
        std::function<void()> clicked;
    };
    // By the id the notification server gave each one still showing.
    QHash<uint, Click> m_clicks;
    static std::function<uint(const Note &)> s_sender;
};
