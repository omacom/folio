#include "process.h"

#include <cerrno>
#include <csignal>
#include <ctime>
#include <sys/wait.h>
#include <unistd.h>

namespace cifs {

int run(const std::vector<std::string> &command, int seconds) {
    std::vector<char *> argv;
    for (const std::string &arg : command)
        argv.push_back(const_cast<char *>(arg.c_str()));
    argv.push_back(nullptr);
    char path[] = "PATH=/usr/bin:/bin";
    char *env[] = {path, nullptr};
    const pid_t child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        // A group of its own, so what it starts (mount starts mount.cifs)
        // is stopped with it.
        setpgid(0, 0);
        execve(argv[0], argv.data(), env);
        _exit(127);
    }
    setpgid(child, child);
    timespec start{};
    clock_gettime(CLOCK_MONOTONIC, &start);
    int status = 0;
    for (;;) {
        const pid_t done = waitpid(child, &status, seconds > 0 ? WNOHANG : 0);
        if (done == child)
            break;
        if (done < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec >= seconds) {
            kill(-child, SIGKILL);
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
            }
            return timedOut;
        }
        const timespec pause{0, 50 * 1000 * 1000};
        nanosleep(&pause, nullptr);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

} // namespace cifs
