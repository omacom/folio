#pragma once

#include <QObject>
#include <QStringList>
#include <QVariantMap>
#include <atomic>
#include <functional>
#include <memory>

// What Properties says about some files or folders: for one item, its
// type, where it is, when it was made, changed and last opened, its owner
// and permissions, and where a link points; for any, how much they take.
// A folder's size is the sum of everything in it, which can take a while
// on a big one, so it's counted off the UI thread and `facts` grows as it
// goes: `bytes`, `files` and `folders` so far, with `measuring` true
// until the count is done. The count stays on each folder's own drive, so
// a mount inside one (a network share, a phone) isn't crawled.
class Inspection : public QObject {
    Q_OBJECT
    Q_PROPERTY(QStringList paths READ paths WRITE setPaths NOTIFY pathsChanged)
    Q_PROPERTY(QVariantMap facts READ facts NOTIFY factsChanged)
    Q_PROPERTY(bool measuring READ measuring NOTIFY measuringChanged)

public:
    explicit Inspection(QObject *parent = nullptr);
    ~Inspection() override;

    QStringList paths() const { return m_paths; }
    void setPaths(const QStringList &paths);
    QVariantMap facts() const { return m_facts; }
    // Reads one item's owner and permissions again, after they've changed,
    // leaving the rest (a folder's count among them) as it is. Off the UI
    // thread: on a slow drive or network share even that can take a while.
    Q_INVOKABLE void rereadMode();
    bool measuring() const { return m_measuring; }

    // What's read of one item at once: everything but a folder's size.
    // Static, for tests.
    static QVariantMap read(const QString &path);
    // Only its permissions and owner (mode, permissions, octal, owner,
    // group, yours). Static, for tests.
    static QVariantMap readMode(const QString &path);
    // A mode as octal digits ("0755"), and as ls writes it ("rwxr-xr-x").
    static QString octal(uint mode);
    static QString symbolic(uint mode);

    // The running totals a count reports.
    struct Totals {
        qint64 bytes = 0, onDisk = 0, files = 0, folders = 0, unreadable = 0;
    };
    // Adds up `paths` and all they hold, each once even when one is inside
    // another, following the paths themselves when they're links but no
    // link inside them, and never leaving each top item's drive. `report` is called now and then with the
    // totals so far; the count stops early once `stop` is set. Static, for
    // tests.
    static Totals measure(const QStringList &paths, const std::atomic<bool> &stop,
                          const std::function<void(const Totals &)> &report = {});

signals:
    void pathsChanged();
    void factsChanged();
    void measuringChanged();
    // What rereadMode read is in `facts`.
    void modeReread();

private:
    void setMeasuring(bool measuring);
    void apply(const Totals &totals, bool done);

    QStringList m_paths;
    QVariantMap m_facts;
    bool m_measuring = false;
    // Which reading of the permissions is the latest: an earlier one that
    // finishes later is dropped.
    int m_modeReads = 0;
    // The running count's flag, set to stop it when the paths change or
    // the dialog goes.
    std::shared_ptr<std::atomic<bool>> m_stop;
};
