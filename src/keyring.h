#pragma once

#include <QObject>
#include <QString>
#include <functional>

// The passwords GVfs keeps for servers, in the keyring through libsecret:
// under its network-password schema, by user, domain, server and protocol.
// A share the kernel mounts without remembering its password keeps it there
// too, for the session, as GVfs keeps one: so either finds the other's.
//
// libsecret is loaded when first needed rather than linked in: wherever GVfs
// is, it is too (GVfs depends on it), and Folio needs nothing more to build
// or run without it. Without it nothing is found, kept or forgotten.
namespace Keyring {

struct Account {
    QString server, protocol, user, domain;
};

// A password kept for `account`, and the account it was kept for: the user
// and domain too when `account` leaves them out, as GVfs finds one for an
// address that names no user. Empty when there's none (the first, when there
// are several); `then` is called once the keyring answers, unless `context`
// is gone.
void lookup(const Account &account, QObject *context,
            std::function<void(const Account &, const QString &)> then);
// Keeps `password` for `account` until the session ends, in place of one
// kept for it already.
void keepForSession(const Account &account, const QString &password);
// Forgets every password kept for `server` and `protocol`, whatever the user
// or domain: `then` with why when the keyring wouldn't (locked, or none
// running), empty when they're gone or there were none; unless `context` is.
void forget(const QString &server, const QString &protocol, QObject *context,
            std::function<void(const QString &)> then);

} // namespace Keyring
