#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QString>
#include <QTimer>

// Display and launch defaults, separate from the Privacy policies. One copy
// per process, shared by its windows and panes.
class GeneralSettings : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString startFolder READ startFolder NOTIFY startFolderChanged)
    Q_PROPERTY(QString newWindowView READ newWindowView NOTIFY newWindowViewChanged)
    Q_PROPERTY(bool fileThumbnails READ fileThumbnails NOTIFY fileThumbnailsChanged)

public:
    ~GeneralSettings() override;
    static GeneralSettings &instance();
    static void registerQml();
    static QString startupFolder();

    QString startFolder() const { return m_startFolder; }
    QString newWindowView() const { return m_newWindowView; }
    bool fileThumbnails() const { return m_fileThumbnails; }
    // Files and the chooser share saved choices across processes. Request a
    // refresh when opening a window or Settings, without waiting for I/O.
    Q_INVOKABLE void reload();
    Q_INVOKABLE QString setStartFolder(const QString &path);
    Q_INVOKABLE QString setNewWindowView(const QString &view);
    Q_INVOKABLE QString setFileThumbnails(bool enabled);

signals:
    void startFolderChanged();
    void newWindowViewChanged();
    void fileThumbnailsChanged();
    void reloadFinished(bool success);
    void newWindowViewSaved();

private:
    explicit GeneralSettings(QObject *parent);
    bool savePreference(const QString &key, const QVariant &value);
    QString m_startFolder;
    QString m_newWindowView = QStringLiteral("last");
    bool m_fileThumbnails = true;
    QFileSystemWatcher *const m_watcher;
    QTimer m_debounce;
    bool m_refreshing = false;
    bool m_reloadPending = false;
};
