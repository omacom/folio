#pragma once

// What Folio and folio-unlock-helper say to each other over the socket pair
// the helper gets as its standard input. Each message is one packet.
//
// Folio asks with an operation byte followed by its paths, each ended by a
// NUL (and what Replace adds). Paths are relative to the unlocked folder; an empty one is the folder.
// The helper answers every request with any number of 'E' entries, then 'K'
// (done; an open file's descriptor travels with it) or 'X' and an errno.
// Before anything else it says 'R' once, when the folder is open, or 'X'.

#include <cstdint>
#include <sys/stat.h>

namespace UnlockProtocol {

enum : char {
    List = 'L',    // path: an 'E' for each item in that folder
    Stat = 'S',    // path: one 'E', its name its real path from the folder
    Open = 'O',    // path: a regular file, open for reading
    MakeFolder = 'M',
    Rename = 'N',  // from, to: never over an item that's there
    Remove = 'D',  // path: a file, a link, or a folder with all it holds;
                   // of the unlocked folder, only what it holds
    Stop = 'Q',    // while List answers: enough; not answered itself
    // path, then a struct stat of the regular file it leads to as Folio last
    // knew it, with a regular file's descriptor attached: what that holds
    // takes the file's place, whole or not at all, keeping its owner,
    // permissions and attributes. ESTALE when the file is no longer as
    // Folio knew it, and EAGAIN when what's attached was written to
    // meanwhile; otherwise one 'E' with what the file is now.
    Replace = 'W',
    // With the end of a new socket pair attached, and no path: another
    // helper answers on it, so a long request doesn't hold up the others.
    Connect = 'C',

    Ready = 'R',
    Entry = 'E',
    Done = 'K',
    Failed = 'X',
};

// An item, followed by its name in an 'E' packet. `st` is what it leads to
// for a link (`link`) that stays inside the folder; for one that doesn't,
// or leads nowhere, it's the link itself and `linkError` says why it wasn't
// followed. What's mounted in the folder is one with EXDEV, and nothing else
// about it is known. `ok` is 0 when not even that could be read.
struct Item {
    struct stat st;
    std::int32_t ok;
    std::int32_t linkError;
    std::int32_t link;
};

// No path is longer than PATH_MAX, so a request of two fits.
constexpr int maxPacket = 16384;

} // namespace UnlockProtocol
