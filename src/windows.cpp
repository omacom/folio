#include "windows.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>
#include <memory>
#include <utility>

#include "backend.h"
#include "fileops.h"
#include "foreignparent.h"

static void initQmlCache() {
    Q_INIT_RESOURCE(qmlcache_folio_core);
}

QString Windows::startPath(const QString &arg, QString *select) {
    if (arg.isEmpty())
        return QDir::homePath();
    const QUrl url(arg);
    const QString path = url.isLocalFile() ? url.toLocalFile() : QFileInfo(arg).absoluteFilePath();
    const QFileInfo info(path);
    if (info.isDir())
        return info.absoluteFilePath();
    if (info.exists() || info.isSymLink()) {
        if (select)
            *select = info.fileName();
        return info.absolutePath();
    }
    return QDir::homePath();
}

Windows::Windows(QQmlEngine *engine, Plugins *plugins, Places *places, QObject *parent)
    : QObject(parent), m_engine(engine), m_plugins(plugins), m_places(places),
      m_component((initQmlCache(), engine), QUrl("qrc:/FolioUI/Main.qml")),
      m_pane(engine, QUrl("qrc:/FolioUI/FolderPane.qml")) {
    // Main.qml calls windows.openSplit() and windows.closeSplit().
    engine->rootContext()->setContextProperty("windows", this);
    // Only a file chooser's windows have one.
    engine->rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
}

Windows::~Windows() {
    // Destroy panes queued via deleteLater() and any still-open windows while
    // their contexts, backends, and the QQmlEngine are still alive.
    const QList<QPointer<QObject>> releasing = std::exchange(m_releasing, {});
    for (const QPointer<QObject> &item : releasing) {
        if (item) {
            item->disconnect(this);
            delete item.data();
        }
    }
    const QList<Window> open = std::exchange(m_windows, {});
    for (const Window &w : open) {
        if (w.main.item)
            w.main.item->disconnect(this);
        delete w.split.item.data();
        delete w.main.item.data();
    }
}

Windows::Pane Windows::makePane(QQmlComponent &component, QQmlContext *parent, QObject *chooser) {
    // A context per pane overrides `backend` and `fileOps`; everything else
    // comes from the contexts above it, shared.
    Pane pane;
    pane.context = new QQmlContext(parent, this);
    pane.backend = new Backend({}, this);
    pane.backend->setPlugins(m_plugins);
    if (m_places)
        pane.backend->setPlaces(m_places);
    pane.fileOps = new FileOps(this);
    pane.backend->setFileOps(pane.fileOps);
    pane.context->setContextProperty("backend", pane.backend);
    pane.context->setContextProperty("fileOps", pane.fileOps);
    if (chooser) {
        pane.context->setContextProperty("chooser", chooser);
        pane.backend->setChoosing(true);
    }
    pane.item = component.create(pane.context);
    if (!pane.item) {
        qWarning().noquote() << component.errorString();
        release(pane);
        return {};
    }
    connect(pane.backend, &Backend::newWindowRequested, this, [this](const QString &path) { open(path); });
    return pane;
}

Backend *Windows::open(const QString &folder, const QString &select, QObject *chooser, const QString &parentWindow) {
    Pane main = makePane(m_component, m_engine->rootContext(), chooser);
    auto *window = qobject_cast<QQuickWindow *>(main.item);
    if (!window) {
        release(main);
        return nullptr;
    }
    if (!parentWindow.isEmpty())
        ForeignParent::attach(window, parentWindow);
    m_windows.prepend({main, {}});
    connect(window, &QWindow::activeChanged, this, [this, window] {
        if (Window *w = find(window); w && window->isActive())
            w->focused = now();
    });
    connect(window, &QQuickWindow::closing, this, [this, window] { close(window); });

    if (select.isEmpty()) {
        main.backend->navigate(folder);
    } else {
        if (select.startsWith('.'))
            main.backend->folder()->setShowHidden(true);
        main.backend->showItem(folder + "/" + select);
    }
    return main.backend;
}

qint64 Windows::now() {
    return QDeadlineTimer::current().deadline();
}

Windows::Window *Windows::here(qint64 focus) {
    if (m_windows.size() == 1)
        return &m_windows.first();
    for (Window &w : m_windows)
        if (auto *window = qobject_cast<QWindow *>(w.main.item); window && window->isActive() && w.focused >= focus)
            return &w;
    return nullptr;
}

bool Windows::show(const Window &window, const QString &folder, const QString &select) {
    auto *pane = window.main.item ? window.main.item->property("activePane").value<QObject *>() : nullptr;
    // A dialog covers its own pane, and either can have one.
    if (!pane || window.main.item->property("modalOpen").toBool())
        return false;
    auto *backend = pane->property("paneBackend").value<Backend *>();
    if (!backend || backend->choosing())
        return false;
    if (select.isEmpty()) {
        backend->showFolder(folder);
    } else {
        if (select.startsWith('.'))
            backend->folder()->setShowHidden(true);
        backend->showItem(folder + "/" + select);
    }
    return true;
}

void Windows::showHere(const QString &folder, const QString &select, Asked asked, std::function<void(bool)> done) {
    if (m_windows.isEmpty() || now() > asked.until) {
        done(false);
        return;
    }
    if (const Window *w = here(asked.focus)) {
        done(show(*w, folder, select));
        return;
    }
    auto *wait = new QTimer(this);
    wait->setSingleShot(true);
    // Disconnecting doesn't take back what's queued already.
    const auto arrived = [this, wait, folder, select, asked, done = std::move(done),
                          answered = std::make_shared<bool>(false)](bool late) {
        if (*answered)
            return;
        const Window *w = here(asked.focus);
        if (!w && !late)
            return;
        *answered = true;
        wait->disconnect();
        qGuiApp->disconnect(wait);
        wait->deleteLater();
        done(w && now() <= asked.until && show(*w, folder, select));
    };
    connect(wait, &QTimer::timeout, this, [arrived] { arrived(true); });
    // Once the window knows too.
    connect(qGuiApp, &QGuiApplication::focusWindowChanged, wait, [arrived] { arrived(false); }, Qt::QueuedConnection);
    wait->start(int(qBound(qint64(0), asked.until - now(), qint64(patience))));
}

Backend *Windows::latest() const {
    return m_windows.isEmpty() ? nullptr : m_windows.first().main.backend;
}

void Windows::close(QObject *window) {
    for (int i = 0; i < m_windows.size(); ++i) {
        if (m_windows[i].main.item != window)
            continue;
        Window w = m_windows.takeAt(i);
        // The right pane goes before the window holding it. Releasing a
        // backend also closes its preview, if one is open.
        release(w.split);
        release(w.main);
        return;
    }
}

Windows::Window *Windows::find(QObject *window) {
    for (Window &w : m_windows)
        if (w.main.item == window)
            return &w;
    return nullptr;
}

QObject *Windows::openSplit(QObject *window, const QString &folder) {
    Window *w = find(window);
    if (!w)
        return nullptr;
    if (!w->split.item) {
        // Inside the window's context, with its own backend and file work.
        w->split = makePane(m_pane, w->main.context);
        if (!w->split.item)
            return nullptr;
        w->split.backend->setChoosing(w->main.backend->choosing());
        // Owned here, not by QML's garbage collector, though QML holds it.
        QQmlEngine::setObjectOwnership(w->split.item, QQmlEngine::CppOwnership);
        w->split.backend->navigate(folder);
    }
    return w->split.item;
}

void Windows::closeSplit(QObject *window) {
    if (Window *w = find(window))
        release(w->split);
}

void Windows::release(Pane &pane) {
    // The pane goes first, then what its QML was bound to. Its file work
    // goes once it's done, so what that changes can still be undone.
    if (pane.item) {
        m_releasing.removeIf([](const QPointer<QObject> &p) { return p.isNull(); });
        m_releasing.append(pane.item);
        pane.item->deleteLater();
    }
    if (pane.backend)
        pane.backend->deleteLater();
    if (pane.fileOps)
        pane.fileOps->deleteWhenDone();
    if (pane.context)
        pane.context->deleteLater();
    pane = {};
}
