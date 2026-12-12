#pragma once

#include <QObject>
#include <QString>
#include <QTimer>

#include <atomic>
#include <functional>
#include <memory>

// How much a folder holds: every file below it added up in the background,
// for the preview to show next to its item count. Symbolic links are not
// followed, so a link to a large folder elsewhere counts as nothing, and
// sizes are the files' own (what copying the folder moves), not their space
// on disk. Setting another path cancels the count under way.
class FolderSize : public QObject {
    Q_OBJECT
    // The folder to measure; empty to measure nothing.
    Q_PROPERTY(QString path READ path WRITE setPath NOTIFY pathChanged)
    // Bytes so far while counting, all of them once done; -1 before the
    // first reading.
    Q_PROPERTY(qint64 bytes READ bytes NOTIFY bytesChanged)
    Q_PROPERTY(bool counting READ counting NOTIFY countingChanged)

public:
    explicit FolderSize(QObject *parent = nullptr);
    ~FolderSize() override;

    QString path() const { return m_path; }
    void setPath(const QString &path);
    qint64 bytes() const { return m_bytes; }
    bool counting() const { return m_counting; }

    // The sum itself, on the calling thread: -1 when cancelled() turns true
    // part way. `running`, when given, holds the total so far.
    static qint64 measure(const QString &path, const std::function<bool()> &cancelled,
                          std::atomic<qint64> *running = nullptr);

signals:
    void pathChanged();
    void bytesChanged();
    void countingChanged();

private:
    void setBytes(qint64 bytes);
    void setCounting(bool counting);

    QString m_path;
    qint64 m_bytes = -1;
    bool m_counting = false;
    // Bumped by every new path; a count whose number is no longer current
    // stops at its next file.
    std::shared_ptr<std::atomic<quint64>> m_generation = std::make_shared<std::atomic<quint64>>(0);
    std::shared_ptr<std::atomic<qint64>> m_running;
    // Shows the total so far, a few times a second, while a big folder is
    // still being counted.
    QTimer m_progress;
};
