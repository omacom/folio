#pragma once

#include <QDBusConnection>
#include <QDBusMessage>
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include "mounter.h"

// The machines on the local network that share folders the Windows way
// (SMB), for the Network view: those that announce it over mDNS, as a NAS,
// a Mac, or a Linux machine running Samba beside Avahi does. Avahi already
// hears them for the system, so it's asked over D-Bus, when the view opens
// and when it's reloaded: nothing keeps looking in between, and nothing
// waits on the window's thread. Without Avahi there's no one to ask, which
// the view says. A Windows machine announces itself another way
// (WS-Discovery), which nothing Omarchy ships listens for; its address
// typed in the path bar still opens it.
//
// A server's own view lists the folders it shares, which it says once
// it's been connected to (and signed in to, where it asks): they're kept
// here as they were last listed, for every window.
class Network : public QObject {
    Q_OBJECT
    // The servers found, as a view's items: {name, path (the address that
    // opens it), icon, subtitle, details}.
    Q_PROPERTY(QVariantList servers READ servers NOTIFY serversChanged)
    Q_PROPERTY(bool scanning READ scanning NOTIFY scanningChanged)
    // What each server connected to shares, by the server's address, as its
    // view's items: {name, path (the address that opens the folder), icon,
    // details}.
    Q_PROPERTY(QVariantMap shares READ shares NOTIFY sharesChanged)

public:
    // A server as it announced itself: by name ("Living Room NAS"), from a
    // host (nas.local) at an address, IPv4 or IPv6.
    struct Server {
        QString name;
        QString host;
        QString address;
        quint16 port = 445;
        bool operator==(const Server &other) const {
            return name == other.name && host == other.host && address == other.address && port == other.port;
        }
    };

    explicit Network(QObject *parent = nullptr);
    ~Network() override;

    QVariantList servers() const;
    bool scanning() const { return m_scanning; }
    // Looks over the network again. Asked while it's looking, or just after,
    // what's listed is fresh enough.
    Q_INVOKABLE void scan();
    // What the server opened by `address` announced itself as, or nothing
    // when it isn't one of those found.
    QString nameOf(const QString &address) const;

    QVariantMap shares() const;
    // Keeps what the server at `address` shares, as it has just listed
    // them, for its view in every window.
    void keep(const QString &address, const QList<Mounter::Share> &shares);
    // Whether the server at `address` has said what it shares.
    static bool knows(const QString &address);
    // What a server calls the folder it shares as `share`, a name GVfs
    // writes in lower case and the server may not: as it's listed, or else
    // as given.
    static QString shareName(const QString &address, const QString &share);
    // The name the folder at a share's own address is listed by; empty
    // when it isn't.
    static QString shareAt(const QString &address);

    // One row per server, by name. A server is heard once for each network
    // interface and each of IPv4 and IPv6 it announces itself on: the IPv4
    // address is kept, which connects from anywhere on the network.
    static QList<Server> listed(const QList<Server> &found);
    // The address that opens a server: its IPv4 address, which connects
    // whether or not this system can look up .local names, or else its host
    // name, as an IPv6 address is often good on one link only.
    static QString addressOf(const Server &server);

    // Avahi is on the system bus; tests put a stand-in on a bus of their own
    // (`service` empty for a peer), or an unconnected bus for no Avahi.
    static void setBus(const QDBusConnection &bus, const QString &service);

signals:
    void serversChanged();
    void scanningChanged();
    void sharesChanged();
    // Why the network couldn't be looked over.
    void failed(const QString &error);

private slots:
    // Avahi's browser saying what it found, that it's told all it knows for
    // now, or that it failed.
    void heard(const QDBusMessage &message);

private:
    friend class PlacesDisksTests;
    // A server heard announcing itself, before its address is asked for.
    struct Sighting {
        int interface;
        int protocol;
        QString name, type, domain;
    };
    void listen(bool listening);
    void resolve(const Sighting &seen, int addressProtocol);
    // The look is over once Avahi has told all it knows and every address
    // asked for is in.
    void settle();
    void finish(const QString &error);
    // Lists what's found so far; until the look is over, with what was
    // listed before it and hasn't been heard from yet.
    void show(bool over);
    void setScanning(bool scanning);

    QList<Server> m_servers;
    QList<Server> m_found;
    bool m_scanning = false;
    // The look under way: answers to an earlier one are let go.
    quint64 m_scan = 0;
    // Avahi's browser for this look, once it has said where it is; what it
    // said before then is kept until it has.
    QString m_browser;
    QList<QDBusMessage> m_early;
    bool m_allForNow = false;
    int m_resolving = 0;
    // A look that Avahi never calls over ends by itself.
    QTimer m_patience;
    QElapsedTimer m_scanned;
};
