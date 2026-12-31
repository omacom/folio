#pragma once

#include <QCoreApplication>
#include <QList>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <QVariantList>

// Nautilus-style user scripts: executable files under
// $XDG_DATA_HOME/folio/scripts and $XDG_DATA_HOME/nautilus/scripts, with
// subfolders shown as nested submenus under Scripts in the right-click menu.
class Scripts {
    Q_DECLARE_TR_FUNCTIONS(Scripts)

public:
    struct Entry {
        QString name;
        QString path;
        QList<Entry> children;
        bool isFolder() const { return path.isEmpty(); }
    };

    // Default script directories in precedence order:
    // $XDG_DATA_HOME/folio/scripts, then $XDG_DATA_HOME/nautilus/scripts.
    static QStringList defaultFolders();

    // Discovers executable regular files (or symlinks to them) and non-empty
    // subfolders across `folders` (defaultFolders() when empty). Earlier
    // folders take precedence on duplicate relative paths; hidden entries
    // (leading '.') and symlink cycles are skipped.
    static QList<Entry> discover(const QStringList &folders = {});

    // Converts a discovered tree to QML-friendly maps:
    // script: {name, path}, subfolder: {name, children: [...]}.
    static QVariantList toVariantList(const QList<Entry> &entries);

    // Process environment with Nautilus-compatible script variables set:
    // NAUTILUS_SCRIPT_SELECTED_FILE_PATHS, NAUTILUS_SCRIPT_SELECTED_URIS,
    // and NAUTILUS_SCRIPT_CURRENT_URI.
    static QProcessEnvironment environment(const QStringList &paths, const QString &folder,
                                           const QProcessEnvironment &base = QProcessEnvironment::systemEnvironment());

    // Launches `scriptPath` detached with selected local `paths` as arguments
    // (relative to the working directory for descendants, absolute otherwise),
    // working directory set to `folder` (or the first selected path's folder
    // when `folder` isn't a local directory), and Nautilus-compatible env vars.
    static bool run(const QString &scriptPath, const QStringList &paths, const QString &folder,
                    QString *error = nullptr);
};
