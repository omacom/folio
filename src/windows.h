#pragma once

#include <QList>
#include <QDBusConnection>
#include <QObject>
#include <QPointer>
#include <QQmlComponent>
#include <functional>
#include <optional>

class Backend;
class FileOps;
class Places;
class Plugins;
class QQmlContext;
class QQmlEngine;
struct OpenFolder;

// Folio's windows, all in one process. Each has its own folder, history,
// preview and file work (a Backend and a FileOps); they share the theme,
// the sidebar, the thumbnail cache and the compiled interface, so Ctrl+N
// opens a window in the time it takes to draw one rather than to start an
// app.
class Windows : public QObject {
    Q_OBJECT

public:
    explicit Windows(QQmlEngine *engine, Plugins *plugins, Places *places = nullptr, QObject *parent = nullptr);
    ~Windows() override;

    // Accepts a path, a file:// URI (how launchers and xdg-open pass folders),
    // or nothing for home. A file (or dangling symlink) opens its folder with
    // the entry selected.
    static QString startPath(const QString &arg, QString *select);

    // Opens a window on a folder, or on a file's folder with it selected;
    // with a `chooser`, a file chooser's window, answering it (and attached as
    // transient-for `parentWindow` when given). Null if the interface failed
    // to load (the errors are on stderr).
    Backend *open(const QString &folder, const QString &select = {}, QObject *chooser = nullptr,
                  const QString &parentWindow = {});

    // The most recently opened window.
    Backend *latest() const;

    // The folder each pane shows, for file choosers to offer. Not the trash,
    // nor the views: no file can be opened from or saved to those by path.
    // Those of the window `except` is the backend of are left out.
    QList<OpenFolder> openFolders(const Backend *except = nullptr) const;

    // Has the windows opened from now on list, at the foot of the sidebar,
    // the folders open in others and in the terminals read from `proc`. A
    // file chooser's window has its own list.
    void listOpenFolders(const QDBusConnection &bus = QDBusConnection::sessionBus(),
                         const QString &proc = QStringLiteral("/proc"));

    // Splits a window: a second folder pane, with its own folder, history
    // and selection, starting at `folder`. Returns the pane, for Main.qml to
    // put on the right.
    Q_INVOKABLE QObject *openSplit(QObject *window, const QString &folder);
    Q_INVOKABLE void closeSplit(QObject *window);

private:
    struct Pane {
        QPointer<QObject> item;
        Backend *backend = nullptr;
        FileOps *fileOps = nullptr;
        QQmlContext *context = nullptr;
    };
    // The window's own pane is the window itself (its item is the
    // QQuickWindow); the split is empty until Ctrl+Alt+N.
    struct Window {
        Pane main;
        Pane split;
        // When it last had the keyboard, in milliseconds since the epoch.
        qint64 used = 0;
    };
    Pane makePane(QQmlComponent &component, QQmlContext *parent, QObject *chooser = nullptr);
    Window *find(QObject *window);
    void release(Pane &pane);
    void close(QObject *window);

    QQmlEngine *m_engine;
    Plugins *m_plugins;
    Places *m_places;
    std::optional<QDBusConnection> m_bus;
    QString m_proc;
    QQmlComponent m_component;
    QQmlComponent m_pane;
    // Most recently used first.
    QList<Window> m_windows;
    // Panes queued for deleteLater(), tracked so ~Windows() can destroy any
    // still alive before the QQmlEngine unwinds.
    QList<QPointer<QObject>> m_releasing;
};
