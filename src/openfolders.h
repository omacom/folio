#pragma once

#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <functional>

class Windows;

// A folder open somewhere: what it's called there, and when it was last
// used, in milliseconds since the epoch.
struct OpenFolder {
    QString path;
    QString name;
    qint64 used = 0;
};

// Tells file choosers, which run in a process of their own, the folders this
// Folio's windows show. Every `folio` is a process too, so each takes a bus
// name with its own process in it; D-Bus lets go of the name with the
// process, however that ends, so there's never a stale one to clean up.
class OpenFoldersService : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.omarchy.folio.OpenFolders")

public:
    explicit OpenFoldersService(Windows *windows, QObject *parent);

    // Without a session bus, Folio runs on, and choosers don't know of it.
    static bool registerOn(Windows *windows, QDBusConnection bus = QDBusConnection::sessionBus());

public slots:
    // The folders, what each is called, and when it was last used.
    QStringList Folders(QStringList &names, QList<qlonglong> &used);

private:
    Windows *m_windows;
};

// The folders open elsewhere, for a window's sidebar: asked of every
// running Folio, without waiting on any of them, and those the terminals
// are in, whichever app they're in.
class OpenFolders : public QObject {
    Q_OBJECT
    // Each {name, path, icon, detail}, the one used last first. `detail` is
    // the folder it's in, for two of the same name.
    Q_PROPERTY(QVariantList folders READ folders NOTIFY changed)
    // Which of "windows" and "terminals" are asked.
    Q_PROPERTY(QStringList sources READ sources NOTIFY sourcesChanged)

public:
    static constexpr int most = 8;
    // A Folio held up by a server that's gone isn't waited for longer.
    static constexpr int patience = 1000;

    explicit OpenFolders(const QDBusConnection &bus = QDBusConnection::sessionBus(), QObject *parent = nullptr);

    QVariantList folders() const { return m_folders; }
    Q_INVOKABLE void refresh();
    QStringList sources() const { return m_sources; }
    // Has `source` asked or not from now on, in every window: it's kept in
    // folio.conf, which each reads as it refreshes.
    Q_INVOKABLE void offer(const QString &source, bool on);

    // The folder each terminal is in, read from `proc`: that of the program
    // running in it, or else of its shell, used when the terminal last took
    // a key. Not home, where every terminal starts, nor the root.
    static QList<OpenFolder> terminals(const QString &home, const QString &proc = QStringLiteral("/proc"),
                                       const QString &pts = QStringLiteral("/dev/pts"));
    // Where the terminals are read from; empty leaves them out.
    void setProc(const QString &proc) { m_proc = proc; }
    // What this process's other windows show, for a window's own list: it's
    // had from here, as over the bus the window itself would be in it.
    void setOthers(std::function<QList<OpenFolder>()> others) { m_others = std::move(others); }

    // The rows for what's open: each folder once, most recent first.
    static QVariantList rows(QList<OpenFolder> open, const QString &home);

signals:
    void changed();
    void sourcesChanged();

private:
    void askOthers();
    void ask(const QString &service);
    void arrived();
    void readSources();

    QDBusConnection m_bus;
    QVariantList m_folders;
    QStringList m_sources;
    QList<OpenFolder> m_found;
    QString m_proc = QStringLiteral("/proc");
    std::function<QList<OpenFolder>()> m_others;
    // Answers still to come; a refresh asked for meanwhile waits for them.
    int m_waiting = 0;
    bool m_again = false;
};
