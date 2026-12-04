#include "test_helpers.h"

#include <QDBusVariant>
#include <QSignalSpy>

#include <sys/stat.h>
#include <thread>

#include "mounter.h"

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

class PlacesDisksTests : public FolioTestBase {
    Q_OBJECT

private slots:
    void drivesChangeOnlyWhileNoFilesDo()
    {
        // A drive's change waits for every pane's file work, which may be
        // on it, and file work waits for a drive's change.
        QTemporaryDir dir;
        write(dir.filePath("a.txt"), "a");
        auto fake = fakeDisks();
        FileOps copying, formatting;
        QSignalSpy refused(&formatting, &FileOps::failed), duplicated(&copying, &FileOps::done);
        copying.duplicate(dir.filePath("a.txt"));
        formatting.format(sanDisk().identity, "Photos");
        QCOMPARE(refused.count(), 1);
        QVERIFY(fake->calls.isEmpty());
        QVERIFY(duplicated.wait(3000));

        std::atomic<bool> unmounting = false, release = false;
        fake->during = [&](const QString &method) {
            if (method != "unmount")
                return;
            unmounting = true;
            while (!release)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };
        QSignalSpy formatted(&formatting, &FileOps::notice), stopped(&copying, &FileOps::failed);
        formatting.format(sanDisk().identity, "Photos");
        QTRY_VERIFY(unmounting);
        copying.duplicate(dir.filePath("a.txt"));
        QCOMPARE(stopped.count(), 1);
        QVERIFY(copying.busy().isEmpty());
        release = true;
        QTRY_COMPARE(formatted.count(), 1);
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files), QStringList({"a (copy).txt", "a.txt"}));
    }

    void mounterOutlivedByGiosReply()
    {
        // A local folder can't be mounted, so GIO answers with an error on
        // a later turn of the main loop, as it does for a slow tailnet
        // machine. By then the first Mounter's window has closed.
        QTemporaryDir dir;
        const QString uri = QUrl::fromLocalFile(dir.path()).toString();
        auto *closed = new Mounter;
        closed->mount(uri, false);
        delete closed;
        Mounter open;
        QSignalSpy failed(&open, &Mounter::failed);
        open.mount(uri, false);
        QVERIFY(failed.wait(2000));
        QVERIFY(!open.busy());
    }

    void mounterSendsTheDomainAsGiven()
    {
        // GVfs asks again on the same operation after a failed login; a
        // domain cleared in between is sent empty, not as it was before.
        QTemporaryDir dir;
        Mounter mounter;
        mounter.mount(QUrl::fromLocalFile(dir.path()).toString(), false);
        GMountOperation *operation = mounter.m_operation;
        QVERIFY(operation);
        g_object_ref(operation);
        const auto release = qScopeGuard([&] { g_object_unref(operation); });
        const auto ask = [&] {
            g_signal_emit_by_name(operation, "ask-password", "Sign in", "me", "WORK",
                                  GAskPasswordFlags(G_ASK_PASSWORD_NEED_PASSWORD | G_ASK_PASSWORD_NEED_DOMAIN));
        };
        ask();
        QVERIFY(mounter.asking());
        QCOMPARE(mounter.domain(), QString("WORK"));
        mounter.providePassword("me", "wrong", "WORK");
        QCOMPARE(QString::fromUtf8(g_mount_operation_get_domain(operation)), QString("WORK"));
        ask();
        mounter.providePassword("me", "right", "");
        QVERIFY(QString::fromUtf8(g_mount_operation_get_domain(operation)).isEmpty());
    }

    void placesListEveryFolderInHome()
    {
        QTemporaryDir home;
        for (const char *dir : {"Work", "Documents", "omarchy", ".config", "project10", "project9"})
            QDir(home.path()).mkpath(dir);
        write(home.filePath("notes.txt"), "not a folder");
        auto names = [](const Places &p) {
            QStringList list;
            for (const auto &v : p.places()) list << v.toMap().value("name").toString();
            return list;
        };
        QCOMPARE(names(Places(home.path())),
                 QStringList({"Documents", "Omarchy", "Project9", "Project10", "Work"}));

        // The XDG folders have glyphs of their own; Dropbox's mark comes
        // from its plugin.
        QDir(home.path()).mkpath("Dropbox");
        const Places withDropbox(home.path());
        QCOMPARE(names(withDropbox).at(1), QString("Dropbox"));
        QCOMPARE(withDropbox.places().at(1).toMap().value("icon").toString(), QString("folder"));
        QCOMPARE(withDropbox.places().at(0).toMap().value("icon").toString(), QString("documents"));
        // Omarchy's folder shows Omarchy's mark, from the app's resources.
        QCOMPARE(withDropbox.places().at(2).toMap().value("name").toString(), QString("Omarchy"));
        QCOMPARE(withDropbox.places().at(2).toMap().value("icon").toString(), QString(":/omarchy.svg"));
        QVERIFY(QFile::exists(":/omarchy.svg"));
    }

    void placesKeepExactNamesWhenCaseCollides()
    {
        QTemporaryDir home;
        for (const char *dir : {"Work", "work", "go", "omarchy"})
            QDir(home.path()).mkpath(dir);
        auto names = [](const Places &p) {
            QStringList list;
            for (const auto &v : p.places()) list << v.toMap().value("name").toString();
            return list;
        };
        auto paths = [](const Places &p) {
            QStringList list;
            for (const auto &v : p.places()) list << v.toMap().value("path").toString();
            return list;
        };

        // Unique lowercase folders still capitalize, while colliding
        // case-distinct folders keep their exact original names.
        Places places(home.path());
        QCOMPARE(names(places), QStringList({"Go", "Omarchy", "Work", "work"}));
        QCOMPARE(paths(places), QStringList({home.filePath("go"), home.filePath("omarchy"),
                                             home.filePath("Work"), home.filePath("work")}));

        // Hiding one of a colliding pair clears the collision for the
        // remaining visible folder.
        places.hideFromHome(home.filePath("Work"));
        QCOMPARE(names(places), QStringList({"Go", "Omarchy", "Work"}));
        QCOMPARE(paths(places), QStringList({home.filePath("go"), home.filePath("omarchy"),
                                             home.filePath("work")}));

        // Showing it again restores the exact names for both.
        places.showInHome(home.filePath("Work"));
        QCOMPARE(names(places), QStringList({"Go", "Omarchy", "Work", "work"}));
    }

    void placesTellOnlyWhatChanged()
    {
        // The poll finds the same folders most times: the sidebar isn't
        // told, so it doesn't make its rows again.
        QTemporaryDir home;
        QDir(home.path()).mkpath("Work");
        Places places(home.path());
        // Checked before the event loop runs again: the drives, read in
        // the background, are told when they change, and their free space
        // may have.
        QSignalSpy changed(&places, &Places::changed);
        places.refresh();
        QCOMPARE(changed.count(), 0);
        QDir(home.path()).mkpath("Music");
        places.refresh();
        QCOMPARE(changed.count(), 1);
    }

    void placesPinFoldersAsGtkBookmarks()
    {
        QTemporaryDir home;
        for (const char *dir : {"Work/folio", "Downloads", "Work/hype"})
            QDir(home.path()).mkpath(dir);
        const QString bookmarks = home.filePath(".config/gtk-3.0/bookmarks");
        QDir().mkpath(QFileInfo(bookmarks).absolutePath());
        // Omarchy's seeded home folders and a remote bookmark are kept in
        // the file but not shown as pins.
        write(bookmarks, QUrl::fromLocalFile(home.filePath("Downloads")).toEncoded() + " Downloads\n"
                         "sftp://studio/srv Studio\n"
                         + QUrl::fromLocalFile(home.filePath("Work/hype")).toEncoded() + " Slides\n");

        Places places(home.path());
        QCOMPARE(places.pinned().size(), 1);
        QCOMPARE(places.pinned().at(0).toMap().value("name").toString(), QString("Slides"));

        QCOMPARE(places.pin(home.filePath("Work/folio")), QString());
        QVERIFY(places.isPinned(home.filePath("Work/folio")));
        QCOMPARE(places.pinned().size(), 2);
        QVERIFY(!places.pin(home.filePath("Downloads")).isEmpty()); // already under Home
        // Hidden folders in home aren't listed under Home, so they can be
        // pinned.
        QCOMPARE(places.pin(home.filePath(".config")), QString());
        QVERIFY(places.isPinned(home.filePath(".config")));
        places.unpin(home.filePath(".config"));
        QVERIFY(!places.isPinned(home.filePath(".config")));

        places.unpin(home.filePath("Work/hype"));
        QFile file(bookmarks);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray saved = file.readAll();
        QVERIFY(saved.contains("sftp://studio/srv Studio"));
        QVERIFY(saved.contains("Downloads"));
        QVERIFY(saved.contains("Work/folio"));
        QVERIFY(!saved.contains("Work/hype"));
        QCOMPARE(places.pinned().size(), 1);
    }

    void placesReorderPinsInGtkBookmarks()
    {
        QTemporaryDir home;
        for (const char *dir : {"Work/folio notes", "Work/hype", "Work/files", "Downloads"})
            QVERIFY(QDir(home.path()).mkpath(dir));
        const QString first = home.filePath("Work/folio notes");
        const QString second = home.filePath("Work/hype");
        const QString third = home.filePath("Work/files");
        const QString bookmarks = home.filePath(".config/gtk-3.0/bookmarks");
        QVERIFY(QDir().mkpath(QFileInfo(bookmarks).absolutePath()));
        const QByteArray firstLine = QUrl::fromLocalFile(first).toEncoded() + " Folio Notes  \n";
        const QByteArray duplicate = QUrl::fromLocalFile(first + "/").toEncoded() + " Duplicate label\n";
        const QByteArray secondLine = QUrl::fromLocalFile(second).toEncoded() + " Slides\n";
        const QByteArray thirdLine = QUrl::fromLocalFile(third).toEncoded() + '\n';
        const QByteArray downloads = QUrl::fromLocalFile(home.filePath("Downloads")).toEncoded() + " Downloads\n";
        const QByteArray missing = QUrl::fromLocalFile(home.filePath("Work/missing")).toEncoded() + '\n';
        const QByteArray remote = "sftp://studio/srv Studio\n";
        write(bookmarks, firstLine + duplicate + downloads + secondLine + remote);
        Places places(home.path());
        QCOMPARE(places.pinned().size(), 2);

        // A GTK app adds entries between sidebar refreshes. Moving a pin keeps
        // untouched bookmarks in place and duplicate lines contiguous.
        write(bookmarks, firstLine + duplicate + downloads + secondLine + remote + thirdLine + missing);
        QVERIFY(places.movePin(first, third));
        QFile file(bookmarks);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), downloads + secondLine + remote + thirdLine + firstLine + duplicate + missing);
        file.close();

        const Places reloaded(home.path());
        QStringList paths, names;
        for (const QVariant &pin : reloaded.pinned()) {
            paths << pin.toMap().value("path").toString();
            names << pin.toMap().value("name").toString();
        }
        QCOMPARE(paths, QStringList({second, third, first}));
        QCOMPARE(names, QStringList({"Slides", "files", "Folio Notes"}));
        QVERIFY(!places.movePin(first, first));
        QVERIFY(!places.movePin(first, home.filePath("Downloads")));

        // Root can still write after directory write permission is removed.
        if (::geteuid() != 0) {
            const QString folder = QFileInfo(bookmarks).absolutePath();
            const auto permissions = QFile::permissions(folder);
            QVERIFY(QFile::setPermissions(folder, QFile::ReadOwner | QFile::ExeOwner));
            const auto restore = qScopeGuard([&] { QFile::setPermissions(folder, permissions); });
            QSignalSpy failed(&places, &Places::failed);
            QVERIFY(!places.movePin(first, second));
            QCOMPARE(failed.count(), 1);
            QCOMPARE(places.pinned(), reloaded.pinned());
        }

        // Moving back up places the moved pin's lines before the destination.
        QVERIFY(places.movePin(first, second));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), downloads + firstLine + duplicate + secondLine + remote + thirdLine + missing);
        file.close();
    }

    void placesUnpinReportsSaveFailure()
    {
        if (::geteuid() == 0)
            QSKIP("root ignores directory write permissions");

        QTemporaryDir home;
        QDir(home.path()).mkpath("Work/folio");
        Places places(home.path());
        QCOMPARE(places.pin(home.filePath("Work/folio")), QString());
        QVERIFY(places.isPinned(home.filePath("Work/folio")));

        const QString gtkDir = home.filePath(".config/gtk-3.0");
        QVERIFY(QFile::setPermissions(gtkDir, QFile::ReadOwner | QFile::ExeOwner));
        const auto restore = qScopeGuard([gtkDir] {
            QFile::setPermissions(gtkDir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        });

        QSignalSpy failed(&places, &Places::failed);
        QSignalSpy changed(&places, &Places::changed);
        places.unpin(home.filePath("Work/folio"));
        QCOMPARE(failed.count(), 1);
        QVERIFY(failed.last().first().toString().startsWith("Couldn't save the pin"));
        QCOMPARE(changed.count(), 0);
        QVERIFY(places.isPinned(home.filePath("Work/folio")));
        QCOMPARE(places.pinned().size(), 1);
    }

    void placesRenameUpdatesPinnedDescendants()
    {
        QTemporaryDir home;
        for (const char *dir : {"Work/direct", "Work/sub/deep", "Work/sub/my space", "Work2/other"})
            QDir(home.path()).mkpath(dir);

        const QString bookmarks = home.filePath(".config/gtk-3.0/bookmarks");
        QDir().mkpath(QFileInfo(bookmarks).absolutePath());
        write(bookmarks,
              QUrl::fromLocalFile(home.filePath("Work/direct")).toEncoded() + " Direct  \n"
              + QUrl::fromLocalFile(home.filePath("Work/sub/deep")).toEncoded() + " Deep\n"
              + QUrl::fromLocalFile(home.filePath("Work/sub/my space")).toEncoded() + "\n"
              + QUrl::fromLocalFile(home.filePath("Work2/other")).toEncoded() + " Sibling\n"
              + QUrl::fromLocalFile(home.filePath("OldFolder/child")).toEncoded() + " Stale\n"
              + "sftp://studio/Work/remote Remote\n");

        Places places(home.path());
        QCOMPARE(places.pinned().size(), 4);

        QVERIFY(QDir(home.path()).rename("Work", "Projects"));
        places.renamed(home.filePath("Work"), home.filePath("Projects"));

        // Renaming a regular file that reuses a removed folder's name must not
        // rewrite saved bookmarks under that old folder path.
        write(home.filePath("OldFolder"), "regular file");
        QVERIFY(QFile::rename(home.filePath("OldFolder"), home.filePath("RenamedFile")));
        places.renamed(home.filePath("OldFolder"), home.filePath("RenamedFile"));

        QVERIFY(places.isPinned(home.filePath("Projects/direct")));
        QVERIFY(places.isPinned(home.filePath("Projects/sub/deep")));
        QVERIFY(places.isPinned(home.filePath("Projects/sub/my space")));
        QVERIFY(!places.isPinned(home.filePath("Work/direct")));
        QVERIFY(!places.isPinned(home.filePath("Work/sub/deep")));
        QVERIFY(places.isPinned(home.filePath("Work2/other")));

        QHash<QString, QString> namesByPath;
        for (const QVariant &v : places.pinned()) {
            const QVariantMap map = v.toMap();
            namesByPath.insert(map.value("path").toString(), map.value("name").toString());
        }
        QCOMPARE(namesByPath.value(home.filePath("Projects/direct")), QString("Direct"));
        QCOMPARE(namesByPath.value(home.filePath("Projects/sub/deep")), QString("Deep"));
        QCOMPARE(namesByPath.value(home.filePath("Projects/sub/my space")), QString("my space"));
        QCOMPARE(namesByPath.value(home.filePath("Work2/other")), QString("Sibling"));

        QFile file(bookmarks);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray saved = file.readAll();
        QVERIFY(saved.contains(QUrl::fromLocalFile(home.filePath("Projects/direct")).toEncoded() + " Direct  \n"));
        QVERIFY(saved.contains("sftp://studio/Work/remote Remote"));
        QVERIFY(saved.contains("Work2/other"));
        QVERIFY(saved.contains("OldFolder/child"));
        QVERIFY(!saved.contains("RenamedFile/child"));
        QVERIFY(!saved.contains("Work/direct"));
        QVERIFY(!saved.contains("Work/sub"));
    }

    // Hide in a Home folder's sidebar menu takes it out of Home; Show in
    // Home puts it back. A hidden one can be pinned, and a rename takes its
    // hiding (or its pin) along.
    void placesHideFoldersFromHome()
    {
        QTemporaryDir home;
        for (const char *dir : {"Work", "go", "Dropbox", "Elsewhere/deep"})
            QDir(home.path()).mkpath(dir);
        auto names = [](const Places &p) {
            QStringList list;
            for (const auto &v : p.places()) list << v.toMap().value("name").toString();
            return list;
        };
        Places places(home.path());
        QCOMPARE(names(places), QStringList({"Dropbox", "Elsewhere", "Go", "Work"}));

        places.hideFromHome(home.filePath("go"));
        QCOMPARE(names(places), QStringList({"Dropbox", "Elsewhere", "Work"}));
        QVERIFY(places.hiddenFromHome(home.filePath("go")));
        QVERIFY(!places.hiddenFromHome(home.filePath("Work")));
        // Only home's own folders are hidden from Home.
        places.hideFromHome(home.filePath("Elsewhere/deep"));
        QVERIFY(!places.hiddenFromHome(home.filePath("Elsewhere/deep")));
        // Kept between launches.
        QCOMPARE(names(Places(home.path())), QStringList({"Dropbox", "Elsewhere", "Work"}));

        // No longer under Home, it can be pinned.
        QCOMPARE(places.pin(home.filePath("go")), QString());
        QCOMPARE(places.pinned().size(), 1);

        // Renamed, it stays hidden and pinned under its new name.
        QVERIFY(QDir(home.path()).rename("go", "golang"));
        places.renamed(home.filePath("go"), home.filePath("golang"));
        QVERIFY(places.hiddenFromHome(home.filePath("golang")));
        QVERIFY(!places.hiddenFromHome(home.filePath("go")));
        QVERIFY(places.isPinned(home.filePath("golang")));
        QCOMPARE(names(places), QStringList({"Dropbox", "Elsewhere", "Work"}));

        // Shown in Home again, it's there rather than among the pins.
        places.showInHome(home.filePath("golang"));
        QCOMPARE(names(places), QStringList({"Dropbox", "Elsewhere", "Golang", "Work"}));
        QVERIFY(!places.hiddenFromHome(home.filePath("golang")));
        QCOMPARE(places.pinned().size(), 0);


        // A name is kept whole, whatever it has in it: hiding one with a
        // newline hides it, not folders named after its halves.
        QVERIFY(QDir(home.path()).mkdir("Two\nLines"));
        QVERIFY(QDir(home.path()).mkdir("Two"));
        Places lines(home.path());
        lines.hideFromHome(home.filePath("Two\nLines"));
        QVERIFY(lines.hiddenFromHome(home.filePath("Two\nLines")));
        QVERIFY(!lines.hiddenFromHome(home.filePath("Two")));
        QVERIFY(names(Places(home.path())).contains("Two"));
        QVERIFY(!names(Places(home.path())).contains("Two\nLines"));
        lines.showInHome(home.filePath("Two\nLines"));
        // A save that fails says so, and changes nothing.
        const QString settings = home.filePath(".config/folio");
        QVERIFY(QFile::setPermissions(settings, QFile::ReadOwner | QFile::ExeOwner));
        QSignalSpy failed(&places, &Places::failed);
        places.hideFromHome(home.filePath("Work"));
        QCOMPARE(failed.count(), 1);
        QVERIFY(failed.last().first().toString().startsWith("Couldn't save the hidden folders"));
        QVERIFY(names(places).contains("Work"));
        QVERIFY(QFile::setPermissions(settings, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }

    void typedViewsGoToTheirView()
    {
        // The path bar shows a view as its own name, so Return on it, or
        // the name typed, goes there rather than to a folder it isn't.
        QTemporaryDir home;
        Backend backend(home.path());
        backend.navigate(FolderModel::recentPath());
        QVERIFY(backend.goTyped(backend.typedPath()));
        QCOMPARE(backend.path(), FolderModel::recentPath());
        QVERIFY(backend.message().isEmpty());
        backend.navigate(home.path());
        QVERIFY(backend.goTyped(" recent: "));
        QCOMPARE(backend.path(), FolderModel::recentPath());
    }

    void mountsGoByTheirServersName()
    {
        // A plugin's item gives its mount its own name (see
        // pluginsFillTheirSectionMarksAndView); others go by their server.
        QCOMPARE(Backend::mountLabel("sftp:host=studio.example.ts.net,user=me"), QString("studio.example.ts.net"));
        QCOMPARE(Backend::mountLabel("sftp:host=files.example.com"), QString("files.example.com"));
        QCOMPARE(Backend::mountLabel("smb-share:server=nas,share=media"), QString("nas"));
        QCOMPARE(Backend::mountLabel("nfs:host=nas,prefix=%2Fsrv%2Fexport"), QString("nas"));
        QCOMPARE(Backend::mountLabel("ftp:host=ftp.example.com"), QString("ftp.example.com"));
        QCOMPARE(Backend::mountLabel("dav:host=cloud.example.com,ssl=true,prefix=%2Fremote.php"), QString("cloud.example.com"));
    }

    void typedServerAddressesAreMounted()
    {
        // What's typed is what's mounted, cleaned up for GIO: GVfs knows
        // where on the mount the path is, which for WebDAV can be part of
        // the mount itself.
        QCOMPARE(Backend::serverAddress("sftp://nas"), QString("sftp://nas/"));
        QCOMPARE(Backend::serverAddress("  SFTP://me@nas:2222/srv/My Files "), QString("sftp://me@nas:2222/srv/My%20Files"));
        QCOMPARE(Backend::serverAddress("ssh://me@nas:2222/srv"), QString("sftp://me@nas:2222/srv"));
        QCOMPARE(Backend::serverAddress("smb://nas/media/Films"), QString("smb://nas/media/Films"));
        QCOMPARE(Backend::serverAddress("smb://nas"), QString("smb://nas/"));
        QCOMPARE(Backend::serverAddress("cifs://nas/media"), QString("smb://nas/media"));
        QCOMPARE(Backend::serverAddress("\\\\nas"), QString("smb://nas/"));
        QCOMPARE(Backend::serverAddress("\\\\nas\\media\\Films"), QString("smb://nas/media/Films"));
        QCOMPARE(Backend::serverAddress("\\\\nas\\media\\Project#1"), QString("smb://nas/media/Project%231"));
        QCOMPARE(Backend::serverAddress("nfs://nas/srv/export"), QString("nfs://nas/srv/export"));
        QCOMPARE(Backend::serverAddress("ftp://ftp.example.com/pub/"), QString("ftp://ftp.example.com/pub/"));
        QCOMPARE(Backend::serverAddress("ftps://ftp.example.com/pub/"), QString("ftps://ftp.example.com/pub/"));
        QCOMPARE(Backend::serverAddress("davs://cloud.example.com/remote.php/dav/files/me"),
                 QString("davs://cloud.example.com/remote.php/dav/files/me"));
        QCOMPARE(Backend::serverAddress("webdavs://cloud.example.com/dav"), QString("davs://cloud.example.com/dav"));
        QCOMPARE(Backend::serverAddress("webdav://10.0.0.5:8080"), QString("dav://10.0.0.5:8080/"));
        QCOMPARE(Backend::serverAddress("dav://10.0.0.5:8080"), QString("dav://10.0.0.5:8080/"));
        // Paths, other schemes and addresses without a server are not.
        for (const char *text : {"~/Work", "/etc", "Work/folio", "file:///etc", "http://example.com", "sftp://", "smb:/nas", "\\\\"}) {
            QString problem;
            QVERIFY2(Backend::serverAddress(text, &problem).isEmpty(), text);
            QVERIFY2(problem.isEmpty(), text);
        }

        // An address that needs an export, or embeds a password, is refused
        // with the reason why, and goTyped shows that reason.
        QTemporaryDir home;
        Backend backend(home.path());
        for (const char *incomplete : {"nfs://nas", "nfs://nas/", "sftp://me:secret@nas/"}) {
            QString problem;
            QVERIFY2(Backend::serverAddress(incomplete, &problem).isEmpty(), incomplete);
            QVERIFY2(!problem.isEmpty(), incomplete);
            QVERIFY(!backend.goTyped(incomplete));
            QCOMPARE(backend.message(), problem);
        }
    }

    void mountsRememberWhereGVfsPutThem()
    {
        // Only SFTP's folder can be worked out ahead; any other address is
        // known once it has been mounted, so its row can light up.
        QVERIFY(Mounter::folderFor("smb://nas/media").isEmpty());
        const QString folder = Mounter::root() + "/smb-share:server=nas,share=media";
        Mounter::known()["smb://nas/media"] = folder;
        QCOMPARE(Mounter::folderFor("smb://nas/media"), folder);
        QCOMPARE(Mounter::destinationFor("smb://nas/media"), folder);
        // A folder inside a share opens there, and its row lights up on
        // the share's.
        Mounter::known()["smb://nas/media/films"] = folder + "/films";
        QCOMPARE(Mounter::destinationFor("smb://nas/media/films"), folder + "/films");
        QCOMPARE(Mounter::folderFor("smb://nas/media/films"), folder);
        Mounter::known().remove("smb://nas/media");
        Mounter::known().remove("smb://nas/media/films");
        QVERIFY(Mounter::destinationFor("smb://nas/media").isEmpty());
        QCOMPARE(Mounter::destinationFor("sftp://studio/srv/www"), Mounter::root() + "/sftp:host=studio/srv/www");
        QCOMPARE(Mounter::destinationFor("sftp://studio/"), Mounter::root() + "/sftp:host=studio");
        // ".." stops at the server's top, never climbing out of the mount to
        // a local folder.
        QCOMPARE(Mounter::destinationFor("sftp://nas/../../../../../tmp"), Mounter::root() + "/sftp:host=nas/tmp");
        QCOMPARE(Mounter::destinationFor("sftp://nas/srv/../.."), Mounter::root() + "/sftp:host=nas");
        QCOMPARE(Mounter::folderFor("sftp://me@studio:2222/"), Mounter::root() + "/sftp:host=studio,port=2222,user=me");
    }

    void mountsAreFoundWhereGvfsPutsThem()
    {
        // GVfs names an SFTP mount by the URL's parts, in key order.
        QCOMPARE(Mounter::folderFor("sftp://studio.example.ts.net/"), Mounter::root() + "/sftp:host=studio.example.ts.net");
        QCOMPARE(Mounter::folderFor("sftp://me@nas:2222/srv"), Mounter::root() + "/sftp:host=nas,port=2222,user=me");
        QCOMPARE(Mounter::folderFor("smb://nas/share"), QString());
    }

    void sidebarReordersPinsWithMouseAndKeyboard()
    {
        QTemporaryDir home;
        Places places(home.path());
        for (const char *dir : {"Work/First", "Work/Second", "Work/Third"}) {
            QVERIFY(QDir(home.path()).mkpath(dir));
            QCOMPARE(places.pin(home.filePath(dir)), QString());
        }
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Backend backend(home.path());
        backend.navigate(home.path());
        QTRY_COMPARE(backend.path(), home.path());
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{
            {"sections", QVariantList{}},
            {"marks", QVariantMap{}},
        });
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});

        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                id: win
                property int sidebarHeight: 480
                width: 650; height: 480; visible: true
                Sidebar { id: sidebar; objectName: "sidebar"; width: 190; height: win.sidebarHeight }
                function rowNamed(name) {
                    const stack = [sidebar]
                    while (stack.length > 0) {
                        const item = stack.pop()
                        if (item.text === name && item.clicked)
                            return item
                        stack.push(...item.children)
                    }
                    return null
                }
                function flickable() {
                    return Array.from(sidebar.children).find(c => c.contentHeight !== undefined)
                }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/SidebarPinsTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *sidebar = root->findChild<QQuickItem *>("sidebar");
        QVERIFY(sidebar);
        QVariant flickResult;
        QMetaObject::invokeMethod(root.get(), "flickable", Q_RETURN_ARG(QVariant, flickResult));
        auto *flick = flickResult.value<QQuickItem *>();
        QVERIFY(flick);
        auto position = [&](const QString &name) {
            QVariant result;
            QMetaObject::invokeMethod(root.get(), "rowNamed", Q_RETURN_ARG(QVariant, result), Q_ARG(QVariant, name));
            auto *row = result.value<QQuickItem *>();
            return row ? row->mapToScene(QPointF(50, row->height() / 2)).toPoint() : QPoint();
        };
        auto order = [&]() {
            QStringList names;
            for (const QVariant &pin : places.pinned())
                names << pin.toMap().value("name").toString();
            return names;
        };
        auto drag = [&](const QPoint &from, const QPoint &over, const QPoint &release) {
            QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, from);
            QTest::mouseMove(window, (from + over) / 2);
            QTest::mouseMove(window, over);
            QTest::mouseMove(window, release);
            QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, release);
        };

        QTRY_VERIFY(!position("Third").isNull());
        QTRY_VERIFY(position("First").y() < position("Third").y());
        drag(position("First"), position("Third"), position("Third"));
        QTRY_COMPARE(order(), QStringList({"Second", "Third", "First"}));
        QCOMPARE(backend.path(), home.path());

        // Reordering rebuilds the rows. Wait for their new positions.
        QTRY_VERIFY(position("Second").y() < position("First").y());
        drag(position("First"), position("Second"), QPoint(400, position("Second").y()));
        QCoreApplication::processEvents();
        QCOMPARE(order(), QStringList({"Second", "Third", "First"}));
        drag(position("First"), position("Second"), position("Second"));
        QTRY_COMPARE(order(), QStringList({"First", "Second", "Third"}));

        // Vertical pin drags still work when the sidebar is scrollable, and
        // drops inside the sidebar's horizontal margin still hit the pin.
        root->setProperty("sidebarHeight", 220);
        QTRY_VERIFY(flick->property("contentHeight").toReal() > flick->height());
        QTRY_VERIFY(position("First").y() < position("Third").y());
        const QPoint thirdMargin(4, position("Third").y());
        drag(position("First"), thirdMargin, thirdMargin);
        QTRY_COMPARE(order(), QStringList({"Second", "Third", "First"}));
        QCOMPARE(flick->property("contentY").toReal(), 0.0);
        QTRY_VERIFY(position("Second").y() < position("First").y());
        drag(position("First"), position("Second"), position("Second"));
        QTRY_COMPARE(order(), QStringList({"First", "Second", "Third"}));
        root->setProperty("sidebarHeight", 480);

        // The first pin can move down. The keyboard cursor follows it so it
        // can be moved back up using the menu again.
        QVERIFY(QMetaObject::invokeMethod(sidebar, "focusSidebar"));
        const int pinnedAt = sidebar->property("pinnedAt").toInt();
        sidebar->setProperty("cursor", pinnedAt);
        for (const bool down : {true, false}) {
            QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
            QTest::keyClick(window, Qt::Key_Down);
            QTest::keyClick(window, Qt::Key_Down);
            QTest::keyClick(window, Qt::Key_Return);
            QTRY_COMPARE(order(), down ? QStringList({"Second", "First", "Third"})
                                       : QStringList({"First", "Second", "Third"}));
            QCOMPARE(sidebar->property("cursor").toInt(), pinnedAt + (down ? 1 : 0));
        }
        QTRY_VERIFY(position("First").y() < position("Second").y());
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, position("Second"));
        QTRY_COMPARE(backend.path(), home.filePath("Work/Second"));

        // A lone pin isn't draggable.
        places.unpin(home.filePath("Work/Second"));
        places.unpin(home.filePath("Work/Third"));
        QTRY_COMPARE(order(), QStringList({"First"}));
        QTRY_VERIFY(!position("First").isNull());
        const QPoint lone = position("First");
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, lone);
        QTest::mouseMove(window, lone + QPoint(0, 20));
        QTest::mouseMove(window, lone + QPoint(0, 40));
        QCoreApplication::processEvents();
        QVERIFY(!sidebar->property("draggedPin").value<QQuickItem *>());
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, lone + QPoint(0, 40));
    }

    void sidebarMenusSurviveDelegateRebuildAndPositionInLtrAndRtl()
    {
        QTemporaryDir home;
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Backend backend(home.path());
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{
            {"sections", QVariantList{}},
            {"marks", QVariantMap{}},
        });
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});

        QQmlComponent placesComponent(&engine);
        placesComponent.setData(R"(
            import QtQuick
            QtObject {
                property string home: "/tmp/home"
                property var places: []
                property var pinned: []
                property var views: []
                property var devices: []
                signal failed(string message)
                function unpin(path) {}
                function hideFromHome(path) {}
                function pin(path) { return "" }
                function eject(path) {}
                function reset() {
                    places = [{ name: "Documents", path: "/tmp/home/Documents", icon: "folder" }]
                    pinned = [{ name: "Work", path: "/tmp/work", icon: "folder" }]
                    devices = [{ name: "USB Drive", path: "/mnt/usb", icon: "drive", release: "eject", free: 1024 }]
                }
                function rebuild() {
                    places = [
                        { name: "Documents", path: "/tmp/home/Documents", icon: "folder" },
                        { name: "Downloads", path: "/tmp/home/Downloads", icon: "folder" }
                    ]
                    pinned = [
                        { name: "Work", path: "/tmp/work", icon: "folder" },
                        { name: "Notes", path: "/tmp/notes", icon: "folder" }
                    ]
                    devices = [
                        { name: "USB Drive", path: "/mnt/usb", icon: "drive", release: "eject", free: 2048 }
                    ]
                }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/MockPlaces.qml"));
        std::unique_ptr<QObject> mockPlaces(placesComponent.create());
        QVERIFY2(mockPlaces, qPrintable(placesComponent.errorString()));
        engine.rootContext()->setContextProperty("places", mockPlaces.get());

        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import QtQuick.Layouts
            Window {
                id: win
                property bool mirrored: false
                width: 800; height: 600; visible: true
                LayoutMirroring.enabled: mirrored
                LayoutMirroring.childrenInherit: true

                RowLayout {
                    anchors.fill: parent
                    spacing: 0
                    Sidebar {
                        id: sidebar
                        objectName: "sidebar"
                        Layout.preferredWidth: 190
                        Layout.fillHeight: true
                    }
                    Item {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                    }
                }

                function loaderFor(suffix) {
                    return Array.from(sidebar.children).find(c => c.source && String(c.source).endsWith(suffix))
                }
                function rowNamed(label) {
                    const stack = [sidebar]
                    while (stack.length > 0) {
                        const item = stack.pop()
                        if (item.text === label && item.clicked)
                            return item
                        for (let i = 0; i < item.children.length; ++i)
                            stack.push(item.children[i])
                    }
                    return null
                }
                function menuBounds(menu) {
                    const bg = menu.background
                    const topLeft = bg.mapToItem(null, 0, 0)
                    return Qt.rect(topLeft.x, topLeft.y, bg.width, bg.height)
                }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/SidebarMenuTest.qml"));

        for (const bool mirrored : {false, true}) {
            QVERIFY(QMetaObject::invokeMethod(mockPlaces.get(), "reset"));
            std::unique_ptr<QObject> root(component.createWithInitialProperties({{"mirrored", mirrored}}));
            QVERIFY2(root, qPrintable(component.errorString()));
            auto *window = qobject_cast<QQuickWindow *>(root.get());
            QVERIFY(QTest::qWaitForWindowExposed(window));

            auto *sidebar = root->findChild<QQuickItem *>("sidebar");
            QVERIFY(sidebar);
            const qreal sidebarX = sidebar->mapToItem(nullptr, QPointF(0, 0)).x();
            if (mirrored)
                QTRY_VERIFY(sidebarX >= window->width() - sidebar->width() - 1.0);
            else
                QTRY_COMPARE(sidebarX, 0.0);

            auto loaderFor = [&](const QString &suffix) -> QQuickItem * {
                QVariant out;
                QMetaObject::invokeMethod(root.get(), "loaderFor", Q_RETURN_ARG(QVariant, out), Q_ARG(QVariant, suffix));
                return out.value<QQuickItem *>();
            };
            auto rowNamed = [&](const QString &label) -> QQuickItem * {
                QVariant out;
                QMetaObject::invokeMethod(root.get(), "rowNamed", Q_RETURN_ARG(QVariant, out), Q_ARG(QVariant, label));
                return out.value<QQuickItem *>();
            };
            auto menuBounds = [&](QObject *menu) -> QRectF {
                QVariant out;
                QMetaObject::invokeMethod(root.get(), "menuBounds", Q_RETURN_ARG(QVariant, out), Q_ARG(QVariant, QVariant::fromValue(menu)));
                return out.toRectF();
            };
            auto verifyBounds = [&](const char *label, QObject *menu) {
                const QRectF r = menuBounds(menu);
                QVERIFY2(r.width() > 0 && r.height() > 0,
                         qPrintable(QString("%1 (mirrored=%2): empty rect").arg(label).arg(mirrored)));
                QVERIFY2(r.left() >= 0.0 && r.right() <= window->width() && r.top() >= 0.0 && r.bottom() <= window->height(),
                         qPrintable(QString("%1 (mirrored=%2): rect [%3,%4 %5x%6] outside [0,0 %7x%8]")
                                        .arg(label).arg(mirrored)
                                        .arg(r.left()).arg(r.top()).arg(r.width()).arg(r.height())
                                        .arg(window->width()).arg(window->height())));
                if (mirrored)
                    QVERIFY2(r.left() < sidebarX,
                             qPrintable(QString("%1 RTL: expected menu to extend leftward (left=%2, sidebarX=%3)")
                                            .arg(label).arg(r.left()).arg(sidebarX)));
                else
                    QVERIFY2(r.right() > sidebar->width(),
                             qPrintable(QString("%1 LTR: expected menu to extend rightward (right=%2, sidebarW=%3)")
                                            .arg(label).arg(r.right()).arg(sidebar->width())));
            };
            auto rightClickRow = [&](QQuickItem *row) {
                const qreal localX = mirrored ? row->width() - 50.0 : 50.0;
                const QPointF pt = row->mapToItem(nullptr, QPointF(localX, row->height() / 2.0));
                QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, pt.toPoint());
                return pt;
            };

            QQuickItem *placeLoader = loaderFor("PlaceMenu.qml");
            QQuickItem *driveLoader = loaderFor("DriveMenu.qml");
            QPointer<QQuickItem> oldHomeRow = rowNamed("Documents");
            QPointer<QQuickItem> oldPinRow = rowNamed("Work");
            QPointer<QQuickItem> oldDriveRow = rowNamed("USB Drive");
            QVERIFY(placeLoader && driveLoader && oldHomeRow && oldPinRow && oldDriveRow);
            QTRY_VERIFY(oldHomeRow->y() > 0 && oldDriveRow->y() > oldHomeRow->y());

            // 1. Open PlaceMenu (Home & Pinned) and DriveMenu via keyboard (Alt+Return);
            //    verify neither reparents onto the Repeater delegate and both stay in bounds.
            QVERIFY(QMetaObject::invokeMethod(sidebar, "focusSidebar"));
            sidebar->setProperty("cursor", 0);
            QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
            QTRY_VERIFY(placeLoader->property("active").toBool());
            QPointer<QObject> placeMenu = placeLoader->property("item").value<QObject *>();
            QVERIFY(placeMenu);
            QTRY_VERIFY(placeMenu->property("visible").toBool());
            QCOMPARE(placeMenu->property("parent").value<QQuickItem *>(), placeLoader);
            QVERIFY(placeMenu->property("parent").value<QQuickItem *>() != oldHomeRow.data());
            verifyBounds("PlaceMenu keyboard (home)", placeMenu);
            QVERIFY(QMetaObject::invokeMethod(placeMenu, "close"));
            QTRY_VERIFY(!placeMenu->property("visible").toBool());

            sidebar->setProperty("cursor", sidebar->property("pinnedAt").toInt());
            QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
            QTRY_VERIFY(placeMenu->property("visible").toBool());
            QCOMPARE(placeMenu->property("parent").value<QQuickItem *>(), placeLoader);
            QVERIFY(placeMenu->property("parent").value<QQuickItem *>() != oldPinRow.data());
            verifyBounds("PlaceMenu keyboard (pinned)", placeMenu);
            QVERIFY(QMetaObject::invokeMethod(placeMenu, "close"));
            QTRY_VERIFY(!placeMenu->property("visible").toBool());

            sidebar->setProperty("cursor", sidebar->property("devicesAt").toInt());
            QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
            QTRY_VERIFY(driveLoader->property("active").toBool());
            QPointer<QObject> driveMenu = driveLoader->property("item").value<QObject *>();
            QVERIFY(driveMenu);
            QTRY_VERIFY(driveMenu->property("visible").toBool());
            QCOMPARE(driveMenu->property("parent").value<QQuickItem *>(), driveLoader);
            QVERIFY(driveMenu->property("parent").value<QQuickItem *>() != oldDriveRow.data());
            verifyBounds("DriveMenu keyboard", driveMenu);
            QVERIFY(QMetaObject::invokeMethod(driveMenu, "close"));
            QTRY_VERIFY(!driveMenu->property("visible").toBool());

            // 2. Rebuild all three Repeaters (as Places::refresh() does) and verify old
            //    delegates are destroyed while both menus survive with Loader parents intact.
            QVERIFY(QMetaObject::invokeMethod(mockPlaces.get(), "rebuild"));
            QTRY_VERIFY(oldHomeRow.isNull());
            QTRY_VERIFY(oldPinRow.isNull());
            QTRY_VERIFY(oldDriveRow.isNull());
            QVERIFY(!placeMenu.isNull() && !driveMenu.isNull());
            QCOMPARE(placeLoader->property("item").value<QObject *>(), placeMenu.data());
            QCOMPARE(driveLoader->property("item").value<QObject *>(), driveMenu.data());
            QCOMPARE(placeMenu->property("parent").value<QQuickItem *>(), placeLoader);
            QCOMPARE(driveMenu->property("parent").value<QQuickItem *>(), driveLoader);

            // 3. Re-open both menus on the rebuilt rows via keyboard and right-click.
            sidebar->setProperty("cursor", 0);
            QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
            QTRY_VERIFY(placeMenu->property("visible").toBool());
            QCOMPARE(placeMenu->property("parent").value<QQuickItem *>(), placeLoader);
            verifyBounds("PlaceMenu keyboard after rebuild", placeMenu);
            QVERIFY(QMetaObject::invokeMethod(placeMenu, "close"));
            QTRY_VERIFY(!placeMenu->property("visible").toBool());

            sidebar->setProperty("cursor", sidebar->property("devicesAt").toInt());
            QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
            QTRY_VERIFY(driveMenu->property("visible").toBool());
            QCOMPARE(driveMenu->property("parent").value<QQuickItem *>(), driveLoader);
            verifyBounds("DriveMenu keyboard after rebuild", driveMenu);
            QVERIFY(QMetaObject::invokeMethod(driveMenu, "close"));
            QTRY_VERIFY(!driveMenu->property("visible").toBool());

            QQuickItem *rebuiltHomeRow = rowNamed("Documents");
            QQuickItem *rebuiltDriveRow = rowNamed("USB Drive");
            QVERIFY(rebuiltHomeRow && rebuiltDriveRow);
            QTRY_VERIFY(rebuiltHomeRow->y() > 0 && rebuiltDriveRow->y() > rebuiltHomeRow->y());

            const QPointF placeClick = rightClickRow(rebuiltHomeRow);
            QTRY_VERIFY(placeMenu->property("visible").toBool());
            QCOMPARE(placeMenu->property("parent").value<QQuickItem *>(), placeLoader);
            verifyBounds("PlaceMenu right-click after rebuild", placeMenu);
            const QRectF placeRect = menuBounds(placeMenu);
            QVERIFY2(std::abs((mirrored ? placeRect.right() : placeRect.left()) - placeClick.x()) <= 2.0,
                     qPrintable(QString("PlaceMenu mirrored=%1 edge=%2 clickX=%3")
                                    .arg(mirrored).arg(mirrored ? placeRect.right() : placeRect.left()).arg(placeClick.x())));
            QVERIFY(QMetaObject::invokeMethod(placeMenu, "close"));
            QTRY_VERIFY(!placeMenu->property("visible").toBool());

            const QPointF driveClick = rightClickRow(rebuiltDriveRow);
            QTRY_VERIFY(driveMenu->property("visible").toBool());
            QCOMPARE(driveMenu->property("parent").value<QQuickItem *>(), driveLoader);
            verifyBounds("DriveMenu right-click after rebuild", driveMenu);
            const QRectF driveRect = menuBounds(driveMenu);
            QVERIFY2(std::abs((mirrored ? driveRect.right() : driveRect.left()) - driveClick.x()) <= 2.0,
                     qPrintable(QString("DriveMenu mirrored=%1 edge=%2 clickX=%3")
                                    .arg(mirrored).arg(mirrored ? driveRect.right() : driveRect.left()).arg(driveClick.x())));
            QVERIFY(QMetaObject::invokeMethod(driveMenu, "close"));
            QTRY_VERIFY(!driveMenu->property("visible").toBool());
        }
    }

    void placesListOnlyPhysicalDrives()
    {
        const QList<Places::Mount> mounts{
            {"/", "/dev/mapper/root", "btrfs", ""},
            {"/home", "/dev/mapper/root", "btrfs", ""},
            {"/.snapshots", "/dev/mapper/root", "btrfs", ""},
            {"/boot", "/dev/nvme0n1p1", "vfat", "EFI"},
            {"/tmp", "tmpfs", "tmpfs", ""},
            {"/var/lib/snapd/snap/core", "/dev/loop3", "squashfs", ""},
            {"/mnt/swap", "/dev/zram0", "ext4", ""},
            {"/mnt/overlay", "/dev/sdc1", "overlay", ""},
            {"/mnt/archive", "/dev/sda1", "ext4", ""},
            {"/run/media/me/Photos", "/dev/sdb1", "exfat", "Photos"},
            {"/run/media/me/Photos/again", "/dev/sdb1", "exfat", "Photos"},
            {"/run/user/1000/gvfs", "gvfsd-fuse", "fuse.gvfsd-fuse", ""},
        };
        const auto drives = Places::physicalDrives(mounts, "/dev/mapper/root");
        QCOMPARE(drives.size(), 2);
        QCOMPARE(drives.at(0).toMap().value("name").toString(), QString("archive"));
        QCOMPARE(drives.at(1).toMap().value("name").toString(), QString("Photos"));
        QCOMPARE(drives.at(1).toMap().value("path").toString(), QString("/run/media/me/Photos"));
    }

    void drivesSayHowTheyreLetGoOf()
    {
        // A stick or card is ejected, so it's safe to pull out; a disk that
        // can only be unmounted is unmounted; one GIO can't let go of (only
        // fstab knows it) has no button at all.
        Places::Mount stick{"/run/media/me/Photos", "/dev/sdb1", "exfat", "Photos"};
        stick.canEject = stick.canUnmount = true;
        stick.free = 120'000'000'000;
        Places::Mount disk{"/run/media/me/Backup", "/dev/sdc1", "ext4", "Backup"};
        disk.canUnmount = true;
        const Places::Mount fixed{"/mnt/archive", "/dev/sda1", "ext4", ""};
        const auto drives = Places::physicalDrives({stick, disk, fixed}, "/dev/nvme0n1p2");
        QCOMPARE(drives.size(), 3);
        QCOMPARE(drives.at(0).toMap().value("release").toString(), QString("eject"));
        QCOMPARE(drives.at(1).toMap().value("release").toString(), QString("unmount"));
        QCOMPARE(drives.at(2).toMap().value("release").toString(), QString());
        QCOMPARE(drives.at(0).toMap().value("free").toLongLong(), 120'000'000'000);
        QCOMPARE(drives.at(2).toMap().value("free").toLongLong(), -1);
    }

    void disksParseWholeDisksFromUdisks()
    {
        // As this machine's udisks lists them: the system disk, encrypted,
        // with the system unlocked on its second partition, and an
        // installer stick; loop devices and zram aren't disks.
        const QString at = "/org/freedesktop/UDisks2/block_devices/";
        const QString nvme = "/org/freedesktop/UDisks2/drives/SAMSUNG_MZALC4T0HBL1";
        const QString usb = "/org/freedesktop/UDisks2/drives/USB_SanDisk_3_2e2_Gen";
        Disks::Objects objects;
        objects[at + "nvme0n1"] = {{"Block", {{"Device", "/dev/nvme0n1"}, {"Drive", nvme}, {"Size", 4'096'805'658'624LL}, {"HintSystem", true}, {"CryptoBackingDevice", "/"}}},
                                   {"PartitionTable", {{"Type", "gpt"}}}};
        objects[at + "nvme0n1p1"] = {{"Block", {{"Device", "/dev/nvme0n1p1"}, {"Drive", nvme}, {"Size", 2'147'483'648LL}, {"IdUsage", "filesystem"}, {"CryptoBackingDevice", "/"}}},
                                     {"Partition", {{"Table", at + "nvme0n1"}}},
                                     {"Filesystem", {{"MountPoints", QStringList{"/boot"}}}}};
        objects[at + "nvme0n1p2"] = {{"Block", {{"Device", "/dev/nvme0n1p2"}, {"Drive", nvme}, {"Size", 4'094'655'725'568LL}, {"IdUsage", "crypto"}, {"CryptoBackingDevice", "/"}}},
                                     {"Partition", {{"Table", at + "nvme0n1"}}},
                                     {"Encrypted", {}}};
        objects[at + "dm_2d0"] = {{"Block", {{"Device", "/dev/dm-0"}, {"Drive", "/"}, {"Size", 4'094'638'948'352LL}, {"IdUsage", "filesystem"}, {"IdLabel", "omarchy-root"}, {"CryptoBackingDevice", at + "nvme0n1p2"}}},
                                  {"Filesystem", {{"MountPoints", QStringList{"/", "/home", "/var/log"}}}}};
        objects[at + "loop0"] = {{"Block", {{"Device", "/dev/loop0"}, {"Drive", "/"}, {"Size", 0}}}, {"Loop", {}}};
        objects[at + "zram0"] = {{"Block", {{"Device", "/dev/zram0"}, {"Drive", "/"}, {"Size", 130'916'810'752LL}}}, {"Swapspace", {}}};
        objects[at + "sda"] = {{"Block", {{"Device", "/dev/sda"}, {"Drive", usb}, {"Size", 250'148'290'560LL}, {"IdUsage", "filesystem"}, {"IdLabel", "OMARCHY_202611"}, {"CryptoBackingDevice", "/"}}},
                               {"PartitionTable", {{"Type", "gpt"}}}};
        objects[at + "sda1"] = {{"Block", {{"Device", "/dev/sda1"}, {"Drive", usb}, {"Size", 6'701'465'600LL}, {"IdUsage", "filesystem"}, {"IdLabel", "OMARCHY_202611"}, {"CryptoBackingDevice", "/"}}},
                                {"Partition", {{"Table", at + "sda"}}},
                                {"Filesystem", {{"MountPoints", QStringList{"/run/media/me/OMARCHY_202611"}}}}};
        objects[at + "sda2"] = {{"Block", {{"Device", "/dev/sda2"}, {"Drive", usb}, {"Size", 16'777'216LL}, {"IdUsage", "filesystem"}, {"IdLabel", "ARCHISO_EFI"}, {"CryptoBackingDevice", "/"}}},
                                {"Partition", {{"Table", at + "sda"}}},
                                {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[nvme] = {{"Drive", {{"Model", "SAMSUNG MZALC4T0HBL1-00B07"}, {"Removable", false}, {"ConnectionBus", ""}}}};
        objects[usb] = {{"Drive", {{"Vendor", "USB"}, {"Model", "SanDisk 3.2 Gen"}, {"Removable", true}, {"ConnectionBus", "usb"}, {"CanPowerOff", true}, {"Ejectable", true}, {"MediaCompatibility", QStringList()}}}};

        const QList<Disk> disks = Disks::parse(objects);
        QCOMPARE(disks.size(), 2);
        const Disk &system = disks.at(0);
        QCOMPARE(system.device, QString("/dev/nvme0n1"));
        QCOMPARE(system.block, at + "nvme0n1");
        QCOMPARE(system.drive, nvme);
        QVERIFY(system.hintSystem);
        QVERIFY(system.mounts.contains("/"));
        QVERIFY(system.mounts.contains("/boot"));
        QVERIFY(Disks::holdsSystem(system));
        QCOMPARE(system.unlocked, QStringList{at + "nvme0n1p2"});
        QCOMPARE(system.partitions, (QStringList{at + "nvme0n1p1", at + "nvme0n1p2"}));
        const Disk &stick = disks.at(1);
        QCOMPARE(stick.device, QString("/dev/sda"));
        QCOMPARE(stick.label, QString("OMARCHY_202611"));
        QCOMPARE(stick.mounts, QStringList{"/run/media/me/OMARCHY_202611"});
        QCOMPARE(stick.filesystems, QStringList{at + "sda1"});
        QCOMPARE(stick.size, 250'148'290'560LL);
        QCOMPARE(stick.bus, QString("usb"));
        QVERIFY(stick.removable && stick.canPowerOff && stick.ejectable && !stick.optical && !stick.readOnly);
        QVERIFY(!Disks::holdsSystem(stick));
        QVERIFY(stick.unlocked.isEmpty());
    }

    void disksSwappedForACopyArentTheSameDisk()
    {
        // A card swapped in its reader for a copy of it has the same path,
        // drive, size and filesystems; only when it was put in differs.
        const QString card = "/org/freedesktop/UDisks2/block_devices/mmcblk0";
        const QString reader = "/org/freedesktop/UDisks2/drives/SD_Reader";
        Disks::Objects objects;
        objects[card] = {{"Block", {{"Device", "/dev/mmcblk0"}, {"Drive", reader}, {"Size", 31'914'983'424LL}, {"IdUUID", "2026-11-11"}}}};
        objects[reader] = {{"Drive", {{"Id", "SD-Reader-1"}, {"ConnectionBus", "sdio"}, {"TimeMediaDetected", qulonglong(1)}}}};
        const QString before = Disks::parse(objects).value(0).identity;
        objects[reader]["Drive"]["TimeMediaDetected"] = qulonglong(2);
        QVERIFY(Disks::parse(objects).value(0).identity != before);
    }

    void disksStayTheSameDiskOnceLocked()
    {
        // Burning locks an encrypted stick's volume, which udisks then no
        // longer lists: it's still the stick that was picked.
        const QString at = "/org/freedesktop/UDisks2/block_devices/";
        const QString drive = "/org/freedesktop/UDisks2/drives/Kingston";
        Disks::Objects objects;
        objects[at + "sdb"] = {{"Block", {{"Device", "/dev/sdb"}, {"Drive", drive}, {"Size", 64'000'000'000LL}}}};
        objects[at + "sdb1"] = {{"Block", {{"Device", "/dev/sdb1"}, {"Drive", drive}, {"Size", 63'000'000'000LL}, {"IdUsage", "crypto"}, {"IdUUID", "luks"}}},
                                {"Partition", {{"Table", at + "sdb"}}},
                                {"Encrypted", {}}};
        objects[at + "dm_2d1"] = {{"Block", {{"Device", "/dev/dm-1"}, {"Drive", "/"}, {"Size", 62'900'000'000LL}, {"IdUsage", "filesystem"}, {"IdUUID", "ext4"}, {"CryptoBackingDevice", at + "sdb1"}}},
                                  {"Filesystem", {{"MountPoints", QStringList{"/run/media/me/Vault"}}}}};
        objects[drive] = {{"Drive", {{"Id", "Kingston-1"}, {"ConnectionBus", "usb"}, {"Removable", true}}}};
        const Disk unlocked = Disks::parse(objects).value(0);
        QCOMPARE(unlocked.unlocked, QStringList{at + "sdb1"});
        objects.remove(at + "dm_2d1");
        const Disk locked = Disks::parse(objects).value(0);
        QVERIFY(locked.unlocked.isEmpty());
        QCOMPARE(locked.identity, unlocked.identity);
    }

    void disksHoldingVolumesOrSwapCountAsTheSystems()
    {
        // The system on an external SSD under LVM: its root is mounted from
        // a logical volume udisks doesn't tie back to the disk, so the
        // volume group's member is what gives it away. Swap in use counts
        // the same.
        const QString at = "/org/freedesktop/UDisks2/block_devices/";
        const QString drive = "/org/freedesktop/UDisks2/drives/Samsung_T7";
        Disks::Objects objects;
        objects[at + "sda"] = {{"Block", {{"Device", "/dev/sda"}, {"Drive", drive}, {"Size", 1'000'000'000'000LL}}}};
        objects[at + "sda1"] = {{"Block", {{"Device", "/dev/sda1"}, {"Drive", drive}, {"Size", 999'000'000'000LL}, {"IdUsage", "raid"}, {"IdType", "LVM2_member"}}},
                                {"Partition", {{"Table", at + "sda"}}}};
        objects[at + "dm_2d0"] = {{"Block", {{"Device", "/dev/dm-0"}, {"Drive", "/"}, {"Size", 999'000'000'000LL}, {"IdUsage", "filesystem"}}},
                                  {"Filesystem", {{"MountPoints", QStringList{"/"}}}}};
        objects[at + "sdb"] = {{"Block", {{"Device", "/dev/sdb"}, {"Drive", drive + "2"}, {"Size", 64'000'000'000LL}}}};
        objects[at + "sdb1"] = {{"Block", {{"Device", "/dev/sdb1"}, {"Drive", drive + "2"}, {"Size", 8'000'000'000LL}, {"IdUsage", "other"}, {"IdType", "swap"}}},
                                {"Partition", {{"Table", at + "sdb"}}},
                                {"Swapspace", {{"Active", true}}}};
        objects[drive] = {{"Drive", {{"ConnectionBus", "usb"}, {"Removable", false}, {"CanPowerOff", true}}}};
        objects[drive + "2"] = objects[drive];
        const QList<Disk> disks = Disks::parse(objects);
        QCOMPARE(disks.size(), 2);
        for (const Disk &disk : disks) {
            QVERIFY(Disks::holdsSystem(disk));
            QCOMPARE(Disks::fit(disk, 1), Disks::Unfit);
        }

        // Swap that isn't on, on a stick, is just a partition.
        objects[at + "sdb1"]["Swapspace"]["Active"] = false;
        QVERIFY(!Disks::holdsSystem(Disks::parse(objects).value(1)));
    }

    void disksDecideWhereAnImageCanBurn()
    {
        const qint64 image = 4'000'000'000;
        const Disk stick = sanDisk();
        QCOMPARE(Disks::fit(stick, image), Disks::Fits);

        // An SD card in a laptop's own reader isn't removable to udisks,
        // but its bus is.
        Disk card = sanDisk();
        card.vendor = card.model = "";
        card.bus = "sdio";
        card.removable = card.canPowerOff = card.ejectable = false;
        QCOMPARE(Disks::fit(card, image), Disks::Fits);

        Disk small = sanDisk();
        small.size = 2'000'000'000;
        QCOMPARE(Disks::fit(small, image), Disks::TooSmall);

        Disk system = sanDisk();
        system.mounts = {"/run/media/me/STICK", "/boot"};
        QCOMPARE(Disks::fit(system, image), Disks::Unfit);

        Disk hinted = sanDisk();
        hinted.hintSystem = true;
        QCOMPARE(Disks::fit(hinted, image), Disks::Unfit);

        Disk internal = sanDisk();
        internal.bus = "";
        internal.removable = internal.canPowerOff = internal.ejectable = false;
        QCOMPARE(Disks::fit(internal, image), Disks::Unfit);

        Disk locked = sanDisk();
        locked.readOnly = true;
        QCOMPARE(Disks::fit(locked, image), Disks::Unfit);

        Disk optical = sanDisk();
        optical.optical = true;
        QCOMPARE(Disks::fit(optical, image), Disks::Unfit);

        // A reader with no card in it has no size.
        Disk empty = sanDisk();
        empty.size = 0;
        QCOMPARE(Disks::fit(empty, image), Disks::Unfit);
    }

    void disksAreNamedTheWayPeopleKnowThem()
    {
        Disk disk = sanDisk();
        QCOMPARE(Disks::name(disk), QString("SanDisk Ultra"));
        QCOMPARE(Disks::title(disk), QString("SanDisk Ultra · 32 GB"));
        // A placeholder maker is left out, and one the model already names
        // isn't said twice.
        disk.vendor = "USB";
        disk.model = "SanDisk 3.2 Gen";
        QCOMPARE(Disks::name(disk), QString("SanDisk 3.2 Gen"));
        disk.vendor = "Kingston";
        disk.model = "Kingston DataTraveler";
        QCOMPARE(Disks::name(disk), QString("Kingston DataTraveler"));
        // Without a maker or model, its label, then its device.
        disk.vendor = disk.model = "";
        QCOMPARE(Disks::name(disk), QString("STICK"));
        disk.label = "";
        disk.device = "/dev/mmcblk0";
        QCOMPARE(Disks::name(disk), QString("mmcblk0"));
        QCOMPARE(Disks::size(1'500'000'000'000), QString("1.5 TB"));
        QCOMPARE(Disks::size(3'904'897'024), QString("3.9 GB"));
        QCOMPARE(Disks::size(250'148'290'560), QString("250 GB"));
    }

    void formattingNamesDrivesAsExfatAllows()
    {
        // Each filesystem keeps its own length of name.
        const auto limit = [](const char *type) { return Disks::fileSystem(type)->labelLimit; };
        QCOMPARE(limit("exfat"), 11);
        QCOMPARE(limit("vfat"), 11);
        QVERIFY(!Disks::fileSystem("ntfs"));
        QCOMPARE(limit("ext4"), 16);
        QVERIFY(!Disks::fileSystem("zfs"));
        auto fake = fakeDisks();
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.format(sanDisk().identity, "Holiday Photos");
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(), QString("exFAT keeps at most 11 characters of a drive's name."));
        QVERIFY(fake->calls.isEmpty());
        QVERIFY(ops.busy().isEmpty());
    }

    void formattingUnmountsThenMakesOneExfatPartition()
    {
        auto fake = fakeDisks();
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice), releasing(&ops, &FileOps::releasing), changed(&ops, &FileOps::drivesChanged);
        QStringList busy;
        connect(&ops, &FileOps::busyChanged, this, [&] { busy << ops.busy(); });
        ops.format(sanDisk().identity, " Photos ");
        QTRY_COMPARE(notice.count(), 1);
        QCOMPARE(notice.at(0).at(0).toString(), QString("Formatted SanDisk Ultra."));
        QCOMPARE(releasing.count(), 1);
        QCOMPARE(releasing.at(0).at(0).toString(), QString("/run/media/me/STICK"));
        QCOMPARE(busy.value(0), QString("Formatting SanDisk Ultra…"));
        QCOMPARE(changed.count(), 1);
        const QString sdb = sanDisk().block;
        QCOMPARE(fake->calls, (QStringList{"unmount " + sdb + "1", "wipe " + sdb + "1", "makeTable " + sdb,
                                           "addPartition " + sdb + " exfat Photos", "mount " + sdb + "1"}));
    }

    void formatDialogSaysWhatItMakes()
    {
        // The filesystem Format makes is always said: picked from a menu
        // when there's more than one, and as it is when there's only one.
        QTemporaryDir home;
        auto fake = fakeDisks();
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        QQmlComponent component(&engine);
        component.setData("import QtQuick\n"
                          "Window {\n"
                          "    width: 800; height: 600; visible: true\n"
                          "    FormatDialog { id: dialog; anchors.fill: parent }\n"
                          "    function shown() {\n"
                          "        dialog.open({ id: 'stick', label: 'Photos', title: 'SanDisk Ultra' })\n"
                          "        const texts = []\n"
                          "        const walk = item => {\n"
                          "            if (!item.visible) return\n"
                          "            if (item instanceof Text) texts.push(item.text)\n"
                          "            for (const child of item.children) walk(child)\n"
                          "        }\n"
                          "        walk(dialog)\n"
                          "        return texts\n"
                          "    }\n"
                          "}\n",
                          QUrl::fromLocalFile(sourceFolder() + "/FormatDialogTest.qml"));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        const auto shown = [&] {
            QVariant texts;
            QMetaObject::invokeMethod(window.get(), "shown", Q_RETURN_ARG(QVariant, texts));
            return texts.toStringList();
        };
        fake->missing = {"ext4"};
        QVERIFY(shown().contains("exFAT  ▾"));
        fake->missing = {"vfat", "ext4"};
        QVERIFY(shown().contains("exFAT"));
        QVERIFY(!shown().contains("exFAT  ▾"));
    }

    void formattingOffersWhatThisMachineCanMake()
    {
        // exFAT first, and only the filesystems whose tools are installed.
        auto fake = fakeDisks();
        fake->missing = {"vfat"};
        FileOps ops;
        QStringList types;
        for (const QVariant &choice : ops.formatChoices())
            types << choice.toMap().value("type").toString();
        QCOMPARE(types, (QStringList{"exfat", "ext4"}));

        // The one picked is made, with a name as long as it keeps.
        ops.format(sanDisk().identity, "Linux Backups 26", "ext4");
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(fake->calls.contains("addPartition " + sanDisk().block + " ext4 Linux Backups 26"));

        // A name too long for the filesystem, or a filesystem Folio doesn't
        // make, touches nothing.
        fake->calls.clear();
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.format(sanDisk().identity, "Holiday Photos", "vfat");
        ops.format(sanDisk().identity, "Photos", "zfs");
        // Nor one that fits only counted in characters, or has what FAT
        // can't keep, which udisks would find only once it's erased.
        ops.format(sanDisk().identity, QString(9, QChar(0xe6)), "ext4");
        ops.format(sanDisk().identity, "BACKUP:2026", "vfat");
        ops.format(sanDisk().identity, QString("Caf") + QChar(0xe9), "vfat");
        QCOMPARE(failed.count(), 5);
        QCOMPARE(failed.at(3).at(0).toString(), QString("FAT32 can't have : in a drive's name."));
        QVERIFY(fake->calls.isEmpty());
    }

    void formattingNeedsWhatMakesTheFilesystem()
    {
        // Without mkfs.exfat, the drive would be erased and left empty.
        auto fake = fakeDisks();
        fake->missing = {"exfat"};
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.format(sanDisk().identity, "Photos");
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(), QString("This computer can't make exFAT drives."));
        QVERIFY(ops.busy().isEmpty());
        QVERIFY(fake->calls.isEmpty());
    }

    void formattingExt4HandsTheDriveToItsOwner()
    {
        // A new ext4 filesystem belongs to root unless udisks is told to
        // hand it over; the others have no owners.
        QCOMPARE(Disks::formatOptions("ext4", "Backups").value("take-ownership").toBool(), true);
        QVERIFY(!Disks::formatOptions("exfat", "Photos").contains("take-ownership"));
        QCOMPARE(Disks::formatOptions("vfat", "Photos").value("label").toString(), QString("Photos"));
    }

    void formattingStopsAtWhatUdisksRefuses()
    {
        auto fake = fakeDisks();
        fake->refuse["makeTable"] = "Permission was refused.";
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.format(sanDisk().identity, "Photos");
        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(), QString("Couldn't format SanDisk Ultra. Permission was refused."));
        const QString sdb = sanDisk().block;
        QCOMPARE(fake->calls, (QStringList{"unmount " + sdb + "1", "wipe " + sdb + "1", "makeTable " + sdb}));

        // An old partition that can't be wiped leaves the table as it was.
        fake->calls.clear();
        fake->refuse = {{"wipe", "Device or resource busy"}};
        ops.format(sanDisk().identity, "Photos");
        QTRY_COMPARE(failed.count(), 2);
        QCOMPARE(fake->calls, (QStringList{"unmount " + sdb + "1", "wipe " + sdb + "1"}));

        // A disk gone from udisks' list isn't touched.
        fake->calls.clear();
        fake->disks.clear();
        ops.format(sanDisk().identity, "Photos");
        QCOMPARE(failed.count(), 3);
        QCOMPARE(failed.at(2).at(0).toString(), QString("That drive is gone."));
        QVERIFY(fake->calls.isEmpty());
    }

    void drivesAreFoundByWhereTheyreMounted()
    {
        Disk system = sanDisk();
        system.block = "/org/freedesktop/UDisks2/block_devices/nvme0n1";
        system.mounts = {"/", "/run/media/me/Spare"};
        fakeDisks({sanDisk(), system});
        FileOps ops;
        const QVariantMap stick = ops.driveAt("/run/media/me/STICK");
        QCOMPARE(stick.value("id").toString(), sanDisk().identity);
        QCOMPARE(stick.value("title").toString(), QString("SanDisk Ultra · 32 GB"));
        QCOMPARE(stick.value("label").toString(), QString("STICK"));
        // Nothing on the system's own disk can be formatted from here.
        QVERIFY(ops.driveAt("/run/media/me/Spare").isEmpty());
        QVERIFY(ops.driveAt("/run/media/me/Elsewhere").isEmpty());
    }

    void onlyPluggedInDrivesCanBeFormatted()
    {
        // A second drive inside the computer, holding data or another
        // system, isn't erased from a menu.
        Disk internal = sanDisk();
        internal.identity = "internal";
        internal.bus = "";
        internal.removable = internal.canPowerOff = internal.ejectable = false;
        internal.hintSystem = true;
        internal.mounts = {"/run/media/me/Data"};
        Disk locked = sanDisk();
        locked.identity = "locked";
        locked.readOnly = true;
        locked.mounts = {"/run/media/me/Locked"};
        auto fake = fakeDisks({internal, locked});
        FileOps ops;
        QVERIFY(ops.driveAt("/run/media/me/Data").isEmpty());
        QVERIFY(ops.driveAt("/run/media/me/Locked").isEmpty());
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.format("internal", "Photos");
        ops.format("locked", "Photos");
        QCOMPARE(failed.count(), 2);
        QVERIFY(fake->calls.isEmpty());
    }

    void burningOffersOnlyImages()
    {
        QTemporaryDir dir;
        FileOps ops;
        for (const char *name : {"ubuntu.iso", "raspios.img", "notes.txt"})
            writeImageFile(dir.filePath(name), 4096);
        QVERIFY(ops.canBurn(dir.filePath("ubuntu.iso")));
        QVERIFY(ops.canBurn(dir.filePath("raspios.img")));
        QVERIFY(!ops.canBurn(dir.filePath("notes.txt")));
        QVERIFY(!ops.canBurn(dir.path()));
    }

    void burningListsTheDrivesThatCanTakeTheImage()
    {
        QTemporaryDir dir;
        const QString image = dir.filePath("ubuntu.iso");
        writeImageFile(image, 3 << 20);
        Disk small = sanDisk();
        small.block = "/org/freedesktop/UDisks2/block_devices/sdc";
        small.vendor = "Kingston";
        small.model = "DataTraveler";
        small.size = 1'000'000;
        Disk system = sanDisk();
        system.block = "/org/freedesktop/UDisks2/block_devices/nvme0n1";
        system.mounts = {"/"};
        fakeDisks({sanDisk(), small, system});
        FileOps ops;
        const QVariantList targets = ops.burnTargets(image);
        QCOMPARE(targets.size(), 2);
        QCOMPARE(targets.at(0).toMap().value("text").toString(), QString("SanDisk Ultra · 32 GB"));
        QVERIFY(targets.at(0).toMap().value("enabled").toBool());
        QCOMPARE(targets.at(1).toMap().value("text").toString(), QString("Kingston DataTraveler · 1.0 MB (too small)"));
        QVERIFY(!targets.at(1).toMap().value("enabled").toBool());

        fakeDisks({system});
        QVERIFY(ops.burnTargets(image).isEmpty());
    }

    void burningNeverOffersTheDriveTheImageIsOn()
    {
        // Erasing it would erase the image too, half way through.
        const QString image = "/run/media/me/STICK/isos/ubuntu.iso";
        const Disk holder = sanDisk();
        auto fake = fakeDisks({holder});
        FileOps ops;
        QVERIFY(ops.burnTargets(image).isEmpty());
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.burn(image, holder.identity);
        QCOMPARE(failed.count(), 1);
        QVERIFY(fake->calls.isEmpty());
    }

    void onlyOneDriveIsChangedAtATime()
    {
        // Each pane has its own file work, but drives are the computer's:
        // one pane's burn and another's format mustn't overlap.
        QTemporaryDir dir;
        const QString image = dir.filePath("ubuntu.iso");
        writeImageFile(image, 1 << 20);
        auto fake = fakeDisks();
        fake->device = dir.filePath("sdb");
        std::atomic<bool> unmounting = false, release = false;
        fake->during = [&](const QString &method) {
            if (method != "unmount")
                return;
            unmounting = true;
            while (!release)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };
        FileOps burning, formatting;
        QSignalSpy failed(&formatting, &FileOps::failed), burnt(&burning, &FileOps::notice);
        burning.burn(image, sanDisk().identity);
        QTRY_VERIFY(unmounting);
        formatting.format(sanDisk().identity, "Photos");
        formatting.burn(image, sanDisk().identity);
        QCOMPARE(failed.count(), 2);
        QVERIFY(formatting.busy().isEmpty());
        release = true;
        QTRY_COMPARE(burnt.count(), 1);
        const QString sdb = sanDisk().block;
        QCOMPARE(fake->calls, (QStringList{"unmount " + sdb + "1", "open " + sdb, "eject " + sdb}));

        // Once it's done, the next may go.
        fake->calls.clear();
        fake->during = nullptr;
        QSignalSpy formatted(&formatting, &FileOps::notice);
        formatting.format(sanDisk().identity, "Photos");
        QTRY_COMPARE(formatted.count(), 1);
    }

    void notificationClicksReachTheirOwnWindow()
    {
        // Each click goes to what sent that notification, and only while
        // it's still there; one that went away unclicked goes nowhere.
        QStringList clicked;
        Notifications *notifications = Notifications::instance();
        QObject first, third;
        auto second = std::make_unique<QObject>();
        notifications->send({"one", {}, false}, &first, [&] { clicked << "one"; });
        notifications->send({"two", {}, false}, second.get(), [&] { clicked << "two"; });
        notifications->send({"three", {}, false}, &third, [&] { clicked << "three"; });
        QCOMPARE(notes.size(), 3);
        second.reset();
        notifications->closed(3, 2);
        notifications->actionInvoked(2, "default");
        notifications->actionInvoked(3, "default");
        QVERIFY(clicked.isEmpty());
        notifications->actionInvoked(1, "default");
        QCOMPARE(clicked, QStringList{"one"});
        // Once is all: it's gone after the click.
        notifications->actionInvoked(1, "default");
        QCOMPARE(clicked, QStringList{"one"});
    }

    void notificationBodiesStayAsWritten()
    {
        // A desktop that reads markup is sent it escaped; one that doesn't,
        // the text itself.
        const QString text = "Tom & Jerry <USB> &amp;";
        QCOMPARE(Notifications::body(text, true), QString("Tom &amp; Jerry &lt;USB&gt; &amp;amp;"));
        QCOMPARE(Notifications::body(text, false), text);
    }

    void burningLocksWhatsUnlockedOnTheDrive()
    {
        // An encrypted stick's volume, unlocked, holds the disk even once
        // its filesystem is unmounted.
        QTemporaryDir dir;
        const QString image = dir.filePath("ubuntu.iso");
        writeImageFile(image, 1 << 20);
        Disk stick = sanDisk();
        stick.filesystems = {"/org/freedesktop/UDisks2/block_devices/dm_2d1"};
        stick.unlocked = {stick.block + "1"};
        auto fake = fakeDisks({stick});
        fake->device = dir.filePath("sdb");
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice);
        ops.burn(image, stick.identity);
        QTRY_COMPARE(notice.count(), 1);
        QCOMPARE(fake->calls, (QStringList{"unmount " + stick.filesystems.first(), "lock " + stick.block + "1",
                                           "open " + stick.block, "eject " + stick.block}));
    }

    void formattingLocksWhatsUnlockedOnTheDrive()
    {
        // Locked first, or its partition stays busy and can't be wiped.
        Disk stick = sanDisk();
        stick.filesystems = {"/org/freedesktop/UDisks2/block_devices/dm_2d1"};
        stick.unlocked = {stick.block + "1"};
        auto fake = fakeDisks({stick});
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice);
        ops.format(stick.identity, "Photos");
        QTRY_COMPARE(notice.count(), 1);
        QCOMPARE(fake->calls.mid(0, 3), (QStringList{"unmount " + stick.filesystems.first(), "lock " + stick.block + "1",
                                                     "wipe " + stick.block + "1"}));
    }

    void burningWritesTheImageThenEjects()
    {
        QTemporaryDir dir;
        const QString image = dir.filePath("ubuntu.iso");
        // More than two 4 MiB chunks, and not a whole number of them.
        const QByteArray bytes = writeImageFile(image, (9 << 20) + 123);
        auto fake = fakeDisks();
        fake->device = dir.filePath("sdb");
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice), failed(&ops, &FileOps::failed);
        QStringList busy;
        connect(&ops, &FileOps::busyChanged, this, [&] { busy << ops.busy(); });
        ops.burn(image, sanDisk().identity);
        QTRY_COMPARE(notice.count(), 1);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(notice.at(0).at(0).toString(), QString("Burned ubuntu.iso to SanDisk Ultra. It's safe to remove now."));
        QCOMPARE(busy.value(0), QString("Burning ubuntu.iso to SanDisk Ultra…"));
        QFile device(fake->device);
        QVERIFY(device.open(QIODevice::ReadOnly));
        QVERIFY(device.readAll() == bytes);
        const QString sdb = sanDisk().block;
        QCOMPARE(fake->calls, (QStringList{"unmount " + sdb + "1", "open " + sdb, "eject " + sdb}));
        // Folio isn't the app in use here, so the desktop is told too.
        QCOMPARE(notes.size(), 1);
        QCOMPARE(notes.first().summary, QString("Burned ubuntu.iso"));
        QCOMPARE(notes.first().body, QString("SanDisk Ultra is ejected and safe to remove."));
        QVERIFY(!notes.first().urgent);
    }

    void burningCanBeCancelledLeavingPartOfTheImage()
    {
        QTemporaryDir dir;
        const QString image = dir.filePath("ubuntu.iso");
        const QByteArray bytes = writeImageFile(image, 12 << 20);
        // The device is a pipe the test reads at its own pace: the first
        // chunk, then nothing until the burn is cancelled, then the rest.
        int pipe[2];
        QCOMPARE(::pipe2(pipe, O_CLOEXEC), 0);
        auto fake = fakeDisks();
        fake->fd = pipe[1];
        std::atomic<bool> gotFirst = false, cancelled = false;
        QByteArray received;
        std::thread reader([&] {
            char buffer[65536];
            ssize_t n;
            while ((n = ::read(pipe[0], buffer, sizeof buffer)) > 0) {
                received.append(buffer, n);
                if (received.size() >= (4 << 20) && !gotFirst) {
                    gotFirst = true;
                    while (!cancelled)
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
            ::close(pipe[0]);
        });
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice), failed(&ops, &FileOps::failed);
        ops.burn(image, sanDisk().identity);
        QTRY_VERIFY(gotFirst);
        // While it's stuck, it says how far it's got, and nothing else
        // runs beside it.
        QTRY_COMPARE(ops.busy(), QString("Burning ubuntu.iso to SanDisk Ultra: 4.2 MB of 13 MB…"));
        ops.format(sanDisk().identity, "Photos");
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(), QString("Try again once the work under way is done."));
        ops.cancel();
        cancelled = true;
        QTRY_COMPARE(notice.count(), 1);
        reader.join();
        QCOMPARE(notice.at(0).at(0).toString(), QString("Stopped burning. SanDisk Ultra now holds only part of ubuntu.iso."));
        // Stopped here, so there's nothing to tell the desktop.
        QVERIFY(notes.isEmpty());
        // It stopped after the chunk it was writing, short of the whole.
        QCOMPARE(received.size(), 8 << 20);
        QVERIFY(received == bytes.left(received.size()));
        const QString sdb = sanDisk().block;
        QCOMPARE(fake->calls, (QStringList{"unmount " + sdb + "1", "open " + sdb}));
    }

    void burningCancelledBeforeItWritesLeavesTheDriveAlone()
    {
        QTemporaryDir dir;
        const QString image = dir.filePath("ubuntu.iso");
        writeImageFile(image, 1 << 20);
        auto fake = fakeDisks();
        fake->device = dir.filePath("sdb");
        std::atomic<bool> unmounting = false, release = false;
        fake->during = [&](const QString &method) {
            unmounting = true;
            while (method == "unmount" && !release)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice);
        ops.burn(image, sanDisk().identity);
        QTRY_VERIFY(unmounting);
        ops.cancel();
        release = true;
        QTRY_COMPARE(notice.count(), 1);
        QCOMPARE(notice.at(0).at(0).toString(), QString("Stopped before burning ubuntu.iso. Nothing on SanDisk Ultra was erased."));
        QCOMPARE(fake->calls, QStringList{"unmount " + sanDisk().block + "1"});
        QVERIFY(!QFile::exists(fake->device));
    }

    void burningStopsAtWhatUdisksRefuses()
    {
        QTemporaryDir dir;
        const QString image = dir.filePath("ubuntu.iso");
        writeImageFile(image, 1 << 20);
        auto fake = fakeDisks();
        fake->device = dir.filePath("sdb");
        fake->refuse["open"] = "Permission was refused.";
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed), notice(&ops, &FileOps::notice);
        ops.burn(image, sanDisk().identity);
        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(), QString("Couldn't burn ubuntu.iso to SanDisk Ultra. Permission was refused."));
        const QString sdb = sanDisk().block;
        QCOMPARE(fake->calls, (QStringList{"unmount " + sdb + "1", "open " + sdb}));
        QVERIFY(!QFile::exists(fake->device));
        QCOMPARE(notice.count(), 0);
        // A failure stays on the desktop until it's seen.
        QCOMPARE(notes.size(), 1);
        QCOMPARE(notes.first().summary, QString("Couldn't burn ubuntu.iso to SanDisk Ultra"));
        QCOMPARE(notes.first().body, QString("Permission was refused."));
        QVERIFY(notes.first().urgent);
    }

    void burningSaysWhenTheDriveGoes()
    {
        QTemporaryDir dir;
        const QString image = dir.filePath("ubuntu.iso");
        writeImageFile(image, 1 << 20);
        // Pulled out before it started: udisks no longer lists it.
        auto fake = fakeDisks({});
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.burn(image, sanDisk().identity);
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(), QString("ubuntu.iso can't be burned onto that drive."));
        QVERIFY(fake->calls.isEmpty());

        // Pulled out while writing: the device takes no more.
        fake = fakeDisks();
        QFile gone(dir.filePath("gone"));
        QVERIFY(gone.open(QIODevice::WriteOnly));
        gone.close();
        fake->fd = ::open(QFile::encodeName(gone.fileName()).constData(), O_RDONLY | O_CLOEXEC);
        ops.burn(image, sanDisk().identity);
        QTRY_COMPARE(failed.count(), 2);
        QVERIFY(failed.at(1).at(0).toString().startsWith("Couldn't burn ubuntu.iso to SanDisk Ultra. The drive stopped taking data ("));
        const QString sdb = sanDisk().block;
        QCOMPARE(fake->calls, (QStringList{"unmount " + sdb + "1", "open " + sdb}));
    }

    void drivesAreKnownByMoreThanWhereTheyAre()
    {
        // Each disk has an identity beyond its object path: its drive's Id
        // (maker, model, serial), its size, and what's on it.
        const QString at = "/org/freedesktop/UDisks2/block_devices/";
        const QString drive = "/org/freedesktop/UDisks2/drives/Reader";
        auto objects = [&](const QString &uuid) {
            Disks::Objects o;
            o[at + "sdb"] = {{"Block", {{"Device", "/dev/sdb"}, {"Drive", drive}, {"Size", 32'000'000'000LL}}}};
            o[at + "sdb1"] = {{"Block", {{"Device", "/dev/sdb1"}, {"Drive", drive}, {"Size", 31'000'000'000LL}, {"IdUUID", uuid}}},
                              {"Partition", {{"Table", at + "sdb"}}}};
            o[drive] = {{"Drive", {{"Id", "Generic-SD_Reader-000000001"}, {"ConnectionBus", "usb"}, {"Removable", true}}}};
            return o;
        };
        // Another card in the same reader is another disk.
        const QString first = Disks::parse(objects("1234-ABCD")).value(0).identity;
        QVERIFY(first.contains(at + "sdb"));
        QVERIFY(first.contains("Generic-SD_Reader-000000001"));
        QCOMPARE(Disks::parse(objects("1234-ABCD")).value(0).identity, first);
        QVERIFY(Disks::parse(objects("9876-FEDC")).value(0).identity != first);
    }

    void drivesSwappedBeforeTheyreChangedArentTouched()
    {
        QTemporaryDir dir;
        const QString image = dir.filePath("ubuntu.iso");
        writeImageFile(image, 1 << 20);
        auto fake = fakeDisks();
        FileOps ops;
        const QString id = ops.burnTargets(image).value(0).toMap().value("id").toString();
        QCOMPARE(ops.driveAt("/run/media/me/STICK").value("id").toString(), id);
        // Pulled out after its menu opened, and another put in its place.
        fake->disks = {otherStick()};
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.burn(image, id);
        ops.format(id, "Photos");
        QCOMPARE(failed.count(), 2);
        QVERIFY(fake->calls.isEmpty());
    }

    void drivesSwappedWhilePolkitAsksArentTouched()
    {
        QTemporaryDir dir;
        const QString image = dir.filePath("ubuntu.iso");
        writeImageFile(image, 1 << 20);
        auto fake = fakeDisks();
        fake->device = dir.filePath("sdb");
        // Swapped while the password was asked for, before it's written to.
        fake->during = [&](const QString &method) { if (method == "open") fake->disks = {otherStick()}; };
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed), notice(&ops, &FileOps::notice);
        ops.burn(image, sanDisk().identity);
        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(), QString("Couldn't burn ubuntu.iso to SanDisk Ultra. The drive was changed or removed."));
        QCOMPARE(QFileInfo(fake->device).size(), 0);
        const QString sdb = sanDisk().block;
        QCOMPARE(fake->calls, (QStringList{"unmount " + sdb + "1", "open " + sdb}));

        // The same before it's formatted.
        fake->calls.clear();
        fake->disks = {sanDisk()};
        fake->during = [&](const QString &method) { if (method == "unmount") fake->disks = {otherStick()}; };
        ops.format(sanDisk().identity, "Photos");
        QTRY_COMPARE(failed.count(), 2);
        QCOMPARE(failed.at(1).at(0).toString(), QString("Couldn't format SanDisk Ultra. The drive was changed or removed."));
        QCOMPARE(fake->calls, (QStringList{"unmount " + sdb + "1"}));
        QCOMPARE(notice.count(), 0);
    }

    void drivesSayWhatsFreeInTheLanguagesDigits()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport \"Format.js\" as Format\n"
                          "QtObject { function free(bytes) { return Format.free(bytes) } }",
                          QUrl::fromLocalFile(QFINDTESTDATA("../src/Format.js")));
        std::unique_ptr<QObject> format(component.create());
        QVERIFY(format);
        auto free = [&](qint64 bytes) {
            QVariant text;
            QMetaObject::invokeMethod(format.get(), "free", Q_RETURN_ARG(QVariant, text), Q_ARG(QVariant, bytes));
            return text.toString();
        };
        QCOMPARE(free(120'000'000'000), QString("120.0 GB free"));
        QCOMPARE(free(512), QString("512 B free"));

        const QLocale before;
        const auto restore = qScopeGuard([before] { QLocale::setDefault(before); });
        QLocale::setDefault(QLocale("ar_EG"));
        QCOMPARE(free(120'000'000'000), QLocale("ar_EG").toString(120.0, 'f', 1) + " GB free");
    }

    void lazyMountPromptInitializesAndFocuses()
    {
        QTemporaryDir dir;
        {
            QSettings s;
            s.setValue("connect/rememberPassword", true);
            s.sync();
        }

        Backend backend(dir.path());
        Theme theme(slotConfig->filePath("theme"));
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);

        Mounter *mounter = backend.mounter();
        mounter->m_operation = g_mount_operation_new();
        GMountOperation *op = mounter->m_operation;
        g_object_ref(op);
        const auto releaseOp = qScopeGuard([&] { g_object_unref(op); });

        auto askPassword = [&](const QString &user, const QString &domain) {
            mounter->m_prompt = QStringLiteral("Sign in");
            mounter->m_user = user;
            mounter->m_needsDomain = !domain.isEmpty();
            mounter->m_domain = domain;
            mounter->m_guestAllowed = false;
            mounter->m_canRemember = true;
            mounter->m_choices.clear();
            mounter->setAsking(true);
        };

        auto checkOpen = [&](const LazyDialogHost &host, const QString &user, const QString &domain) {
            QTRY_VERIFY(host.loader->property("item").value<QQuickItem *>() != nullptr);
            QCoreApplication::processEvents();
            auto *dialog = host.loader->property("item").value<QQuickItem *>();
            QVERIFY(dialog);
            auto *userField = findChildProp(dialog, "placeholderText", QStringLiteral("User"));
            auto *domainField = findChildProp(dialog, "placeholderText", QStringLiteral("Domain or workgroup"));
            auto *passwordField = findChildProp(dialog, "placeholderText", QStringLiteral("Password"));
            auto *rememberBox = findChildProp(dialog, "text", QStringLiteral("Remember the password in the keyring"), true);
            QVERIFY(userField && domainField && passwordField && rememberBox);
            QCOMPARE(userField->property("text").toString(), user);
            QCOMPARE(domainField->property("text").toString(), domain);
            QCOMPARE(passwordField->property("text").toString(), QString());
            QVERIFY(rememberBox->property("checked").toBool());
            QVERIFY(passwordField->hasActiveFocus());
        };

        // 1) FolderPane.qml pattern: Loader { active: backend.mounter.asking; visible: active }.
        {
            auto host = createLazyDialogHost(engine, QStringLiteral("qrc:/FolioUI/MountPrompt.qml"),
                                             QStringLiteral("backend.mounter.asking"), true);
            QVERIFY(host.window && host.fallback->hasActiveFocus());

            askPassword(QStringLiteral("alice"), QStringLiteral("CORP"));
            checkOpen(host, QStringLiteral("alice"), QStringLiteral("CORP"));
            for (const char ch : QByteArrayLiteral("s3cr3t"))
                QTest::keyClick(host.window, ch);
            QTest::keyClick(host.window, Qt::Key_Return);
            QTRY_VERIFY(!mounter->asking());
            QCOMPARE(QString::fromUtf8(g_mount_operation_get_username(op)), QStringLiteral("alice"));
            QCOMPARE(QString::fromUtf8(g_mount_operation_get_domain(op)), QStringLiteral("CORP"));
            QCOMPARE(QString::fromUtf8(g_mount_operation_get_password(op)), QStringLiteral("s3cr3t"));
            QCOMPARE(g_mount_operation_get_password_save(op), G_PASSWORD_SAVE_PERMANENTLY);
            QTRY_VERIFY(host.fallback->hasActiveFocus());

            // Subsequent open starts fresh and cancels on Escape.
            askPassword(QStringLiteral("bob"), QStringLiteral("STUDIO"));
            checkOpen(host, QStringLiteral("bob"), QStringLiteral("STUDIO"));
            QTest::keyClick(host.window, Qt::Key_Escape);
            QTRY_VERIFY(!mounter->asking());
            QTRY_VERIFY(host.fallback->hasActiveFocus());

            // Server question takes focus without pre-selecting an answer.
            mounter->m_prompt = QStringLiteral("Verify host key?");
            mounter->m_choices = {QStringLiteral("Log In Anyway"), QStringLiteral("Cancel")};
            mounter->setAsking(true);
            QTRY_VERIFY(host.loader->property("item").value<QQuickItem *>() != nullptr);
            QCoreApplication::processEvents();
            QVERIFY(host.loader->property("item").value<QQuickItem *>()->hasActiveFocus());
            QTest::keyClick(host.window, Qt::Key_Return);
            QCoreApplication::processEvents();
            QVERIFY(mounter->asking());
            QTest::keyClick(host.window, Qt::Key_Escape);
            QTRY_VERIFY(!mounter->asking());
            host.window->close();
        }

        // 2) Already-visible Loader (no visible: active): Component.onCompleted still initializes.
        {
            auto host = createLazyDialogHost(engine, QStringLiteral("qrc:/FolioUI/MountPrompt.qml"),
                                             QStringLiteral("backend.mounter.asking"), false);
            QVERIFY(host.window && host.fallback->hasActiveFocus());
            askPassword(QStringLiteral("carol"), QStringLiteral("LAB"));
            checkOpen(host, QStringLiteral("carol"), QStringLiteral("LAB"));
            QTest::keyClick(host.window, Qt::Key_Escape);
            QTRY_VERIFY(!mounter->asking());
            host.window->close();
        }
    }

    // M6: PlaceMenu uses Shift (matching FileMenu), not Alt (which collides with Alt+Return).
    void placeMenuUsesShiftNotAltForPermanentDelete()
    {
        QTemporaryDir dir;
        Theme theme(dir.filePath("theme"));
        Translator translator(dir.filePath("language"), dir.path());
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", &translator);

        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                id: win
                width: 480; height: 360; visible: true
                property bool shiftDown: false
                property var trashed: []
                property var deleted: []
                property QtObject fileOps: QtObject {
                    function shiftHeld() { return win.shiftDown }
                }
                property QtObject places: QtObject {
                    function unpin(p) {}
                    function hideFromHome(p) {}
                }
                PlaceMenu {
                    id: menu
                    objectName: "placeMenu"
                    onTrashRequested: (path) => win.trashed = win.trashed.concat([path])
                    onDeleteRequested: (path) => win.deleted = win.deleted.concat([path])
                }
                function openMenu(row) { menu.show(row, false, null, Qt.point(20, 20)) }
                function lastItem() { return menu.itemAt(menu.count - 1) }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/PlaceMenuShiftTest.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY(root);
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));

        QObject *menu = window->findChild<QObject *>("placeMenu");
        QVERIFY(menu);
        const QVariantMap row{{"name", "Docs"}, {"path", dir.filePath("Docs")}};
        auto lastItem = [&]() -> QObject * {
            QVariant item;
            QMetaObject::invokeMethod(window, "lastItem", Q_RETURN_ARG(QVariant, item));
            return item.value<QObject *>();
        };

        // 1. Without Shift held, PlaceMenu keeps Trash, not Delete….
        window->setProperty("shiftDown", false);
        QVERIFY(QMetaObject::invokeMethod(window, "openMenu", Q_ARG(QVariant, row)));
        QTRY_VERIFY(menu->property("visible").toBool());
        QCOMPARE(menu->property("shifted").toBool(), false);
        QCOMPARE(lastItem()->property("text").toString(), QStringLiteral("Trash"));
        // Wait past the 50ms poll timer: it must never flip to Delete….
        QTest::qWait(120);
        QCOMPARE(menu->property("shifted").toBool(), false);
        QCOMPARE(lastItem()->property("text").toString(), QStringLiteral("Trash"));
        QVERIFY(QMetaObject::invokeMethod(lastItem(), "triggered"));
        QCOMPARE(window->property("trashed").toStringList(), QStringList{dir.filePath("Docs")});
        QVERIFY(window->property("deleted").toStringList().isEmpty());
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("visible").toBool());

        // 2. Shift held switches Trash to Delete… and emits deleteRequested.
        window->setProperty("shiftDown", true);
        QVERIFY(QMetaObject::invokeMethod(window, "openMenu", Q_ARG(QVariant, row)));
        QTRY_VERIFY(menu->property("visible").toBool());
        QCOMPARE(menu->property("shifted").toBool(), true);
        QCOMPARE(lastItem()->property("text").toString(), QStringLiteral("Delete…"));
        QVERIFY(QMetaObject::invokeMethod(lastItem(), "triggered"));
        QCOMPARE(window->property("deleted").toStringList(), QStringList{dir.filePath("Docs")});
        QCOMPARE(window->property("trashed").toStringList().size(), 1);
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("visible").toBool());

        // 3. Pressing and releasing Shift while open updates dynamically via the poll timer.
        window->setProperty("shiftDown", false);
        QVERIFY(QMetaObject::invokeMethod(window, "openMenu", Q_ARG(QVariant, row)));
        QTRY_VERIFY(menu->property("visible").toBool());
        QCOMPARE(lastItem()->property("text").toString(), QStringLiteral("Trash"));
        window->setProperty("shiftDown", true);
        QTRY_COMPARE(lastItem()->property("text").toString(), QStringLiteral("Delete…"));
        window->setProperty("shiftDown", false);
        QTRY_COMPARE(lastItem()->property("text").toString(), QStringLiteral("Trash"));
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("visible").toBool());

        // 4. Opening PlaceMenu via Shift+F10 on a sidebar place ignores the Shift key that
        //    opened the menu until Shift is released and pressed again.
        {
            QQmlEngine sideEngine;
            sideEngine.rootContext()->setContextProperty("theme", &theme);
            sideEngine.rootContext()->setContextProperty("translator", &translator);
            sideEngine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
            QQmlComponent sideComp(&sideEngine);
            sideComp.setData(R"(
                import QtQuick
                Window {
                    id: win
                    width: 480; height: 360; visible: true
                    property bool shiftDown: false
                    property string docsPath: ""
                    property QtObject fileOps: QtObject {
                        function shiftHeld() { return win.shiftDown }
                    }
                    property QtObject backend: QtObject {
                        property string path: ""
                        property var folder: ({ sortMode: "name" })
                        function navigate(p) {}
                        function showMessage(m) {}
                    }
                    property QtObject places: QtObject {
                        signal failed(string message)
                        property string home: "/tmp"
                        property var places: [{ name: "Docs", path: win.docsPath, icon: "folder" }]
                        property var pinned: []
                        property var views: []
                        property var devices: []
                        function unpin(p) {}
                        function hideFromHome(p) {}
                    }
                    property QtObject plugins: QtObject {
                        property var sections: []
                        property var marks: ({})
                    }
                    Sidebar {
                        id: sidebar
                        objectName: "sidebar"
                        width: 220; height: parent.height
                        target: win.backend
                    }
                }
            )", QUrl::fromLocalFile(sourceFolder() + "/SidebarShiftF10Test.qml"));
            QVERIFY2(sideComp.isReady(), qPrintable(sideComp.errorString()));
            std::unique_ptr<QObject> sideRoot(sideComp.create());
            QVERIFY(sideRoot);
            auto *sideWin = qobject_cast<QQuickWindow *>(sideRoot.get());
            QVERIFY(sideWin);
            sideWin->setProperty("docsPath", dir.filePath("Docs"));
            sideWin->requestActivate();
            QVERIFY(QTest::qWaitForWindowExposed(sideWin));
            QVERIFY(QTest::qWaitForWindowFocused(sideWin));

            auto *sidebar = sideWin->findChild<QQuickItem *>("sidebar");
            QVERIFY(sidebar);
            QVERIFY(QMetaObject::invokeMethod(sidebar, "focusSidebar"));
            sidebar->setProperty("cursor", 0);

            // Shift is still physically held when Shift+F10 opens PlaceMenu.
            sideWin->setProperty("shiftDown", true);
            QTest::keyClick(sideWin, Qt::Key_F10, Qt::ShiftModifier);

            QQuickItem *placeLoader = nullptr;
            for (QQuickItem *child : sidebar->findChildren<QQuickItem *>()) {
                if (child->property("source").toUrl().toString().endsWith("PlaceMenu.qml")) {
                    placeLoader = child;
                    break;
                }
            }
            QVERIFY(placeLoader);
            QTRY_VERIFY(placeLoader->property("active").toBool());
            QObject *sideMenu = placeLoader->property("item").value<QObject *>();
            QVERIFY(sideMenu);
            QTRY_VERIFY(sideMenu->property("visible").toBool());

            auto sideLastItem = [&]() -> QQuickItem * {
                QQuickItem *item = nullptr;
                const int idx = sideMenu->property("count").toInt() - 1;
                QMetaObject::invokeMethod(sideMenu, "itemAt", Q_RETURN_ARG(QQuickItem *, item), Q_ARG(int, idx));
                return item;
            };

            QCOMPARE(sideMenu->property("waitingForShiftRelease").toBool(), true);
            QCOMPARE(sideMenu->property("shifted").toBool(), false);
            QCOMPARE(sideLastItem()->property("text").toString(), QStringLiteral("Trash"));

            // Holding Shift past the 50ms poll interval must still keep "Trash".
            QTest::qWait(120);
            QCOMPARE(sideMenu->property("waitingForShiftRelease").toBool(), true);
            QCOMPARE(sideMenu->property("shifted").toBool(), false);
            QCOMPARE(sideLastItem()->property("text").toString(), QStringLiteral("Trash"));

            // Releasing Shift clears the guard while staying "Trash".
            sideWin->setProperty("shiftDown", false);
            QTRY_COMPARE(sideMenu->property("waitingForShiftRelease").toBool(), false);
            QCOMPARE(sideLastItem()->property("text").toString(), QStringLiteral("Trash"));

            // Pressing Shift again flips to "Delete…".
            sideWin->setProperty("shiftDown", true);
            QTRY_COMPARE(sideLastItem()->property("text").toString(), QStringLiteral("Delete…"));
            QVERIFY(QMetaObject::invokeMethod(sideMenu, "close"));
            QTRY_VERIFY(!sideMenu->property("visible").toBool());
        }
    }

    // M7: Sidebar PlaceRow drag-and-drop routes through the active pane's FileOps in split view.
    void sidebarPlaceRowDropTargetsActivePaneFileOps()
    {
        QTemporaryDir dir;
        const QString docsPath = dir.filePath("Documents");
        const QString samplePath = dir.filePath("sample.txt");
        QVERIFY(QDir().mkdir(docsPath));
        write(samplePath, "hello");

        // 1. Direct Sidebar DropArea routing: active right pane's paneFileOps receives drops,
        //    not the left pane's context fileOps; falls back to context fileOps when pane is null.
        {
            Theme theme(dir.filePath("theme"));
            Translator translator(dir.filePath("language"), dir.path());
            QQmlEngine engine;
            engine.rootContext()->setContextProperty("theme", &theme);
            engine.rootContext()->setContextProperty("translator", &translator);
            engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));

            QQmlComponent component(&engine);
            component.setData(R"(
                import QtQuick
                Window {
                    id: win
                    width: 400; height: 480; visible: true
                    property string docsPath: ""
                    property var leftCalls: []
                    property var rightCalls: []
                    property QtObject fileOps: QtObject {
                        function canDrop(urls, folder) { win.leftCalls = win.leftCalls.concat(["canDrop:" + folder]); return true }
                        function dropInto(urls, folder) { win.leftCalls = win.leftCalls.concat(["dropInto:" + folder]) }
                        function localPaths(urls) { return urls.map(u => u.toString().replace("file:" + "/" + "/", "")) }
                        function trash(paths) { win.leftCalls = win.leftCalls.concat(["trash:" + paths.join(",")]) }
                    }
                    property QtObject rightOps: QtObject {
                        function canDrop(urls, folder) { win.rightCalls = win.rightCalls.concat(["canDrop:" + folder]); return true }
                        function dropInto(urls, folder) { win.rightCalls = win.rightCalls.concat(["dropInto:" + folder]) }
                        function localPaths(urls) { return urls.map(u => u.toString().replace("file:" + "/" + "/", "")) }
                        function trash(paths) { win.rightCalls = win.rightCalls.concat(["trash:" + paths.join(",")]) }
                    }
                    property QtObject backend: QtObject {
                        property string path: ""
                        property var folder: ({ sortMode: "name" })
                        function navigate(p) {}
                        function showMessage(m) {}
                    }
                    property QtObject rightPane: QtObject {
                        property var paneFileOps: win.rightOps
                        property var paneBackend: win.backend
                        property string viewMode: "list"
                        property var currentSort: ({ glyph: "sort-name", tip: "Sorted by name" })
                        property var sortOrders: []
                    }
                    property QtObject places: QtObject {
                        signal failed(string message)
                        property string home: "/tmp"
                        property var places: [{ name: "Documents", path: win.docsPath, icon: "folder" }]
                        property var pinned: []
                        property var views: [{ name: "Trash", path: "trash:", icon: "trash" }]
                        property var devices: []
                    }
                    property QtObject plugins: QtObject {
                        property var sections: []
                        property var marks: ({})
                    }
                    Sidebar {
                        id: sidebar
                        objectName: "sidebar"
                        width: 220; height: parent.height
                        pane: win.rightPane
                        target: win.backend
                    }
                }
            )", QUrl::fromLocalFile(sourceFolder() + "/SidebarDropSplitTest.qml"));
            QVERIFY2(component.isReady(), qPrintable(component.errorString()));
            std::unique_ptr<QObject> root(component.create());
            QVERIFY(root);
            auto *window = qobject_cast<QQuickWindow *>(root.get());
            QVERIFY(window);
            window->setProperty("docsPath", docsPath);
            QVERIFY(QTest::qWaitForWindowExposed(window));

            QQuickItem *sidebar = window->findChild<QQuickItem *>("sidebar");
            QVERIFY(sidebar);
            QCOMPARE(sidebar->property("targetFileOps").value<QObject *>(),
                     window->property("rightOps").value<QObject *>());

            auto rowNamed = [&](const QString &name) -> QQuickItem * {
                return findVisibleItem(sidebar, [&](QQuickItem *item) {
                    return item->property("text").toString() == name
                        && item->metaObject()->indexOfProperty("dropPath") >= 0;
                });
            };
            QQuickItem *docsRow = nullptr;
            QQuickItem *trashRow = nullptr;
            QTRY_VERIFY((docsRow = rowNamed("Documents")) != nullptr);
            QTRY_VERIFY((trashRow = rowNamed("Trash")) != nullptr);
            QTRY_VERIFY(docsRow->height() > 0 && trashRow->height() > 0);

            auto dropFileOn = [&](QQuickItem *row) {
                QMimeData data;
                data.setUrls({QUrl::fromLocalFile(samplePath)});
                const QPointF at = row->mapToItem(window->contentItem(), QPointF(row->width() / 2.0, row->height() / 2.0));
                QDragEnterEvent enter(at, Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
                QGuiApplication::sendEvent(window, &enter);
                QVERIFY(enter.isAccepted());
                QDropEvent drop(at, Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
                QGuiApplication::sendEvent(window, &drop);
                QVERIFY(drop.isAccepted());
            };

            dropFileOn(docsRow);
            QVERIFY2(window->property("leftCalls").toStringList().isEmpty(),
                     qPrintable(window->property("leftCalls").toStringList().join(", ")));
            QVERIFY(window->property("rightCalls").toStringList().contains("canDrop:" + docsPath));
            QVERIFY(window->property("rightCalls").toStringList().contains("dropInto:" + docsPath));

            dropFileOn(trashRow);
            QVERIFY2(window->property("leftCalls").toStringList().isEmpty(),
                     qPrintable(window->property("leftCalls").toStringList().join(", ")));
            QVERIFY(window->property("rightCalls").toStringList().contains("trash:" + samplePath));

            // Null pane falls back safely to context fileOps.
            sidebar->setProperty("pane", QVariant::fromValue<QObject *>(nullptr));
            QCOMPARE(sidebar->property("targetFileOps").value<QObject *>(),
                     window->property("fileOps").value<QObject *>());
            dropFileOn(docsRow);
            QVERIFY(window->property("leftCalls").toStringList().contains("dropInto:" + docsPath));
        }

        // 2. Real Main.qml split view: sidebar.targetFileOps tracks activePane.paneFileOps.
        {
            FolioWindowFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1100, 640), 2, 320);
            QVERIFY(f.ready);
            auto *leftOps = f.leftPane->property("paneFileOps").value<QObject *>();
            auto *rightOps = f.rightPane->property("paneFileOps").value<QObject *>();
            QVERIFY(leftOps && rightOps && leftOps != rightOps);

            QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.rightPane);
            QCOMPARE(f.sidebar->property("targetFileOps").value<QObject *>(), rightOps);

            QMetaObject::invokeMethod(f.leftPane, "focusView");
            QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.leftPane);
            QCOMPARE(f.sidebar->property("targetFileOps").value<QObject *>(), leftOps);
        }
    }
};

QTEST_MAIN(PlacesDisksTests)
#include "test_places_disks.moc"
