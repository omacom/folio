#pragma once

#include <QFileSystemWatcher>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>

// Color labels (tags) attached to local files and folders, stored in
// ~/.config/folio/labels.json so they work on every filesystem (including
// tmpfs and network mounts) and update live across every open view and window.
class Labels : public QObject {
    Q_OBJECT

public:
    static Labels *instance();

    // Canonical semantic label IDs in display order:
    // red, orange, yellow, green, blue, purple, gray.
    static const QStringList &validIds();
    static bool isValid(const QString &label);
    // Localized display name for a label ID ("Red", ...), or empty if unknown/none.
    static QString nameFor(const QString &label);
    // [{id, name}, ...] in display order, translated for the current language.
    static QVariantList availableLabels();

    // Storage path override for tests; empty uses <XDG_CONFIG_HOME>/folio/labels.json.
    static void setStorageFile(const QString &file);
    static QString storageFile();

    // Canonical label ID for `path`, or empty if unlabeled.
    QString labelFor(const QString &path);
    // Common label ID if every local path in `paths` shares the same non-empty label, else empty.
    QString commonLabel(const QStringList &paths);
    // True if at least one local path in `paths` has a non-empty label.
    bool hasAnyLabel(const QStringList &paths);

    // Assigns `label` (or clears when empty) on every local path in `paths`.
    // Returns false if `label` is non-empty and invalid, or if saving failed.
    bool setLabel(const QStringList &paths, const QString &label);
    bool clearLabel(const QStringList &paths) { return setLabel(paths, {}); }

    struct Change {
        enum Kind { Rename, Remove, Set };
        Kind kind;
        QString path;
        QString target;
        // For Remove: optional out-parameter receiving `path`'s pre-removal label
        // once the batch is committed.
        QString *captured = nullptr;
    };

    // Applies Rename / Remove / Set changes in exact execution order under a
    // single lock, disk read, disk write, and changed() emission. Returns false
    // if a Set label is invalid or reading/locking/writing storage fails.
    bool applyChanges(const QList<Change> &changes);

    // Moves labels from `from` (and any descendants under `from/`) to `to`.
    void renamed(const QString &from, const QString &to);
    void renamed(const QList<QPair<QString, QString>> &moves);
    // Removes labels for each path in `paths` (and any descendants under `p/`).
    void removed(const QStringList &paths);

    // Re-reads labels from disk and emits changed() if anything differed.
    void reload();

signals:
    // Emitted when labels changed on `paths` (empty list means all paths may have changed).
    void changed(const QStringList &paths);

private:
    explicit Labels(QObject *parent = nullptr);
    static QString normalizePath(const QString &path);
    void ensureLoaded();
    void loadFrom(const QString &filePath, bool notify);
    void watchStorage(const QString &filePath);
    static QHash<QString, QString> readFile(const QString &filePath, bool *existed = nullptr, bool *ok = nullptr);
    static bool writeFile(const QString &filePath, const QHash<QString, QString> &labels);
    static QStringList diffPaths(const QHash<QString, QString> &before, const QHash<QString, QString> &after);

    static QString s_storageFile;
    QString m_loadedPath;
    bool m_loaded = false;
    QHash<QString, QString> m_labels;
    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
};
