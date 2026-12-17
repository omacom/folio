#pragma once

#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>
#include <QWindow>
#include <functional>

struct _GSettings;
class QFileSystemWatcher;
class QJsonObject;
class QSaveFile;

// Preferences shared by Files, its chooser and its separate preview process.
// Only the UI thread uses this object; workers read the published policy.
class Privacy : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool showRecents READ showRecents NOTIFY changed)
    Q_PROPERTY(bool recordRecents READ recordRecents NOTIFY changed)
    Q_PROPERTY(bool desktopAllowsRecents READ desktopAllowsRecents NOTIFY changed)
    Q_PROPERTY(bool finishingRecents READ finishingRecents NOTIFY changed)
    Q_PROPERTY(bool canClearRecents READ canClearRecents NOTIFY changed)
    Q_PROPERTY(bool clearingRecents READ clearingRecents NOTIFY changed)
    Q_PROPERTY(bool reuseThumbnails READ reuseThumbnails NOTIFY changed)
    Q_PROPERTY(bool saveThumbnails READ saveThumbnails NOTIFY changed)
    Q_PROPERTY(bool finishingCache READ finishingCache NOTIFY changed)
    Q_PROPERTY(QString thumbnailEpoch READ thumbnailEpoch NOTIFY thumbnailEpochChanged)
    Q_PROPERTY(bool rememberFolderSorts READ rememberFolderSorts NOTIFY changed)
    Q_PROPERTY(bool rememberPluginItems READ rememberPluginItems NOTIFY changed)
    Q_PROPERTY(QVariantMap pluginOptions READ pluginOptions NOTIFY changed)
    Q_PROPERTY(bool pluginChangesPending READ pluginChangesPending NOTIFY changed)

public:
    struct PluginPolicy {
        bool load = true, dropbox = true, localSend = true, tailscale = true, transcode = true;
        bool custom = true, polls = true, fileDetails = true;
    };
    enum class RecentRecording { Disabled, FolioOnly, ImportDesktop };

    static Privacy &instance();
    static void registerQmlType();

    bool showRecents() const { return m_showRecents; }
    Q_INVOKABLE void setShowRecents(bool show, QWindow *owner = nullptr);
    bool recordRecents() const { return m_recentRecording != RecentRecording::Disabled; }
    Q_INVOKABLE void setRecordRecents(bool record, QWindow *owner = nullptr);
    bool desktopAllowsRecents() const { return m_desktopAllowsRecents; }
    bool finishingRecents() const { return m_finishingRecents; }
    bool canClearRecents() const;
    bool clearingRecents() const { return m_clearingRecents; }
    Q_INVOKABLE void clearRecentsAndStopRecording(QWindow *initiator);
    bool reuseThumbnails() const { return canReuseThumbnails(thumbnailCacheRevision()); }
    bool saveThumbnails() const { return canSaveThumbnails(thumbnailCacheRevision()); }
    bool finishingCache() const { return m_finishingCache; }
    QString thumbnailEpoch() const { return QString::number(thumbnailCacheRevision()); }
    Q_INVOKABLE void setReuseThumbnails(bool reuse, QWindow *owner = nullptr);
    Q_INVOKABLE void setSaveThumbnails(bool save, QWindow *owner = nullptr);
    bool rememberFolderSorts() const { return m_rememberFolderSorts; }
    Q_INVOKABLE void setRememberFolderSorts(bool remember, QWindow *owner = nullptr);
    bool rememberPluginItems() const { return m_rememberPluginItems; }
    Q_INVOKABLE void setRememberPluginItems(bool remember, QWindow *owner = nullptr);
    bool loadPlugins() const { return m_plugins.load; }
    PluginPolicy pluginPolicy() const { return m_plugins; }
    PluginPolicy pluginPolicyAtLaunch() const { return m_pluginsAtLaunch; }
    QVariantMap pluginOptions() const;
    bool pluginChangesPending() const;
    Q_INVOKABLE void setPluginOption(const QString &key, bool enabled, QWindow *owner = nullptr);

    // A reader retains its starting revision so even a quick off/on
    // can't revive an old result.
    static quint64 recentsRevision();
    static bool recentsAllowed();
    static quint64 recentRecordingRevision();
    static bool mayRecordRecents(quint64 revision);
    // Use the published preference for watch selection only, not for history I/O.
    bool canWatchDesktopRecents() const {
        return m_recentRecording == RecentRecording::ImportDesktop && mayRecordRecents(recentRecordingRevision());
    }
    // Sample again under the Folio index's writer lock. A peer's opt-out
    // mustn't wait on our file watcher.
    static RecentRecording recentRecordingPreferences();
    // A toggle retires old thumbnail requests without deleting cached files.
    // Previews read directly from the source don't depend on this policy.
    static quint64 thumbnailCacheRevision();
    static bool canReuseThumbnails(quint64 revision);
    static bool canSaveThumbnails(quint64 revision);
    // Linearize admission to actual opens and writes. Revocation closes
    // admission immediately and waits for already-admitted I/O off the UI
    // thread before the menu reports that the change has finished.
    static bool accessRecents(quint64 revision, const std::function<bool()> &io);
    static bool accessRecentRecording(quint64 revision, const std::function<bool()> &io);
    static bool readCachedThumbnail(quint64 revision, const std::function<bool()> &io);
    static bool writeCachedThumbnail(quint64 revision, const std::function<bool()> &io);

signals:
    void changed();
    void recentsAllowedChanged();
    void thumbnailEpochChanged();
    void rememberFolderSortsChanged();
    void rememberPluginItemsChanged();
    void recentsFinished(const QString &message, bool error, QWindow *owner);
    void failed(const QString &message, QWindow *owner);

private:
    friend class PrivacyTests;
    struct OptionsRead;
    using CommitOptions = std::function<bool(QSaveFile &)>;
    static bool commitOptions(QSaveFile &file);
    explicit Privacy(QObject *parent);
    ~Privacy() override;
    void setOption(const QString &key, bool enabled, QWindow *owner);
    bool saveOption(const QString &key, bool enabled, const CommitOptions &commit = commitOptions);
    bool saveOptions(const QJsonObject &delta, const CommitOptions &commit);
    bool writeOptions(const QByteArray &bytes, const CommitOptions &commit = commitOptions) const;
    void reportRecentsResult(const QPointer<QWindow> &initiator, const QString &message, bool error);
    void readOptions();
    void refreshOptions(bool periodic = false);
    void applyOptions(OptionsRead read, bool periodic);
    void publishOptions(const OptionsRead &read, bool skipUnchanged);
    void readDesktopPolicy();
    void updatePolicies();
    bool checkFinishing();

    const QString m_path, m_profileMarker;
    QFileSystemWatcher *const m_watcher;
    QTimer m_ioRetry, m_optionsRetry, m_optionsDeadline;
    _GSettings *m_desktop = nullptr;
    bool m_seenOptions = false;
    bool m_optionsAvailable = false;
    QStringList m_probedStores;
    quint64 m_optionsGeneration = 0;
    bool m_refreshingOptions = false, m_reloadOptionsAfterRefresh = false;
    bool m_showRecents = true;
    RecentRecording m_recentRecording = RecentRecording::ImportDesktop;
    bool m_desktopAllowsRecents = true;
    bool m_sharedDesktopSettings = false;
    bool m_wantReuseThumbnails = true;
    bool m_wantSaveThumbnails = true;
    bool m_rememberFolderSorts = true;
    bool m_rememberPluginItems = true;
    PluginPolicy m_plugins;
    PluginPolicy m_pluginsAtLaunch;
    bool m_finishingRecents = false;
    bool m_finishingCache = false;
    bool m_clearingRecents = false;
};
