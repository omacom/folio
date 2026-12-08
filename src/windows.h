#pragma once

#include <QList>
#include <QObject>
#include <QPointer>
#include <QQmlComponent>

class Backend;
class FileOps;
class Places;
class Plugins;
class QQmlContext;
class QQmlEngine;
class QQuickWindow;

// Folio's windows, all in one process. Each folder pane has its own history,
// preview and file work. The windows share the theme, places, thumbnail
// cache and compiled interface.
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

    // The active pane of the most recently opened window.
    Backend *latest() const;

    // Main.qml arranges the panes into tabs and splits. A pane's context
    // lasts as long as its view, and its file work can finish after it closes.
    Q_INVOKABLE QObject *openPane(QObject *window);
    Q_INVOKABLE void closePane(QObject *window, QObject *item);

private:
    struct Pane {
        QPointer<QObject> item;
        Backend *backend = nullptr;
        FileOps *fileOps = nullptr;
        QQmlContext *context = nullptr;
    };
    struct Window {
        QPointer<QQuickWindow> item;
        QQmlContext *context;
        bool choosing;
        QList<Pane> panes;
    };
    Pane makePane(QQmlContext *parent, bool choosing);
    Window *find(QObject *window);
    void releaseItem(QObject *item);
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
