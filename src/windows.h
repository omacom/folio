#pragma once

#include <QList>
#include <QObject>
#include <QPointer>
#include <QQmlComponent>
#include <functional>
#include <limits>

class Backend;
class FileOps;
class Places;
class Plugins;
class QQmlContext;
class QQmlEngine;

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

    // Goes to a folder, as open() does, in the window with the keyboard: in
    // the pane used last, from where Back returns. With several windows and
    // none of them having it yet, it's waited for, but no longer than
    // `patience`. Says whether it went: not while a dialog is up, which
    // is about the files there.
    static constexpr int patience = 500;
    // When showing is asked for and given up on, by now(), which every
    // process reads the same.
    struct Asked {
        // When a window was asked to be given the keyboard: one that had it
        // before isn't that one. 0 when it has it already.
        qint64 focus = 0;
        // Whoever asked has opened a window of its own by then.
        qint64 until = std::numeric_limits<qint64>::max();
    };
    static qint64 now();
    void showHere(const QString &folder, const QString &select, Asked asked, std::function<void(bool)> done);

    // The most recently opened window.
    Backend *latest() const;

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
        // When it was last given the keyboard, by now().
        qint64 focused = 0;
    };
    Pane makePane(QQmlComponent &component, QQmlContext *parent, QObject *chooser = nullptr);
    Window *find(QObject *window);
    // The window with the keyboard, had since `focus`, or the only one; else
    // null.
    Window *here(qint64 focus);
    static bool show(const Window &window, const QString &folder, const QString &select);
    void release(Pane &pane);
    void close(QObject *window);

    QQmlEngine *m_engine;
    Plugins *m_plugins;
    Places *m_places;
    QQmlComponent m_component;
    QQmlComponent m_pane;
    // Most recently used first.
    QList<Window> m_windows;
    // Panes queued for deleteLater(), tracked so ~Windows() can destroy any
    // still alive before the QQmlEngine unwinds.
    QList<QPointer<QObject>> m_releasing;
};
