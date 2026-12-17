#include <QCoreApplication>
#include <QSemaphore>
#include <QTemporaryDir>

#include <atomic>
#include <cstdio>

#include "test_helpers.h"

int folioMain(int argc, char *argv[]);

namespace {
auto &appQuitting = *new QSemaphore;
auto &appDestructing = *new QSemaphore;
std::atomic_bool diskReadFinished{false};
bool diskReadFinishedBeforeQt = false;

class SlowDisks : public FakeDisks {
    QList<Disk> list() override {
        auto *app = QCoreApplication::instance();
        QObject::connect(app, &QCoreApplication::aboutToQuit, app, [] { appQuitting.release(); });
        qAddPostRoutine([] {
            diskReadFinishedBeforeQt = diskReadFinished.load();
            appDestructing.release();
        });
        QMetaObject::invokeMethod(app, &QCoreApplication::quit, Qt::QueuedConnection);

        // Keep the read in flight when the event loop exits.
        if (appQuitting.tryAcquire(1, 5000) && !appDestructing.tryAcquire(1, 3500))
            diskReadFinished = true;
        return {};
    }
};
}

int main(int, char *argv[]) {
    QTemporaryDir dir;
    if (!dir.isValid())
        return 1;

    const QByteArray path = QFile::encodeName(dir.path());
    qputenv("XDG_CONFIG_HOME", path + "/config");
    qputenv("XDG_DATA_HOME", path + "/data");
    qputenv("XDG_CACHE_HOME", path + "/cache");
    Disks::replace(std::make_shared<SlowDisks>());

    QByteArray folder = path;
    char *args[] = {argv[0], folder.data(), nullptr};
    if (const int result = folioMain(2, args))
        return result;

    if (!diskReadFinishedBeforeQt) {
        std::fputs("Qt teardown started before Folio drained the mount read\n", stderr);
        return 1;
    }
    return 0;
}
