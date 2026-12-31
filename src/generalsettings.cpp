#include "generalsettings.h"

#include "pathwatch.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QPromise>
#include <QQmlEngine>
#include <QSettings>
#include <QThread>
#include <QVariant>
#include <utility>

namespace {

// Top-level keys, like the last-used viewMode. QSettings writes a group named
// "general" as [%General], which a new process reads back as "General/".
const auto startFolderKey = QStringLiteral("startFolder");
const auto newWindowViewKey = QStringLiteral("newWindowView");
const auto fileThumbnailsKey = QStringLiteral("fileThumbnails");

QString viewChoice(const QString &view) {
    return view == "columns" || view == "list" || view == "grid" ? view : QStringLiteral("last");
}

struct Choices {
    QString startFolder;
    QString view;
    bool thumbnails;
};

bool isFolder(const QString &path) {
    if (!QDir::isAbsolutePath(path) || path.startsWith(':'))
        return false;
    const QFileInfo info(path);
    return info.isDir() && info.isReadable() && info.isExecutable();
}

} // namespace

GeneralSettings::GeneralSettings(QObject *parent) : QObject(parent), m_watcher(new QFileSystemWatcher) {
    // Registering a watch touches the same potentially stalled mount as the read.
    auto *thread = new QThread;
    connect(thread, &QThread::finished, m_watcher, &QObject::deleteLater);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    m_watcher->moveToThread(thread);
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    connect(m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_debounce.start(); });
    connect(m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_debounce.start(); });
    connect(&m_debounce, &QTimer::timeout, this, &GeneralSettings::reload);
    thread->start();
}

GeneralSettings::~GeneralSettings() {
    // The worker owns the watcher and never needs this object to finish.
    m_watcher->thread()->quit();
}

GeneralSettings &GeneralSettings::instance() {
    static auto *const settings = new GeneralSettings(QCoreApplication::instance());
    return *settings;
}

void GeneralSettings::registerQml() {
    qmlRegisterSingletonType<GeneralSettings>("Folio", 1, 0, "GeneralSettings", [](QQmlEngine *, QJSEngine *) -> QObject * {
        auto *settings = &instance();
        QQmlEngine::setObjectOwnership(settings, QQmlEngine::CppOwnership);
        return settings;
    });
}

void GeneralSettings::reload() {
    if (m_refreshing) {
        m_reloadPending = true;
        return;
    }
    m_refreshing = true;
    auto *work = new QFutureWatcher<Choices>(this);
    connect(work, &QFutureWatcherBase::finished, this, [this, work] {
        work->deleteLater();
        m_refreshing = false;
        // Collapse requests during a slow read into one fresh snapshot. Never
        // publish an old value over a local save, even for a single frame.
        if (std::exchange(m_reloadPending, false)) {
            reload();
            return;
        }
        if (!work->future().resultCount()) {
            emit reloadFinished(false);
            return;
        }
        const auto choices = work->result();
        if (m_startFolder != choices.startFolder) {
            m_startFolder = choices.startFolder;
            emit startFolderChanged();
        }
        if (m_newWindowView != choices.view) {
            m_newWindowView = choices.view;
            emit newWindowViewChanged();
        }
        if (m_fileThumbnails != choices.thumbnails) {
            m_fileThumbnails = choices.thumbnails;
            emit fileThumbnailsChanged();
        }
        // A window waiting for its initial view also needs to know when
        // the read matched the cache. Superseded reads finish above instead.
        emit reloadFinished(true);
    });
    QPromise<Choices> promise;
    promise.start();
    work->setFuture(promise.future());
    QMetaObject::invokeMethod(m_watcher, [watcher = m_watcher, promise = std::move(promise)]() mutable {
        QSettings settings;
        // Saving replaces folio.conf. Watch its folder too and sync after
        // arming to catch replacements during watch setup.
        armPathWatch(*watcher, {settings.fileName()}, true);
        settings.sync();
        const Choices choices{settings.value(startFolderKey).toString(),
                              viewChoice(settings.value(newWindowViewKey).toString()),
                              settings.value(fileThumbnailsKey, true).toBool()};
        if (settings.status() == QSettings::NoError)
            promise.addResult(choices);
        promise.finish();
    }, Qt::QueuedConnection);
}

bool GeneralSettings::savePreference(const QString &key, const QVariant &value) {
    // Another process may have changed the file since the last refresh.
    // Compare against the cache only for notifications, never to skip a save.
    QSettings settings;
    settings.setValue(key, value);
    settings.sync();
    if (settings.status() != QSettings::NoError)
        return false;
    if (m_refreshing)
        m_reloadPending = true;
    return true;
}

QString GeneralSettings::startupFolder() {
    const QString folder = QSettings().value(startFolderKey).toString();
    return isFolder(folder) ? folder : QDir::homePath();
}

QString GeneralSettings::setStartFolder(const QString &path) {
    QString folder = path;
    if (folder == "~" || folder.startsWith("~/"))
        folder.replace(0, 1, QDir::homePath());
    if (!folder.isEmpty()) {
        folder = QDir::cleanPath(folder);
        if (!isFolder(folder))
            return tr("Enter the path of an existing, readable folder.");
        if (folder == QDir::homePath())
            folder.clear();
    }
    if (!savePreference(startFolderKey, folder))
        return tr("Couldn't save General settings.");
    if (folder != m_startFolder) {
        m_startFolder = folder;
        emit startFolderChanged();
    }
    return {};
}

QString GeneralSettings::setNewWindowView(const QString &view) {
    const QString choice = viewChoice(view);
    if (!savePreference(newWindowViewKey, choice))
        return tr("Couldn't save General settings.");
    if (choice != m_newWindowView) {
        m_newWindowView = choice;
        emit newWindowViewChanged();
    }
    // A choice saved here is for future windows, not ones already opening.
    emit newWindowViewSaved();
    return {};
}

QString GeneralSettings::setFileThumbnails(bool enabled) {
    if (!savePreference(fileThumbnailsKey, enabled))
        return tr("Couldn't save General settings.");
    if (enabled != m_fileThumbnails) {
        m_fileThumbnails = enabled;
        emit fileThumbnailsChanged();
    }
    return {};
}
