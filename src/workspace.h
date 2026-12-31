#pragma once

#include <QByteArray>
#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QString>
#include <functional>

#include "windows.h"

// Shows the folders another Folio was asked to open in this one's windows.
// Every `folio` is a process, so each takes a bus name with its own process
// in it; D-Bus lets go of the name with the process, however that ends.
class WorkspaceService : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.omarchy.folio.Windows")

public:
    explicit WorkspaceService(Windows *windows, const QDBusConnection &bus, QObject *parent);

    // Without a session bus, Folio runs on, and others don't know of it.
    static bool registerOn(Windows *windows, QDBusConnection bus = QDBusConnection::sessionBus());

    // Asks the Folio running as `pid` to Show() a folder.
    static QDBusMessage showMessage(qint64 pid, const QString &folder, const QString &select, Windows::Asked asked);

public slots:
    // Goes to a folder in the window with the keyboard, with `select` picked
    // in it unless that's empty. False when the window can't go anywhere, or
    // it's too late to. `focus` and `until` are Windows::Asked's.
    bool Show(const QString &folder, const QString &select, qlonglong focus, qlonglong until, const QDBusMessage &message);

private:
    Windows *m_windows;
    QDBusConnection m_bus;
};

// The workspace in front, asked of Hyprland, so that a folder another app
// opens goes to the Folio already there rather than to one more window. A
// Folio on another workspace is left as it is.
class Workspace {
public:
    // Hyprland's answer is there at once, or it isn't coming.
    static constexpr int patience = 300;
    // A Folio held up by a server that's gone isn't waited for longer.
    static constexpr int folioPatience = 1000;

    // `socket` is where Hyprland takes requests. With an empty one, there's
    // no telling what's on the workspace, and never a Folio to go to.
    explicit Workspace(const QString &socket = {}, const QDBusConnection &bus = QDBusConnection::sessionBus());
    // The running Hyprland's, when Folio's windows are on it. Empty with
    // reuseWindow=false in folio.conf, for a new window each time.
    static QString runningSocket();

    struct Window {
        QString address;
        qint64 pid = 0;
        bool focused = false;
    };
    // The Folio used last on the workspace in front, from what Hyprland says
    // of its monitors and windows. No address when there's none.
    static Window folio(const QByteArray &monitors, const QByteArray &clients);

    // Shows `folder`, with `select` picked in it, in the Folio on the
    // workspace in front, and says whether one took it. `windows` are this
    // process's own, if it has any.
    void show(Windows *windows, const QString &folder, const QString &select, std::function<void(bool)> done) const;

private:
    QByteArray ask(const QByteArray &request) const;

    QString m_socket;
    QDBusConnection m_bus;
};
