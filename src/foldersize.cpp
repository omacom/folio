#include "foldersize.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QThreadPool>
#include <QtConcurrent>

FolderSize::FolderSize(QObject *parent) : QObject(parent) {
    m_progress.setInterval(250);
    connect(&m_progress, &QTimer::timeout, this, [this] {
        if (m_running)
            setBytes(m_running->load(std::memory_order_relaxed));
    });
}

FolderSize::~FolderSize() {
    // Whatever is still counting stops at its next file.
    ++*m_generation;
}

qint64 FolderSize::measure(const QString &path, const std::function<bool()> &cancelled, std::atomic<qint64> *running,
                           bool *complete) {
    if (complete)
        *complete = true;
    // Read here, off the UI thread: on a slow or gone mount even this waits.
    const QFileInfo folder(path);
    if (!folder.isDir() || !folder.isReadable() || !folder.isExecutable())
        return -1;
    qint64 total = 0;
    QDirIterator it(path, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        if (cancelled())
            return -1;
        const QFileInfo info = it.nextFileInfo();
        // The iterator passes over a folder it can't list without a word,
        // which would leave a total that looks whole.
        if (complete && info.isDir() && !info.isSymLink() && (!info.isReadable() || !info.isExecutable()))
            *complete = false;
        if (info.isFile() && !info.isSymLink()) {
            total += info.size();
            if (running)
                running->store(total, std::memory_order_relaxed);
        }
    }
    return total;
}

void FolderSize::setPath(const QString &path) {
    if (path == m_path)
        return;
    m_path = path;
    emit pathChanged();
    const quint64 generation = ++*m_generation;
    m_progress.stop();
    m_running.reset();
    setBytes(-1);
    setComplete(true);
    if (path.isEmpty()) {
        setCounting(false);
        return;
    }
    setCounting(true);
    // Its own threads, so a slow mount being counted never holds up
    // thumbnails or the folder listing, and a new count need not wait long
    // for one being cancelled.
    static QThreadPool *const pool = [] {
        auto *threads = new QThreadPool;
        threads->setMaxThreadCount(2);
        return threads;
    }();
    auto running = std::make_shared<std::atomic<qint64>>(0);
    m_running = running;
    auto *watcher = new QFutureWatcher<QPair<qint64, bool>>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, generation] {
        watcher->deleteLater();
        if (generation != *m_generation)
            return; // Another folder was chosen while this one was counted.
        m_progress.stop();
        m_running.reset();
        const auto [bytes, complete] = watcher->result();
        setBytes(bytes);
        setComplete(complete);
        setCounting(false);
    });
    watcher->setFuture(QtConcurrent::run(pool, [path, running, latest = m_generation, generation] {
        bool complete = true;
        const qint64 bytes = measure(path, [&] { return latest->load() != generation; }, running.get(), &complete);
        return qMakePair(bytes, complete);
    }));
    m_progress.start();
}

void FolderSize::setBytes(qint64 bytes) {
    if (bytes == m_bytes)
        return;
    m_bytes = bytes;
    emit bytesChanged();
}

void FolderSize::setComplete(bool complete) {
    if (complete == m_complete)
        return;
    m_complete = complete;
    emit completeChanged();
}

void FolderSize::setCounting(bool counting) {
    if (counting == m_counting)
        return;
    m_counting = counting;
    emit countingChanged();
}
