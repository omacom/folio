#include "network.h"

#include <QCollator>
#include <QDBusError>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QHash>
#include <QHostAddress>
#include <QUrl>
#include <QVariantMap>
#include <algorithm>
#include <optional>
#include <utility>

namespace {

const QString avahiServer = QStringLiteral("org.freedesktop.Avahi.Server");
const QString avahiBrowser = QStringLiteral("org.freedesktop.Avahi.ServiceBrowser");
// Avahi's numbers for any interface, any protocol, and IPv4.
constexpr int anyInterface = -1;
constexpr int anyProtocol = -1;
constexpr int ipv4 = 0;

struct Bus {
    std::optional<QDBusConnection> standIn;
    QString service = QStringLiteral("org.freedesktop.Avahi");
};

Bus &bus() {
    static Bus bus;
    return bus;
}

QDBusConnection connection() {
    return bus().standIn ? *bus().standIn : QDBusConnection::systemBus();
}

// What each server shares, by its address, and everyone showing it: a
// server listed in one window is listed in them all.
QHash<QString, QList<Mounter::Share>> &listings() {
    static QHash<QString, QList<Mounter::Share>> listings;
    return listings;
}

QList<Network *> &everyone() {
    static QList<Network *> everyone;
    return everyone;
}

// The folder a share's address names: the first of its path.
QString folderOf(const QString &address) {
    return QUrl(address).path(QUrl::FullyDecoded).section('/', 0, 0, QString::SectionSkipEmpty);
}

bool isIPv4(const QString &address) {
    return QHostAddress(address).protocol() == QAbstractSocket::IPv4Protocol;
}

// Whether a call failed because Avahi isn't there to take it, rather than
// because of something Avahi said.
bool absent(const QDBusError &error) {
    const QString name = error.name();
    return error.type() == QDBusError::ServiceUnknown || error.type() == QDBusError::Disconnected
           || name == QLatin1String("org.freedesktop.DBus.Error.NameHasNoOwner")
           || name.startsWith(QLatin1String("org.freedesktop.DBus.Error.Spawn."))
           || name.startsWith(QLatin1String("org.freedesktop.systemd1."));
}

} // namespace

Network::Network(QObject *parent) : QObject(parent) {
    // Avahi tells all it knows within a second or so; an address that isn't
    // answered for is given up on after five. Past both, something's stuck.
    m_patience.setSingleShot(true);
    m_patience.setInterval(12000);
    connect(&m_patience, &QTimer::timeout, this, [this] { finish({}); });
    everyone().append(this);
}

Network::~Network() {
    everyone().removeOne(this);
    // A look cut short leaves Avahi nothing to keep browsing for. Said to
    // nobody: whoever was listening is going too.
    if (m_scanning && !m_browser.isEmpty() && connection().isConnected())
        connection().asyncCall(QDBusMessage::createMethodCall(bus().service, m_browser, avahiBrowser,
                                                              QStringLiteral("Free")));
}

void Network::setBus(const QDBusConnection &connection, const QString &service) {
    bus().standIn = connection;
    bus().service = service;
}

QList<Network::Server> Network::listed(const QList<Server> &found) {
    QList<Server> servers;
    for (const Server &server : found) {
        if (server.name.isEmpty())
            continue;
        const auto same = std::find_if(servers.begin(), servers.end(),
                                       [&](const Server &other) { return other.name == server.name; });
        if (same == servers.end())
            servers << server;
        else if (!isIPv4(same->address) && isIPv4(server.address))
            *same = server;
    }
    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(servers.begin(), servers.end(), [&](const Server &a, const Server &b) {
        const int order = collator.compare(a.name, b.name);
        return order != 0 ? order < 0 : a.name < b.name;
    });
    return servers;
}

QString Network::addressOf(const Server &server) {
    QUrl url;
    url.setScheme(QStringLiteral("smb"));
    url.setHost(isIPv4(server.address) || server.host.isEmpty() ? server.address : server.host);
    // Left out when it's the one SMB uses anyway, so the address is the one
    // someone would type.
    if (server.port != 0 && server.port != 445)
        url.setPort(server.port);
    url.setPath(QStringLiteral("/"));
    return url.toString(QUrl::FullyEncoded);
}

QVariantList Network::servers() const {
    QVariantList items;
    for (const Server &server : m_servers) {
        QVariantList details;
        if (!server.address.isEmpty())
            details.append(QVariant::fromValue(QVariantList{tr("Address"), server.address}));
        if (!server.host.isEmpty())
            details.append(QVariant::fromValue(QVariantList{tr("Host"), server.host}));
        items << QVariantMap{{"name", server.name},
                             {"path", addressOf(server)},
                             {"icon", "server"},
                             {"subtitle", isIPv4(server.address) || server.host.isEmpty() ? server.address : server.host},
                             {"details", details}};
    }
    return items;
}

QString Network::nameOf(const QString &address) const {
    for (const Server &server : m_servers)
        if (addressOf(server) == address)
            return server.name;
    return {};
}

QVariantMap Network::shares() const {
    QVariantMap all;
    for (auto it = listings().cbegin(); it != listings().cend(); ++it) {
        QVariantList items;
        for (const Mounter::Share &share : it.value()) {
            QVariantList details;
            details.append(QVariant::fromValue(QVariantList{tr("Address"), share.uri}));
            items << QVariantMap{{"name", share.name}, {"path", share.uri}, {"icon", "share"}, {"details", details}};
        }
        all.insert(it.key(), items);
    }
    return all;
}

void Network::keep(const QString &address, const QList<Mounter::Share> &shares) {
    listings().insert(address, shares);
    for (Network *network : std::as_const(everyone()))
        emit network->sharesChanged();
}

bool Network::knows(const QString &address) {
    return listings().contains(address);
}

QString Network::shareName(const QString &address, const QString &share) {
    for (const Mounter::Share &listed : listings().value(address))
        if (folderOf(listed.uri).compare(share, Qt::CaseInsensitive) == 0)
            return listed.name;
    return share;
}

QString Network::shareAt(const QString &address) {
    const QUrl asked(address);
    for (const QList<Mounter::Share> &listing : std::as_const(listings()))
        for (const Mounter::Share &listed : listing)
            if (const QUrl url(listed.uri); url.host() == asked.host() && url.port() == asked.port()
                                            && folderOf(listed.uri).compare(folderOf(address), Qt::CaseInsensitive) == 0)
                return listed.name;
    return {};
}

void Network::scan() {
    // A reload held down, or a view opened again straight away, asks once.
    if (m_scanning || (m_scanned.isValid() && m_scanned.elapsed() < 2000))
        return;
    QDBusConnection system = connection();
    ++m_scan;
    m_found.clear();
    m_early.clear();
    m_browser.clear();
    m_allForNow = false;
    m_resolving = 0;
    setScanning(true);
    if (!system.isConnected()) {
        finish(tr("Finding servers on the network needs Avahi, which isn't running."));
        return;
    }
    // Avahi tells what it finds to the browser it makes, which can start
    // before the reply says where that browser is: listening comes first.
    listen(true);
    QDBusMessage call = QDBusMessage::createMethodCall(bus().service, QStringLiteral("/"), avahiServer,
                                                       QStringLiteral("ServiceBrowserNew"));
    // Everywhere Avahi listens, in its own domain (.local).
    call << anyInterface << anyProtocol << QStringLiteral("_smb._tcp") << QString() << uint(0);
    auto *watcher = new QDBusPendingCallWatcher(system.asyncCall(call, 5000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, scan = m_scan] {
        watcher->deleteLater();
        const QDBusPendingReply<QDBusObjectPath> reply = *watcher;
        if (scan != m_scan || !m_scanning) {
            // The look ended without it: Avahi needn't keep its browser.
            if (!reply.isError())
                connection().asyncCall(QDBusMessage::createMethodCall(bus().service, reply.value().path(), avahiBrowser,
                                                                      QStringLiteral("Free")));
            return;
        }
        if (reply.isError()) {
            finish(absent(reply.error()) ? tr("Finding servers on the network needs Avahi, which isn't running.")
                                         : tr("Couldn't look for servers: %1").arg(reply.error().message()));
            return;
        }
        m_browser = reply.value().path();
        const QList<QDBusMessage> early = std::exchange(m_early, {});
        for (const QDBusMessage &message : early)
            heard(message);
    });
    m_patience.start();
}

void Network::listen(bool listening) {
    QDBusConnection system = connection();
    // Any browser's, as this one's path isn't known until Avahi replies;
    // heard() keeps to its own.
    for (const char *signal : {"ItemNew", "AllForNow", "Failure"}) {
        if (listening)
            system.connect(bus().service, QString(), avahiBrowser, QLatin1String(signal), this,
                           SLOT(heard(QDBusMessage)));
        else
            system.disconnect(bus().service, QString(), avahiBrowser, QLatin1String(signal), this,
                              SLOT(heard(QDBusMessage)));
    }
}

void Network::heard(const QDBusMessage &message) {
    if (!m_scanning)
        return;
    if (m_browser.isEmpty()) {
        m_early << message;
        return;
    }
    if (message.path() != m_browser)
        return;
    const QString what = message.member();
    const QVariantList said = message.arguments();
    if (what == QLatin1String("ItemNew") && said.size() >= 5) {
        // The IPv4 address first, whichever way the server was heard.
        resolve({said[0].toInt(), said[1].toInt(), said[2].toString(), said[3].toString(), said[4].toString()}, ipv4);
    } else if (what == QLatin1String("AllForNow")) {
        m_allForNow = true;
        settle();
    } else if (what == QLatin1String("Failure")) {
        finish(tr("Couldn't look for servers: %1").arg(said.value(0).toString()));
    }
}

void Network::resolve(const Sighting &seen, int addressProtocol) {
    QDBusMessage call = QDBusMessage::createMethodCall(bus().service, QStringLiteral("/"), avahiServer,
                                                       QStringLiteral("ResolveService"));
    call << seen.interface << seen.protocol << seen.name << seen.type << seen.domain << addressProtocol << uint(0);
    ++m_resolving;
    auto *watcher = new QDBusPendingCallWatcher(connection().asyncCall(call, 8000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, seen, addressProtocol, scan = m_scan] {
        watcher->deleteLater();
        if (scan != m_scan || !m_scanning)
            return;
        --m_resolving;
        const QDBusMessage reply = watcher->reply();
        // (interface, protocol, name, type, domain, host, address protocol,
        // address, port, text records, flags)
        const QVariantList found = reply.arguments();
        if (reply.type() == QDBusMessage::ReplyMessage && found.size() >= 9) {
            m_found << Server{found[2].toString(), found[5].toString(), found[7].toString(),
                              quint16(found[8].toUInt())};
            show(false);
        } else if (addressProtocol == ipv4) {
            // No IPv4 address to be had: whichever it has, then.
            resolve(seen, anyProtocol);
        }
        settle();
    });
}

void Network::settle() {
    if (m_scanning && m_allForNow && m_resolving == 0)
        finish({});
}

void Network::finish(const QString &error) {
    m_patience.stop();
    if (connection().isConnected()) {
        listen(false);
        // Freed, or Avahi would keep browsing for a view nobody's looking at.
        if (!m_browser.isEmpty())
            connection().asyncCall(QDBusMessage::createMethodCall(bus().service, m_browser, avahiBrowser,
                                                                  QStringLiteral("Free")));
    }
    m_browser.clear();
    m_early.clear();
    show(true);
    m_scanned.start();
    setScanning(false);
    if (!error.isEmpty())
        emit failed(error);
}

void Network::show(bool over) {
    QList<Server> all = m_found;
    if (!over) {
        for (const Server &before : std::as_const(m_servers)) {
            if (std::none_of(m_found.cbegin(), m_found.cend(),
                             [&](const Server &server) { return server.name == before.name; }))
                all << before;
        }
    }
    const QList<Server> servers = listed(all);
    if (servers == m_servers)
        return;
    m_servers = servers;
    emit serversChanged();
}

void Network::setScanning(bool scanning) {
    if (scanning == m_scanning)
        return;
    m_scanning = scanning;
    emit scanningChanged();
}
