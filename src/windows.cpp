#include "windows.h"

#include <QDir>
#include <QFileInfo>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QUrl>
#include <QVariant>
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
        if (w.item)
            w.item->disconnect(this);
        delete w.item.data();
        for (const Pane &pane : w.panes)
            delete pane.item.data();
    }
}

Windows::Pane Windows::makePane(QQmlContext *parent, bool choosing) {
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
    pane.backend->setChoosing(choosing);
    pane.item = m_pane.createWithInitialProperties({{"presented", false}}, pane.context);
    if (!pane.item) {
        qWarning().noquote() << m_pane.errorString();
        release(pane);
        return {};
    }
    QQmlEngine::setObjectOwnership(pane.item, QQmlEngine::CppOwnership);
    connect(pane.backend, &Backend::newWindowRequested, this, [this](const QString &path) { open(path); });
    return pane;
}

Backend *Windows::open(const QString &folder, const QString &select, QObject *chooser, const QString &parentWindow) {
    auto *context = new QQmlContext(m_engine->rootContext(), this);
    context->setContextProperty("chooser", chooser);
    // Only the FolderPane contexts own a backend and file work. Window-level
    // controls get them from the active pane once it has been attached.
    context->setContextProperty("backend", static_cast<QObject *>(nullptr));
    context->setContextProperty("fileOps", static_cast<QObject *>(nullptr));
    Pane main = makePane(context, chooser != nullptr);
    if (!main.item) {
        context->deleteLater();
        return nullptr;
    }
    auto *item = m_component.createWithInitialProperties({{"initialPane", QVariant::fromValue(main.item.data())}}, context);
    auto *window = qobject_cast<QQuickWindow *>(item);
    if (!window || !window->property("activeBackend").value<Backend *>()) {
        qWarning().noquote() << m_component.errorString();
        releaseItem(item);
        release(main);
        context->deleteLater();
        return nullptr;
    }
    if (!parentWindow.isEmpty())
        ForeignParent::attach(window, parentWindow);
    main.item->setParent(window);
    m_windows.prepend(Window{window, context, chooser != nullptr, {main}});
    connect(window, &QQuickWindow::closing, this, [this, window] { close(window); });

    if (select.isEmpty()) {
        main.backend->navigate(folder);
    } else {
        if (select.startsWith('.'))
            main.backend->folder()->setShowHidden(true);
        main.backend->showItem(folder + "/" + select);
    }
    window->show();
    return main.backend;
}

Backend *Windows::latest() const {
    if (m_windows.isEmpty() || !m_windows.first().item)
        return nullptr;
    return m_windows.first().item->property("activeBackend").value<Backend *>();
}

void Windows::close(QObject *window) {
    for (int i = 0; i < m_windows.size(); ++i) {
        if (m_windows[i].item.data() != window)
            continue;
        Window w = m_windows.takeAt(i);
        releaseItem(w.item);
        for (Pane &pane : w.panes)
            release(pane);
        w.context->deleteLater();
        return;
    }
}

Windows::Window *Windows::find(QObject *window) {
    for (Window &w : m_windows)
        if (w.item.data() == window)
            return &w;
    return nullptr;
}

QObject *Windows::openPane(QObject *window) {
    Window *w = find(window);
    if (!w)
        return nullptr;
    Pane pane = makePane(w->context, w->choosing);
    if (!pane.item)
        return nullptr;
    pane.item->setParent(w->item.data());
    w->panes.append(pane);
    return pane.item;
}

void Windows::closePane(QObject *window, QObject *item) {
    Window *w = find(window);
    if (!w)
        return;
    for (int i = 0; i < w->panes.size(); ++i) {
        if (w->panes[i].item == item) {
            Pane pane = w->panes.takeAt(i);
            release(pane);
            return;
        }
    }
}

void Windows::releaseItem(QObject *item) {
    if (!item)
        return;
    m_releasing.removeIf([](const QPointer<QObject> &p) { return p.isNull(); });
    m_releasing.append(item);
    item->deleteLater();
}

void Windows::release(Pane &pane) {
    // The pane goes first, then what its QML was bound to. Its file work
    // goes once it's done, so what that changes can still be undone.
    releaseItem(pane.item);
    if (pane.backend)
        pane.backend->deleteLater();
    if (pane.fileOps)
        pane.fileOps->deleteWhenDone();
    if (pane.context)
        pane.context->deleteLater();
    pane = {};
}
