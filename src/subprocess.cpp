#include "subprocess.h"

#include <QElapsedTimer>
#include <csignal>
#include <unistd.h>

// Runs a helper to its end, true when it ended well. It runs in a process
// group of its own so its children are also stopped on cancellation or once
// `patience` milliseconds elapse.
bool Subprocess::run(QProcess &process, const QString &program, const QStringList &args, int patience,
                     const std::function<bool()> &stop) {
    if (stop && stop())
        return false;
    process.setChildProcessModifier([] { ::setpgid(0, 0); });
    process.start(program, args);
    QElapsedTimer elapsed;
    elapsed.start();
    while (true) {
        if (stop && stop()) {
            if (process.processId() > 0)
                ::kill(-pid_t(process.processId()), SIGKILL);
            process.waitForFinished(1000);
            return false;
        }
        const qint64 left = qint64(patience) - elapsed.elapsed();
        if (left <= 0) {
            if (process.processId() > 0)
                ::kill(-pid_t(process.processId()), SIGKILL);
            process.waitForFinished(1000);
            return false;
        }
        if (process.waitForFinished(int(qMin<qint64>(50, left))))
            break;
        if (process.state() == QProcess::NotRunning)
            return false;
    }
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}
