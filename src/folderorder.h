#pragma once

#include <QFileSystemWatcher>
#include <QHash>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <memory>

// The order a folder's items were dragged into, for the "custom" sort: names
// by folder, in order.json beside folio.conf. Safe to read from any thread.
class FolderOrder : public QObject {
    Q_OBJECT

public:
    static FolderOrder &instance();
    // Each placed item's position in its folder, by its path.
    static std::shared_ptr<const QHash<QString, int>> ranks();
    static QStringList names(const QString &folder);
    // Both save the file, and say why when they can't: it's left as it was.
    static QString set(const QString &folder, const QStringList &names);
    // Puts `arrived` before or after `anchor`, all of them names in `folder`,
    // where `shown` were in this order. What isn't placed yet shows first, so
    // it's kept there, and with `foldersFirst` so are the folders. Without the
    // anchor, nothing is placed.
    static QString insert(const QString &folder, const QStringList &shown, const QStringList &arrived,
                          const QString &anchor, bool after, bool foldersFirst);
    // An item keeps its place, and a folder its order, under a new name.
    static QString renamed(const QString &from, const QString &to);
    // Another file than the default, for tests.
    static void setFile(const QString &file);

signals:
    // Here or by another Folio.
    void changed(const QString &folder);

private:
    FolderOrder();
    void announce();

    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
    // The orders last announced, to tell which folders changed since.
    QHash<QString, QStringList> m_announced;
};
