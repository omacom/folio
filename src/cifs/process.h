#pragma once

// How folio-cifs runs mount, umount and systemctl: by their full paths, with
// a clean environment, never through a shell; and mount for no longer than
// a server that's there takes to answer.

#include <string>
#include <vector>

namespace cifs {

// Returned by run() when it stopped the program for taking too long.
inline constexpr int timedOut = -2;

// Runs `command` (its program's full path first), its output passed on; its
// exit status, -1 if it couldn't be run or was killed, or timedOut when
// `seconds` (0: no limit) went by first, it and anything it started then
// stopped.
int run(const std::vector<std::string> &command, int seconds = 0);

} // namespace cifs
