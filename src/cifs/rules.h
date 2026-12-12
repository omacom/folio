#pragma once

// What folio-cifs, the small privileged helper that mounts Windows and
// Samba shares with the kernel's SMB client, accepts and makes: everything
// it builds from what it's asked, checked and spelled out here, apart from
// the code that acts as root, so it can be read in one place and tested
// without privileges.
//
// It takes a server and a share and a closed list of options, never a
// mount point, a path or raw mount options: where a share goes, and how,
// follow from those alone.

#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace cifs {

// One share, as asked for.
struct Share {
    std::string host;   // a name or an IPv4 or IPv6 address, no brackets
    std::string share;  // the share's name, no slashes
    std::string user;   // empty: a guest
    std::string domain; // optional
    // How it's spoken to.
    std::string version = "3.1.1"; // 3.1.1, 3.0, 2.1 or "default"
    bool seal = false;             // encrypt the traffic (SMB3)
    int channels = 1;              // 1: no multichannel; up to 16
    bool soft = true;              // a server gone away fails calls, rather than hanging them
};

// Who asked: the user the share is mounted for.
struct Caller {
    uid_t uid = 0;
    gid_t gid = 0;
    std::string name;
};

// Why `share` can't be used, or nothing.
std::optional<std::string> problem(const Share &share);
// Why `caller`'s name can't name a folder, or nothing.
std::optional<std::string> problem(const Caller &caller);

// Reads `args` (after the command) into a share: --host, --share, --user,
// --domain, --version, --seal, --channels, --hard. Nothing else is taken.
std::optional<Share> parse(const std::vector<std::string> &args, std::string *problem);

// Where everyone's shares go, each user's in a folder of their own, root's
// and the user's group's (0750): the user sees their shares, others don't,
// and nothing in it is the user's to swap for a link.
inline constexpr const char *top = "/mnt/network/cifs-kernel";
std::string userFolder(const Caller &caller);
// The one place a caller's share goes: <userFolder>/<host>:<share>, an IPv6
// address in brackets.
std::string mountPoint(const Caller &caller, const Share &share);
// //host/share, for mount.
std::string source(const Share &share);
// The options mount.cifs is given: the caller owns the files, nothing on it
// runs as anyone else or is a device, and only the share's own choices.
// `credentials`, the file the user and password are read from.
std::string options(const Caller &caller, const Share &share, const std::string &credentials);
// What goes in a credentials file.
std::string credentials(const Share &share, const std::string &password);

// Whether a share is mounted at `where`, in `table`, a mount table as the
// kernel writes it (/proc/self/mountinfo): the last mount there, the one on
// top, a cifs one. An automount waiting for its first use isn't.
bool sharedMountAt(const std::string &table, const std::string &where);

// How long a mount waits for the server before giving up: one that's there,
// over a VPN too, answers well within it.
inline constexpr int mountSeconds = 10;

// Kept shares: systemd units mounting them on first use, from boot on.
// A path as systemd names its units (systemd-escape --path).
std::string escapePath(const std::string &path);
// Where a kept share's password is: /etc/folio-cifs/<uid>/<hash>.cred,
// readable by root alone.
std::string credentialsPath(const Caller &caller, const Share &share);
std::string mountUnit(const Caller &caller, const Share &share);
std::string automountUnit(const Caller &caller, const Share &share);

} // namespace cifs
