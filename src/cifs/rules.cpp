#include "rules.h"

#include <cctype>
#include <cstdio>
#include <cstdint>
#include <vector>

namespace cifs {

namespace {

bool hostName(const std::string &host) {
    // RFC 1123 labels, or an IPv4 address (which is one): letters, digits,
    // hyphens and dots, no label empty or starting or ending with a hyphen.
    if (host.empty() || host.size() > 253)
        return false;
    size_t label = 0;
    for (size_t i = 0; i <= host.size(); ++i) {
        const char c = i < host.size() ? host[i] : '.';
        if (c == '.') {
            if (label == 0 || label > 63 || host[i - 1] == '-' || host[i - label] == '-')
                return false;
            label = 0;
        } else if (std::isalnum(static_cast<unsigned char>(c)) || c == '-') {
            ++label;
        } else {
            return false;
        }
    }
    return true;
}

bool ipv6(const std::string &host) {
    // Hex digits, colons and, for an embedded IPv4, dots; the kernel parses it.
    if (host.size() < 2 || host.size() > 45 || host.find(':') == std::string::npos)
        return false;
    for (const char c : host)
        if (!std::isxdigit(static_cast<unsigned char>(c)) && c != ':' && c != '.')
            return false;
    return true;
}

// A share's or a folder's name: printable, no slash or backslash (it would
// lead somewhere else), no comma or quote (they'd split mount's options or
// a unit's lines), not "." or "..", and no space at either end (a unit's
// lines lose them).
bool shareName(const std::string &name) {
    if (name.empty() || name.size() > 80 || name == "." || name == ".." || name.front() == ' ' || name.back() == ' ')
        return false;
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7f || c == '/' || c == '\\' || c == ',' || c == '"' || c == '\'' || c == '%')
            return false;
    }
    return true;
}

// A user's or a domain's name: what Windows and Samba allow, less what
// would break a credentials file or the options (newline, comma, equals).
bool accountName(const std::string &name, size_t longest) {
    if (name.size() > longest)
        return false;
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7f || c == ',' || c == '=' || c == '/' || c == '\\' || c == '"' || c == ':'
            || c == '%')
            return false;
    }
    return true;
}

uint64_t fnv1a(const std::string &text) {
    uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::string hex(uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(value));
    return text;
}

} // namespace

std::optional<std::string> problem(const Share &share) {
    if (!hostName(share.host) && !ipv6(share.host))
        return "the server isn't a name or address";
    if (!shareName(share.share))
        return "the share's name can't be used";
    if (!accountName(share.user, 104))
        return "the user's name can't be used";
    if (!accountName(share.domain, 255) || share.domain.find('@') != std::string::npos)
        return "the domain can't be used";
    if (share.version != "3.1.1" && share.version != "3.0" && share.version != "2.1" && share.version != "default")
        return "the version must be 3.1.1, 3.0, 2.1 or default";
    if (share.channels < 1 || share.channels > 16)
        return "the channels must be from 1 to 16";
    if (share.seal && share.version == "2.1")
        return "encryption needs SMB 3";
    if (share.channels > 1 && share.version == "2.1")
        return "multichannel needs SMB 3";
    return std::nullopt;
}

std::optional<std::string> problem(const Caller &caller) {
    // A login name as useradd takes it: letters, digits, ".", "_", "-",
    // a "$" at the end; never "." or "..".
    const std::string &name = caller.name;
    if (name.empty() || name.size() > 32 || name == "." || name == ".." || name[0] == '-')
        return "the user's name can't name a folder";
    for (size_t i = 0; i < name.size(); ++i) {
        const auto c = static_cast<unsigned char>(name[i]);
        if (!std::isalnum(c) && c != '.' && c != '_' && c != '-' && !(c == '$' && i + 1 == name.size()))
            return "the user's name can't name a folder";
    }
    return std::nullopt;
}

std::optional<Share> parse(const std::vector<std::string> &args, std::string *problemText) {
    Share share;
    const auto fail = [&](const std::string &why) -> std::optional<Share> {
        if (problemText)
            *problemText = why;
        return std::nullopt;
    };
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string &arg = args[i];
        const auto value = [&](std::string *into) {
            if (i + 1 >= args.size())
                return false;
            *into = args[++i];
            return true;
        };
        std::string text;
        if (arg == "--host") {
            if (!value(&share.host))
                return fail("--host needs a value");
            // One folder per server, however its name is written.
            for (char &c : share.host)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else if (arg == "--share") {
            if (!value(&share.share))
                return fail("--share needs a value");
        } else if (arg == "--user") {
            if (!value(&share.user))
                return fail("--user needs a value");
        } else if (arg == "--domain") {
            if (!value(&share.domain))
                return fail("--domain needs a value");
        } else if (arg == "--version") {
            if (!value(&share.version))
                return fail("--version needs a value");
        } else if (arg == "--channels") {
            if (!value(&text) || text.empty() || text.size() > 2)
                return fail("--channels needs a number");
            for (const char c : text)
                if (!std::isdigit(static_cast<unsigned char>(c)))
                    return fail("--channels needs a number");
            share.channels = std::stoi(text);
        } else if (arg == "--seal") {
            share.seal = true;
        } else if (arg == "--hard") {
            share.soft = false;
        } else {
            return fail("unknown option " + arg);
        }
    }
    if (const auto why = problem(share))
        return fail(*why);
    return share;
}

std::string userFolder(const Caller &caller) {
    return std::string(top) + "/" + caller.name;
}

std::string mountPoint(const Caller &caller, const Share &share) {
    const std::string host = share.host.find(':') != std::string::npos ? "[" + share.host + "]" : share.host;
    return userFolder(caller) + "/" + host + ":" + share.share;
}

std::string source(const Share &share) {
    // An IPv6 address as mount.cifs reads it, in brackets.
    const std::string host = share.host.find(':') != std::string::npos ? "[" + share.host + "]" : share.host;
    return "//" + host + "/" + share.share;
}

std::string options(const Caller &caller, const Share &share, const std::string &credentialsFile) {
    const uid_t uid = caller.uid;
    const gid_t gid = caller.gid;
    // A guest has no credentials to read.
    std::string text = share.user.empty() ? "guest" : "credentials=" + credentialsFile;
    text += ",uid=" + std::to_string(uid) + ",forceuid,gid=" + std::to_string(gid) + ",forcegid";
    text += ",file_mode=0600,dir_mode=0700,nosuid,nodev";
    if (share.version != "default")
        text += ",vers=" + share.version;
    if (share.seal)
        text += ",seal";
    if (share.channels > 1)
        text += ",multichannel,max_channels=" + std::to_string(share.channels);
    text += share.soft ? ",soft" : ",hard";
    // A server that stops answering is given up on after twice this, so 20
    // seconds rather than the kernel's 2 minutes: until then, whatever reads
    // the share waits.
    text += ",echo_interval=10";
    return text;
}

std::string credentials(const Share &share, const std::string &password) {
    std::string text;
    if (share.user.empty())
        return text;
    text += "username=" + share.user + "\n";
    text += "password=" + password + "\n";
    if (!share.domain.empty())
        text += "domain=" + share.domain + "\n";
    return text;
}

bool sharedMountAt(const std::string &table, const std::string &where) {
    std::string top;
    size_t from = 0;
    while (from < table.size()) {
        size_t end = table.find('\n', from);
        if (end == std::string::npos)
            end = table.size();
        const std::string line = table.substr(from, end - from);
        from = end + 1;
        // Fields split at spaces; the mount point is the fifth, the type
        // follows a lone "-".
        std::vector<std::string> fields;
        size_t at = 0;
        while (at <= line.size()) {
            const size_t space = line.find(' ', at);
            fields.push_back(line.substr(at, space == std::string::npos ? std::string::npos : space - at));
            if (space == std::string::npos)
                break;
            at = space + 1;
        }
        size_t dash = 5;
        while (dash < fields.size() && fields[dash] != "-")
            ++dash;
        if (fields.size() < 5 || dash + 1 >= fields.size())
            continue;
        // Written with a space, a tab, a newline and a backslash as \NNN.
        std::string path;
        const std::string &field = fields[4];
        for (size_t i = 0; i < field.size(); ++i) {
            if (field[i] == '\\' && i + 3 < field.size() && std::isdigit(static_cast<unsigned char>(field[i + 1]))) {
                path += static_cast<char>(std::stoi(field.substr(i + 1, 3), nullptr, 8));
                i += 3;
            } else {
                path += field[i];
            }
        }
        if (path == where)
            top = fields[dash + 1];
    }
    return top == "cifs" || top == "smb3";
}

std::string escapePath(const std::string &path) {
    // As systemd-escape --path: slashes at the ends dropped, the rest
    // become dashes, and anything but letters, digits, ":", "_" and a "."
    // that doesn't lead is written \xNN.
    size_t start = 0, end = path.size();
    while (start < end && path[start] == '/')
        ++start;
    while (end > start && path[end - 1] == '/')
        --end;
    if (start == end)
        return "-";
    std::string text;
    for (size_t i = start; i < end; ++i) {
        const auto c = static_cast<unsigned char>(path[i]);
        if (c == '/') {
            text += '-';
        } else if (std::isalnum(c) || c == ':' || c == '_' || (c == '.' && i != start)) {
            text += static_cast<char>(c);
        } else {
            char code[5];
            std::snprintf(code, sizeof code, "\\x%02x", c);
            text += code;
        }
    }
    return text;
}

std::string credentialsPath(const Caller &caller, const Share &share) {
    return "/etc/folio-cifs/" + std::to_string(caller.uid) + "/" + hex(fnv1a(share.host + "/" + share.share)) + ".cred";
}

std::string mountUnit(const Caller &caller, const Share &share) {
    const std::string where = mountPoint(caller, share);
    return "# Made by Folio for " + caller.name + "; removed when the share is forgotten.\n"
           "[Unit]\n"
           "Description=" + source(share) + " for " + caller.name + "\n"
           "Wants=network-online.target\n"
           "After=network-online.target\n"
           "\n"
           "[Mount]\n"
           "What=" + source(share) + "\n"
           "Where=" + where + "\n"
           "Type=cifs\n"
           "Options=" + options(caller, share, credentialsPath(caller, share)) + ",_netdev\n"
           "TimeoutSec=" + std::to_string(mountSeconds) + "\n";
}

std::string automountUnit(const Caller &caller, const Share &share) {
    return "# Made by Folio for " + caller.name + "; removed when the share is forgotten.\n"
           "[Unit]\n"
           "Description=" + source(share) + " for " + caller.name + ", on first use\n"
           "\n"
           "[Automount]\n"
           "Where=" + mountPoint(caller, share) + "\n"
           "\n"
           "[Install]\n"
           "WantedBy=multi-user.target\n";
}

} // namespace cifs
