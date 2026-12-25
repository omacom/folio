#pragma once

#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVector>
#include <atomic>
#include <functional>
#include <sys/stat.h>

class QFile;

// Folders in home the user may not open, unlocked for this Folio alone: once
// Omarchy has the password, folio-unlock-helper runs as root and reads them
// for Folio over a socket pair nothing else holds. Nothing on disk changes,
// and nothing else gets in: not a terminal, another app or another Folio.
// It ends when Folio does, however it ends, and the next one asks again.
//
// Paths are Folio's own, under the folder as it was shown or by its real
// path. Everything here may be called from any thread; each folder's
// requests take their turn.
class Unlocked : public QObject {
    Q_OBJECT
public:
    static Unlocked *instance();

    // An item as the helper read it: what a link inside the folder leads to,
    // or the link itself with `linkError` saying why it wasn't followed.
    struct Item {
        // From stat(), its real path from the unlocked folder.
        QByteArray name;
        struct stat st{};
        bool ok = false;
        // A link, which `st` follows when it stays inside.
        bool link = false;
        int linkError = 0;
    };

    // Asks for the password and starts the helper for `real`, the folder's
    // real path, shown at `shown`. `done` gets, on `context`'s thread, an
    // empty problem once the folder can be read, or why not; `dismissed`
    // when the password prompt was closed.
    using Done = std::function<void(const QString &problem, bool dismissed)>;
    static void start(const QString &shown, const QString &real, QObject *context, const Done &done);
    // Whether `path` is an unlocked folder or inside one.
    static bool covers(const QString &path);
    // Whether it's inside one: the unlocked folder itself is an item of the
    // folder it's in, renamed and put in the trash as any other there.
    static bool contains(const QString &path);
    // Whether it is one or leads into one by a link, or is to be made there.
    static bool leadsInto(const QString &path);
    // Whether one is somewhere in `folder`.
    static bool within(const QString &folder);

    // Each returns false, or -1, with errno set when it fails.
    // `each` returns false when it has enough, which ends it at once.
    static bool list(const QString &folder, const std::function<bool(Item &&)> &each);
    static bool list(const QString &folder, QVector<Item> *items, const std::function<bool()> &stop = {});
    static bool stat(const QString &path, Item *item);
    // A regular file opened for reading; the caller closes it.
    static int open(const QString &path);
    static bool makeFolder(const QString &path);
    // Never over an item that's there.
    static bool rename(const QString &from, const QString &to);
    // Folio moved `from` to `to`: an unlocked folder there stays unlocked,
    // and what's open in another app goes on being written back.
    static void moved(const QString &from, const QString &to);
    // For good: a folder goes with all it holds. An unlocked folder itself is
    // emptied, and then removed as the user.
    static bool remove(const QString &path);
    // What the regular file open as `fd` holds takes the place of the
    // regular file at `path`, whole or not at all, with its owner,
    // permissions and attributes. Only while the file is still as `known`,
    // which then gets what it is now; ESTALE when it isn't.
    static bool replace(const QString &path, int fd, struct stat *known);

    // Whether `path` is a folder, an unlocked one's items included.
    static bool isFolder(const QString &path);
    // Opens `file` at `path` for reading, through the helper when it's
    // unlocked.
    static bool open(QFile &file, const QString &path);
    // Copies an item out to `to`, which the user owns: a folder with all it
    // holds, the links in it as what they lead to (inside the folder), and
    // the rest left out, which `error` says though it returns true. Only the user can read what's made, or it isn't.
    // `bytes` counts what's copied; `stop` ends it,
    // removing a file stopped partway. `made` says whether it made anything
    // at `to`, even when it failed after.
    static bool copyOut(const QString &from, const QString &to, QString *error,
                        const std::function<bool()> &stop = {}, std::atomic<qint64> *bytes = nullptr,
                        bool *made = nullptr);
    // A file another app can open: `path` itself, or for an unlocked one a
    // copy in a folder of Folio's own under XDG_RUNTIME_DIR, which goes when
    // Folio quits. Empty, with `problem` saying why, when it can't be made.
    // Each time the copy of a file changes (saved in Vim, say), the change
    // is written back to the file, while Folio runs. One that couldn't be is
    // kept in unsavedFolder(), and `unsaved` gets why and where, on the main
    // thread, or a notification says it when `context` is gone. `stop` and
    // `bytes` are copyOut()'s.
    static QString shareable(const QString &path, QString *problem, const QPointer<QObject> &context = {},
                             const std::function<void(const QString &)> &unsaved = {},
                             const std::function<bool()> &stop = {}, std::atomic<qint64> *bytes = nullptr);
    // Where changes that couldn't be written back are kept, for the user
    // alone, until they remove them.
    static QString unsavedFolder();
    static bool isCopy(const QString &path);
    // Writes back what changed in the copies and hasn't been yet, waiting a
    // few seconds for it: before Folio quits, and in tests.
    static void saveCopies();

    // Why the helper at `path` mustn't be run as root, or empty when it may:
    // it's a file only root could have put there, in folders only root
    // can change, so no program of the user's can swap it before the
    // password is typed.
    static QString untrusted(const QString &path);

    // Ends every helper and removes the copies: when Folio quits, and in
    // tests.
    static void stopAll();
    // Run instead of pkexec and the installed helper, for tests: the
    // folder's real path is added.
    static inline QStringList command;

private:
    static bool copyTree(const QString &from, const QString &to, QString *error, const std::function<bool()> &stop,
                         std::atomic<qint64> *bytes, bool *made, bool *whole);
    static bool copyFile(const QString &from, const QString &to, mode_t mode, QString *error,
                         const std::function<bool()> &stop, std::atomic<qint64> *bytes);

signals:
    // An unlocked folder changed through Folio, or one can't be read any
    // more: no watch on it would say so.
    void changed();
};
