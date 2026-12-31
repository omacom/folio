#include "test_helpers.h"

#include <QClipboard>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>

#include <sys/resource.h>
#include <sys/stat.h>
#include <thread>

// The names of a list of maps, for comparing.
static QStringList namesOf(const QVariantList &list)
{
    QStringList names;
    for (const QVariant &v : list)
        names << v.toMap().value("name").toString();
    return names;
}

// One of the bundled plugins, read with PATH as it is.
static Plugins::Manifest bundledPlugin(const QString &id)
{
    for (const auto &m : Plugins::read({bundled()}, "en"))
        if (m.id == id)
            return m;
    return {};
}

// Runs a bundled plugin's command with PATH at `bin` and HOME at `home`.
static Plugins::Run runBundled(const Plugins::Manifest &plugin, const QStringList &command, const QString &bin,
                               const QString &home, const QHash<QString, QString> &more = {})
{
    QProcessEnvironment env;
    env.insert("PATH", bin);
    env.insert("HOME", home);
    env.insert("FOLIO_PLUGIN_DIR", plugin.dir);
    env.insert("FOLIO_LANGUAGE", "en");
    for (auto it = more.begin(); it != more.end(); ++it)
        env.insert(it.key(), it.value());
    return Plugins::execute(plugin, command, env, 5000);
}

class PluginsTests : public FolioTestBase {
    Q_OBJECT

private slots:
    void pluginsReadTheirManifests()
    {
        QString error;
        const auto manifest = Plugins::parseManifest(R"({
            "folio": 1, "requires": ["tailscale"], "someday": true,
            "poll": {"command": ["./machines", "--all"], "every": 2},
            "section": {"title": "Tailnet", "rows": "opened", "limit": 3},
            "view": {"title": "Tailnet", "label": "Machines", "icon": "tailnet", "empty": "No machines are online"},
            "actions": [{"id": "taildrop", "label": "Taildrop", "menu": "share", "to": "items", "files": true,
                         "command": ["./send"], "busy": "Sending to %1…"},
                        {"id": "link", "label": "Link", "command": ["./link"], "under": ["~/Dropbox/"],
                         "types": ["image/png", "application/pdf"], "single": true, "detach": true}],
            "details": {"command": ["./status"], "under": ["~/Dropbox/"], "types": ["text/plain"]}})", &error);
        QVERIFY2(manifest, qPrintable(error));
        QCOMPARE(manifest->required, QStringList({"tailscale"}));
        QCOMPARE(manifest->poll, QStringList({"./machines", "--all"}));
        // Polling more often than every 5 seconds isn't allowed.
        QCOMPARE(manifest->every, 5);
        QVERIFY(manifest->section && manifest->opened);
        QCOMPARE(manifest->sectionTitle, QString("Tailnet"));
        QCOMPARE(manifest->limit, 3);
        QVERIFY(manifest->view);
        QCOMPARE(manifest->viewLabel, QString("Machines"));
        QCOMPARE(manifest->viewEmpty, QString("No machines are online"));
        QCOMPARE(manifest->actions.size(), 2);
        QVERIFY(manifest->actions[0].share && manifest->actions[0].toItems && manifest->actions[0].files);
        QVERIFY(!manifest->actions[0].single);
        QCOMPARE(manifest->actions[0].busy, QString("Sending to %1…"));
        // An action is in the menu itself unless it says Share.
        QVERIFY(!manifest->actions[1].share);
        QCOMPARE(manifest->actions[1].under, QStringList({"~/Dropbox/"}));
        QCOMPARE(manifest->actions[1].types, QStringList({"image/png", "application/pdf"}));
        QVERIFY(manifest->actions[1].single && manifest->actions[1].detach);
        QCOMPARE(manifest->details, QStringList({"./status"}));
        QCOMPARE(manifest->detailsUnder, QStringList({"~/Dropbox/"}));
        QCOMPARE(manifest->detailsTypes, QStringList({"text/plain"}));

        // Nor less often than once a day, which a timer can still count.
        QCOMPARE(Plugins::parseManifest(R"({"folio": 1, "poll": {"command": ["./x"], "every": 5000000}})", &error)->every,
                 86400);

        // The defaults: polled every 15 seconds, every item in the section.
        const auto plain = Plugins::parseManifest(R"({"folio": 1, "poll": {"command": ["./x"]}, "section": {"title": "X"}})", &error);
        QVERIFY(plain);
        QCOMPARE(plain->every, 15);
        QVERIFY(!plain->opened);
        QCOMPARE(plain->limit, 6);

        // What can't be followed is refused, saying why.
        for (const char *broken : {"not json", "[]", R"({"requires": []})", R"({"folio": 2})",
                                   R"({"folio": 1, "poll": {"command": []}})",
                                   R"({"folio": 1, "poll": {"command": "./x"}})",
                                   R"({"folio": 1, "requires": "tailscale"})",
                                   R"({"folio": 1, "section": {"title": "X", "rows": "opened"}})",
                                   R"({"folio": 1, "section": {"rows": "all"}})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A"}]})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A", "command": ["x"]},
                                                               {"id": "a", "label": "B", "command": ["y"]}]})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A", "command": ["x"], "menu": "top"}]})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A", "command": ["x"], "types": "image/png"}]})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A", "command": ["x"], "to": "items", "targets": [{"id": "t", "name": "T"}]}]})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A", "command": ["x"], "targets": "t"}]})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A", "command": ["x"], "targets": []}]})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A", "command": ["x"], "targets": ["t"]}]})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A", "command": ["x"], "targets": [{"id": "t"}]}]})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A", "command": ["x"], "targets": [{"name": "T"}]}]})",
                                   R"({"folio": 1, "actions": [{"id": "a", "label": "A", "command": ["x"], "targets": [{"id": "t", "name": "T"}, {"id": "t", "name": "U"}]}]})",
                                   R"({"folio": 1, "actions": {"id": "a", "label": "A", "command": ["x"]}})",
                                   R"({"folio": 1, "details": {"under": ["~/Dropbox/"]}})",
                                   R"({"folio": 1, "details": {"command": ["./x"], "types": [""]}})"}) {
            error.clear();
            QVERIFY2(!Plugins::parseManifest(broken, &error), broken);
            QVERIFY2(!error.isEmpty(), broken);
        }
    }

    void pluginsSkipWhatCantRun()
    {
        QTemporaryDir folder;
        writePlugin(folder.path(), "good", R"({"folio": 1})");
        writePlugin(folder.path(), "broken", "{");
        writePlugin(folder.path(), "needs-more", R"({"folio": 1, "requires": ["folio-no-such-program"]})");
        // Only lowercase letters, digits and dashes make an id.
        writePlugin(folder.path(), "Not_An_Id", R"({"folio": 1})");
        QDir(folder.path()).mkpath("no-manifest");
        // A folder anyone may write to could hold anyone's commands.
        writePlugin(folder.path(), "open-to-all", R"({"folio": 1})");
        QFile::setPermissions(folder.filePath("open-to-all"), QFile::permissions(folder.filePath("open-to-all"))
                                                                  | QFileDevice::WriteOther);
        // Nor could one a group may write to, or whose manifest others may
        // change.
        writePlugin(folder.path(), "open-to-group", R"({"folio": 1})");
        QFile::setPermissions(folder.filePath("open-to-group"), QFile::permissions(folder.filePath("open-to-group"))
                                                                    | QFileDevice::WriteGroup);
        writePlugin(folder.path(), "open-manifest", R"({"folio": 1})");
        QFile::setPermissions(folder.filePath("open-manifest/manifest.json"),
                              QFile::permissions(folder.filePath("open-manifest/manifest.json")) | QFileDevice::WriteGroup);
        QStringList ids;
        for (const auto &m : Plugins::read({folder.path(), folder.filePath("missing")}, "en"))
            ids << m.id;
        QCOMPARE(ids, QStringList({"good"}));
    }

    void pluginCommandsOthersMayChangeArentRun()
    {
        QTemporaryDir folder;
        writePlugin(folder.path(), "shared", R"({"folio": 1})",
                    {{"mine", "#!/bin/sh\necho '{}'\n"}, {"theirs", "#!/bin/sh\necho '{}'\n"},
                     {"bin/inside", "#!/bin/sh\necho '{}'\n"}});
        const auto plugin = Plugins::read({folder.path()}, "en").value(0);
        QCOMPARE(plugin.id, QString("shared"));
        const auto env = QProcessEnvironment::systemEnvironment();
        QVERIFY(Plugins::execute(plugin, {"./mine"}, env, 5000).ok());
        QVERIFY(Plugins::execute(plugin, {"bin/inside"}, env, 5000).ok());
        // A program a group may change, one in a folder a group may change,
        // or one outside the plugin's folder isn't run.
        QFile::setPermissions(folder.filePath("shared/theirs"),
                              QFile::permissions(folder.filePath("shared/theirs")) | QFileDevice::WriteGroup);
        QFile::setPermissions(folder.filePath("shared/bin"),
                              QFile::permissions(folder.filePath("shared/bin")) | QFileDevice::WriteGroup);
        QVERIFY(!Plugins::execute(plugin, {"./theirs"}, env, 5000).started);
        QVERIFY(!Plugins::execute(plugin, {"bin/inside"}, env, 5000).started);
        QFile outside(folder.filePath("outside"));
        QVERIFY(outside.open(QIODevice::WriteOnly));
        outside.write("#!/bin/sh\necho '{}'\n");
        outside.close();
        outside.setPermissions(outside.permissions() | QFileDevice::ExeOwner);
        QVERIFY(!Plugins::execute(plugin, {"../outside"}, env, 5000).started);
    }

    void pluginsOfTheUserReplacePackagedOnes()
    {
        QTemporaryDir packaged, user;
        writePlugin(packaged.path(), "dropbox", R"({"folio": 1, "section": {"title": "Packaged"}})");
        writePlugin(packaged.path(), "tailscale", R"({"folio": 1})");
        writePlugin(user.path(), "dropbox", R"({"folio": 1, "section": {"title": "Mine"}})");
        const auto plugins = Plugins::read({packaged.path(), user.path()}, "en");
        QCOMPARE(plugins.size(), 2);
        QCOMPARE(plugins[0].id, QString("dropbox"));
        QCOMPARE(plugins[0].sectionTitle, QString("Mine"));
        QCOMPARE(plugins[0].dir, user.filePath("dropbox"));
        QCOMPARE(plugins[1].dir, packaged.filePath("tailscale"));
    }

    void pluginFoldersAreAbsolute()
    {
        // A relative folder (FOLIO_PLUGINS_PATH=plugins) is made absolute
        // once: commands run in their plugin's folder, so it would otherwise
        // be resolved twice.
        QTemporaryDir parent;
        QDir(parent.path()).mkpath("rel");
        writePlugin(parent.filePath("rel"), "demo", R"({"folio": 1})");
        const QString before = QDir::currentPath();
        QDir::setCurrent(parent.path());
        const auto plugins = Plugins::read({"rel"}, "en");
        QDir::setCurrent(before);
        QCOMPARE(plugins.size(), 1);
        QCOMPARE(plugins[0].dir, parent.filePath("rel/demo"));
    }

    void pluginCommandsRunInTheirFolderAndEndWhole()
    {
        QTemporaryDir folder;
        writePlugin(folder.path(), "slow", R"({"folio": 1})",
                    {{"where", "#!/bin/sh\necho \"{\\\"dir\\\": \\\"$PWD\\\", \\\"plugin\\\": \\\"$FOLIO_PLUGIN_DIR\\\", "
                               "\\\"language\\\": \\\"$FOLIO_LANGUAGE\\\", \\\"args\\\": \\\"$*\\\"}\"\n"
                               "echo 'first' >&2\necho 'last words' >&2\nread line && echo stdin >&2\nexit 3\n"},
                     {"hang", "#!/bin/sh\nsleep 30 &\necho $! > \"$1\"\nwait\n"},
                     {"leave", "#!/bin/sh\nsleep 30 >/dev/null 2>&1 &\necho $! > \"$1\"\n"}});
        const auto plugins = Plugins::read({folder.path()}, "da");
        QCOMPARE(plugins.size(), 1);
        const auto &plugin = plugins[0];
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("FOLIO_PLUGIN_DIR", plugin.dir);
        env.insert("FOLIO_LANGUAGE", "da");

        // In the plugin's folder, with its arguments intact and nothing on
        // standard input; standard error's last line is kept.
        const Plugins::Run run = Plugins::execute(plugin, {"./where", "a b"}, env, 5000);
        QVERIFY(run.started);
        QCOMPARE(run.code, 3);
        QVERIFY(!run.ok());
        const QJsonObject said = QJsonDocument::fromJson(run.out).object();
        QCOMPARE(QFileInfo(said.value("dir").toString()).canonicalFilePath(), QFileInfo(plugin.dir).canonicalFilePath());
        QCOMPARE(said.value("plugin").toString(), plugin.dir);
        QCOMPARE(said.value("language").toString(), QString("da"));
        QCOMPARE(said.value("args").toString(), QString("a b"));
        QCOMPARE(run.lastError, QString("last words"));

        // One that takes too long is ended, and so is what it started.
        const QString pidFile = folder.filePath("child");
        QElapsedTimer clock;
        clock.start();
        const Plugins::Run hung = Plugins::execute(plugin, {"./hang", pidFile}, env, 300);
        QVERIFY(hung.timedOut);
        QVERIFY(!hung.ok());
        QVERIFY(clock.elapsed() < 3000);
        QFile file(pidFile);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const pid_t child = file.readAll().trimmed().toInt();
        QVERIFY(child > 0);
        QTRY_VERIFY(ended(child));

        // One that finishes takes what it left running with it.
        const Plugins::Run left = Plugins::execute(plugin, {"./leave", pidFile}, env, 5000);
        QVERIFY(left.ok());
        QFile leftFile(pidFile);
        QVERIFY(leftFile.open(QIODevice::ReadOnly));
        const pid_t helper = leftFile.readAll().trimmed().toInt();
        QVERIFY(helper > 0 && helper != child);
        QTRY_VERIFY(ended(helper));

        // A program that isn't there never starts.
        QVERIFY(!Plugins::execute(plugin, {"folio-no-such-program"}, env, 1000).started);
    }

    void pluginCommandsThatFloodAreHeldToLittleMemory()
    {
        QTemporaryDir folder;
        writePlugin(folder.path(), "floods", R"({"folio": 1})");
        const auto plugin = Plugins::read({folder.path()}, "en").value(0);
        const auto env = QProcessEnvironment::systemEnvironment();
        auto peak = [] {
            rusage usage;
            getrusage(RUSAGE_SELF, &usage);
            return usage.ru_maxrss / 1024;
        };
        const long before = peak();

        // Standard output is ended soon after the limit, not read on.
        const Plugins::Run out = Plugins::execute(plugin, {"sh", "-c", "exec cat /dev/zero"}, env, 5000);
        QVERIFY(out.tooLong && !out.ok());
        QVERIFY(out.out.size() < 2 * Plugins::maxOutput);

        // Standard error without line breaks is cut into lines of its own,
        // not gathered up for as long as the command runs.
        const Plugins::Run err = Plugins::execute(plugin, {"sh", "-c", "exec cat /dev/zero >&2"}, env, 1000);
        QVERIFY(err.timedOut);
        QVERIFY(err.lastError.size() <= 1000);
        QVERIFY2(peak() - before < 100, qPrintable(QString("grew by %1 MB").arg(peak() - before)));
    }

    void pluginIconsTakeTheThemesColor()
    {
        QTemporaryDir folder;
        const QString svg = folder.filePath("mark.svg");
        QFile file(svg);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24'><path fill='#00ff00' d='M0 0h12v24H0z'/></svg>");
        file.close();
        PluginIconProvider provider;
        QSize size;
        const QImage image = provider.requestImage("ff0000/" + QUrl::toPercentEncoding(svg), &size, QSize(24, 24));
        QCOMPARE(size, QSize(24, 24));
        // Drawn in the color asked for, whatever color the SVG has, and
        // clear where the SVG draws nothing.
        QCOMPARE(image.pixelColor(4, 12), QColor(255, 0, 0));
        QCOMPARE(image.pixelColor(20, 12).alpha(), 0);
        // A file that can't be read is an empty square, not an error.
        QCOMPARE(provider.requestImage("ff0000/%2Fnowhere.svg", nullptr, QSize(24, 24)).pixelColor(4, 12).alpha(), 0);
    }

    void pluginOutputIsReadOrRefused()
    {
        const auto output = Plugins::parseOutput(R"({
            "items": [{"id": "studio.example.ts.net", "name": "studio", "icon": "peer", "subtitle": "Linux",
                       "details": [ ["Host", "studio.example.ts.net"] ], "open": {"mount": "sftp:\/\/studio.example.ts.net\/"}},
                      {"id": "no-name"}, {"name": "no id"},
                      {"id": "studio.example.ts.net", "name": "twice"}],
            "places": [{"path": "~/Dropbox", "icon": "dropbox.svg", "status": "syncing", "tone": "warning"}, {"status": "no path"}],
            "actions": ["link"]})");
        QVERIFY(output);
        // Items without an id or a name, or with an id already listed, are left out.
        QCOMPARE(output->items.size(), 1);
        QCOMPARE(output->items[0].name, QString("studio"));
        QCOMPARE(output->items[0].open.value("mount").toString(), QString("sftp://studio.example.ts.net/"));
        QCOMPARE(output->places.size(), 1);
        QCOMPARE(output->places[0].tone, QString("warning"));
        QCOMPARE(output->actions, std::optional<QStringList>(QStringList{"link"}));
        QVERIFY(!Plugins::parseOutput("{}")->actions);
        QVERIFY(!Plugins::parseOutput("garbage"));
        QVERIFY(!Plugins::parseOutput("[1, 2]"));
        QVERIFY(!Plugins::parseOutput(""));
    }

    void pluginsTranslateWithTheirOwnCatalog()
    {
        QTemporaryDir folder;
        writePlugin(folder.path(), "servers", R"({"folio": 1})",
                    {{"i18n/pt.json", R"({"Servers": "Servidores", "Sending to %1 failed: %2": "Falha ao enviar para %1: %2"})"},
                     {"i18n/pt-BR.json", R"({"Servers": "Servidores BR"})"}});
        const auto plugin = Plugins::read({folder.path()}, "pt-BR").value(0);
        // The regional catalog first, then the base language's, then English.
        QCOMPARE(Plugins::text(plugin, QJsonValue("Servers")), QString("Servidores BR"));
        QCOMPARE(Plugins::text(plugin, QJsonValue("Upload")), QString("Upload"));
        // A template's values are filled in as they are, even ones that
        // look like a template's places.
        QCOMPARE(Plugins::text(plugin, QJsonArray{"Sending to %1 failed: %2", "studio", "no %1 here"}),
                 QString("Falha ao enviar para studio: no %1 here"));
        QCOMPARE(Plugins::text(plugin, QJsonArray{"%1 of %2", 3, 7}), QString("3 of 7"));
    }

    void pluginsFillTheirSectionMarksAndView()
    {
        QTemporaryDir folder, home;
        // Text the plugin prints is translated as it's shown, so a change
        // of language needs no new poll.
        writePlugin(folder.path(), "servers", R"({"folio": 1,
            "poll": {"command": ["./servers"]},
            "section": {"title": "Servers"},
            "view": {"title": "All servers", "label": "Everything", "icon": "server.svg", "empty": "No servers"}})",
                    {{"servers", "#!/bin/sh\necho poll >> polls\ncat <<EOF\n"
                                 "{\"items\": [{\"id\": \"b\", \"name\": \"beta\", \"icon\": \"server.svg\", \"subtitle\": \"SFTP\","
                                 " \"details\": [[\"Address\", \"sftp://beta/\"]], \"open\": {\"path\": \"" + home.path().toUtf8() + "\"}},"
                                 " {\"id\": \"a\", \"name\": \"alpha\", \"icon\": \"missing.svg\", \"open\": {\"mount\": \"sftp://alpha/\"}}],"
                                 " \"places\": [{\"path\": \"" + home.path().toUtf8() + "/Dropbox\", \"icon\": \"server.svg\", \"status\": [\"%1 left\", 3], \"tone\": \"warning\"}]}\n"
                                 "EOF\n"},
                     {"server.svg", "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24'><path d='M4 4h16v16H4z'/></svg>"},
                     {"i18n/da.json", R"({"Servers": "Servere", "Everything": "Alle", "Address": "Adresse", "%1 left": "%1 tilbage"})"}});
        // One that hangs and one that prints garbage don't hold up the
        // others, and show nothing.
        writePlugin(folder.path(), "hangs", R"({"folio": 1, "poll": {"command": ["sleep", "60"]}, "section": {"title": "Hangs"}})");
        writePlugin(folder.path(), "garbage", R"({"folio": 1, "poll": {"command": ["./poll"]}, "section": {"title": "Garbage"}})",
                    {{"poll", "#!/bin/sh\necho 'not json'\n"}});

        Plugins plugins("da", {folder.path()}, home.filePath("folio.conf"));
        QTRY_COMPARE(plugins.sections().size(), 1);
        const QVariantMap section = plugins.sections().at(0).toMap();
        QCOMPARE(section.value("id").toString(), QString("servers"));
        QCOMPARE(section.value("title").toString(), QString("Servere"));
        // Every item, in the plugin's order, then the view's row with how
        // many there are.
        const QVariantList rows = section.value("rows").toList();
        QCOMPARE(namesOf(rows), QStringList({"beta", "alpha"}));
        QCOMPARE(rows[0].toMap().value("path").toString(), QString("plugin:servers/b"));
        QCOMPARE(rows[0].toMap().value("icon").toString(), folder.filePath("servers/server.svg"));
        QCOMPARE(rows[1].toMap().value("icon").toString(), QString("file"));
        // A local folder takes drops and is lit while you're in it; a mount
        // is lit inside GVfs's folder for it.
        QCOMPARE(rows[0].toMap().value("folder").toString(), home.path());
        QCOMPARE(rows[0].toMap().value("root").toString(), home.path());
        QVERIFY(rows[1].toMap().value("root").toString().endsWith("/gvfs/sftp:host=alpha"));
        QVERIFY(!rows[0].toMap().value("forgettable").toBool());
        const QVariantMap viewRow = section.value("view").toMap();
        QCOMPARE(viewRow.value("name").toString(), QString("Alle"));
        QCOMPARE(viewRow.value("path").toString(), QString("plugin:servers"));
        QCOMPARE(viewRow.value("count").toInt(), 2);

        const QVariantMap mark = plugins.marks().value(home.path() + "/Dropbox").toMap();
        QCOMPARE(mark.value("status").toString(), QString("3 tilbage"));
        QCOMPARE(mark.value("tone").toString(), QString("warning"));
        QCOMPARE(mark.value("icon").toString(), folder.filePath("servers/server.svg"));

        QVERIFY(plugins.hasView("plugin:servers"));
        QVERIFY(!plugins.hasView("plugin:hangs"));
        const QVariantMap view = plugins.views().value("plugin:servers").toMap();
        QCOMPARE(view.value("title").toString(), QString("All servers"));
        QCOMPARE(view.value("empty").toString(), QString("No servers"));
        const QVariantMap beta = view.value("items").toList().at(0).toMap();
        QCOMPARE(beta.value("subtitle").toString(), QString("SFTP"));
        QCOMPARE(beta.value("details").toList().at(0).toList(), QVariantList({"Adresse", "sftp://beta/"}));
        QCOMPARE(plugins.item("plugin:servers/a")->name, QString("alpha"));
        QVERIFY(!plugins.item("plugin:servers/nope"));
        QCOMPARE(plugins.nameForMount(rows[1].toMap().value("root").toString()), QString("alpha"));

        // Switching language changes the text without polling again.
        QFile polls(folder.filePath("servers/polls"));
        QVERIFY(polls.open(QIODevice::ReadOnly));
        const QByteArray before = polls.readAll();
        polls.close();
        QSignalSpy changed(&plugins, &Plugins::changed);
        plugins.setLanguage("en");
        QTRY_COMPARE(plugins.sections().value(0).toMap().value("title").toString(), QString("Servers"));
        QVERIFY(polls.open(QIODevice::ReadOnly));
        QCOMPARE(polls.readAll(), before);
    }

    void pluginSectionsRememberOpenedItems()
    {
        QTemporaryDir folder, home;
        QByteArray items = "{\"items\": [";
        for (int i = 0; i < 10; ++i)
            items += QByteArray(i ? "," : "") + "{\"id\": \"m" + QByteArray::number(i) + "\", \"name\": \"machine" + QByteArray::number(i) + "\"}";
        items += "]}";
        writePlugin(folder.path(), "tailscale", R"({"folio": 1, "poll": {"command": ["./machines"]},
            "section": {"title": "Tailnet", "rows": "opened"}, "view": {"title": "Tailnet", "label": "Machines"}})",
                    {{"machines", "#!/bin/sh\ncat <<'EOF'\n" + items + "\nEOF\n"}});
        // What older versions remembered of the tailnet carries over.
        const QString conf = home.filePath("folio.conf");
        {
            QSettings settings(conf, QSettings::IniFormat);
            settings.beginWriteArray("opened-machines", 2);
            settings.setArrayIndex(0);
            settings.setValue("host", "m3");
            settings.setValue("when", "2026-11-01T10:00:00");
            settings.setArrayIndex(1);
            settings.setValue("host", "gone");
            settings.setValue("when", "2026-11-01T09:00:00");
            settings.endArray();
        }
        Plugins plugins("en", {folder.path()}, conf);
        QCOMPARE(plugins.opened("tailscale"), QStringList({"m3", "gone"}));
        QVERIFY(!QSettings(conf, QSettings::IniFormat).contains("opened-machines/size"));

        // Only the opened ones that are among the items show, most recent
        // first, each with a ✕, then the row for the view.
        auto rows = [&] { return plugins.sections().value(0).toMap().value("rows").toList(); };
        QTRY_COMPARE(namesOf(rows()), QStringList({"machine3"}));
        QVERIFY(rows()[0].toMap().value("forgettable").toBool());
        QCOMPARE(plugins.sections().value(0).toMap().value("view").toMap().value("count").toInt(), 10);
        plugins.remember("plugin:tailscale/m1");
        plugins.remember("plugin:tailscale/m3");
        QCOMPARE(namesOf(rows()), QStringList({"machine3", "machine1"}));
        // A handful at most.
        for (int i = 0; i < 10; ++i)
            plugins.remember(QString("plugin:tailscale/m%1").arg(i));
        QCOMPARE(namesOf(rows()), QStringList({"machine9", "machine8", "machine7", "machine6", "machine5", "machine4"}));
        plugins.forget("tailscale", "m9");
        QCOMPARE(namesOf(rows()).first(), QString("machine8"));
        // Kept in the settings, the 20 most recent.
        for (int i = 0; i < 25; ++i)
            plugins.remember(QString("plugin:tailscale/x%1").arg(i));
        QCOMPARE(plugins.opened("tailscale").size(), 20);
        QCOMPARE(Plugins("en", {folder.filePath("none")}, conf).opened("tailscale").first(), QString("x24"));
        QCOMPARE(rows().size(), 0);

        // When the plugin goes away, its section goes but its ids stay.
        plugins.remember("plugin:tailscale/m2");
        QFile::remove(folder.filePath("tailscale/manifest.json"));
        plugins.refresh();
        QTRY_COMPARE(plugins.sections().size(), 0);
        QCOMPARE(plugins.opened("tailscale").first(), QString("m2"));
    }

    void pluginActionsUnderShareFollowTheirConditions()
    {
        QTemporaryDir folder, files;
        QDir(files.path()).mkpath("Dropbox/folder");
        write(files.filePath("Dropbox/a.txt"), "a");
        write(files.filePath("Dropbox/b.txt"), "b");
        write(files.filePath("c.txt"), "c");
        const QString under = files.path() + "/Dropbox/";
        writePlugin(folder.path(), "zeta", R"({"folio": 1, "poll": {"command": ["./poll"]},
            "actions": [{"id": "send", "label": "Send", "menu": "share", "to": "items", "files": true, "command": ["./send"], "busy": "Sending to %1…"}]})",
                    {{"poll", "#!/bin/sh\necho '{\"items\": [{\"id\": \"s.example\", \"name\": \"studio\"}]}'\n"},
                     {"send", "#!/bin/sh\nprintf '%s|' \"$FOLIO_TARGET\" \"$FOLIO_TARGET_NAME\" \"$@\" > sent\n"
                              "echo '{\"notice\": [\"Sent to %1.\", \"'\"$FOLIO_TARGET_NAME\"'\"]}'\n"}});
        writePlugin(folder.path(), "alpha", "{\"folio\": 1, \"poll\": {\"command\": [\"./poll\"]}, \"actions\": ["
                                            "{\"id\": \"link\", \"label\": \"Link\", \"menu\": \"share\", \"under\": [\"" + under.toUtf8() + "\"], \"single\": true, \"command\": [\"./link\"]},"
                                            "{\"id\": \"off\", \"label\": \"Off\", \"menu\": \"share\", \"command\": [\"./link\"]}]}",
                    {{"poll", "#!/bin/sh\necho '{\"actions\": [\"link\"]}'\n"},
                     {"link", "#!/bin/sh\necho \"no link for $1\" >&2\nexit 1\n"}});
        writePlugin(folder.path(), "beta", R"({"folio": 1, "actions": [{"id": "copy", "label": "Copy It", "menu": "share", "command": ["./copy"]}]})",
                    {{"copy", "#!/bin/sh\necho '{\"copy\": \"https://example.com/x\", \"error\": [\"%1 is too big\", \"x\"]}'\n"}});

        Plugins plugins("en", {folder.path()}, files.filePath("folio.conf"));
        auto labels = [&](const QStringList &paths) {
            QStringList list;
            for (const QVariant &v : plugins.actionsFor(paths))
                list << v.toMap().value("label").toString();
            return list;
        };
        // Entries wait for their plugin's poll, and only those it names show.
        QTRY_COMPARE(labels({files.filePath("Dropbox/a.txt")}), QStringList({"Link", "Copy It", "Send"}));
        // Plain entries first, by plugin id, then submenus with their targets.
        const QVariantMap send = plugins.actionsFor({files.filePath("c.txt")}).last().toMap();
        QCOMPARE(send.value("targets").toList().at(0).toMap().value("name").toString(), QString("studio"));
        QCOMPARE(labels({files.filePath("c.txt")}), QStringList({"Copy It", "Send"}));
        QCOMPARE(labels({files.filePath("Dropbox/a.txt"), files.filePath("Dropbox/b.txt")}), QStringList({"Copy It", "Send"}));
        QCOMPARE(labels({files.filePath("Dropbox/folder")}), QStringList({"Link", "Copy It"}));
        QCOMPARE(labels({files.path() + "/Dropbox"}), QStringList({"Copy It"}));

        // An entry gets the paths as arguments and the target in its
        // environment, and says what to do when it's done.
        std::optional<Plugins::Result> result;
        const QString busy = plugins.perform("zeta", "send", {files.filePath("c.txt"), files.filePath("Dropbox/a.txt")},
                                           "s.example", [&](const Plugins::Result &r) { result = r; });
        QCOMPARE(busy, QString("Sending to studio…"));
        QTRY_VERIFY(result);
        QCOMPARE(result->notice, QString("Sent to studio."));
        QVERIFY(result->error.isEmpty());
        QFile sent(folder.filePath("zeta/sent"));
        QVERIFY(sent.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(sent.readAll()),
                 "s.example|studio|" + files.filePath("c.txt") + "|" + files.filePath("Dropbox/a.txt") + "|");

        // A failure without an error of its own shows its last word on
        // standard error after the entry's label.
        result.reset();
        plugins.perform("alpha", "link", {files.filePath("Dropbox/a.txt")}, {}, [&](const Plugins::Result &r) { result = r; });
        QTRY_VERIFY(result);
        QCOMPARE(result->error, "Link: no link for " + files.filePath("Dropbox/a.txt"));
        // An error printed is a failure even with a zero exit, and a
        // failure does nothing else it asks.
        result.reset();
        plugins.perform("beta", "copy", {files.filePath("c.txt")}, {}, [&](const Plugins::Result &r) { result = r; });
        QTRY_VERIFY(result);
        QCOMPARE(result->error, QString("x is too big"));
        QCOMPARE(result->copy, QString());
    }

    void pluginActionsFollowTheirTypesAndMenus()
    {
        QTemporaryDir folder, files;
        QDir(files.path()).mkpath("repo/sub");
        for (const char *name : {"repo/a.txt", "repo/main.c", "repo/photo.png", "repo/report.pdf", "elsewhere.txt"})
            write(files.filePath(name), "x");
        const QByteArray repo = files.filePath("repo").toUtf8() + "/";
        writePlugin(folder.path(), "git", "{\"folio\": 1, \"actions\": ["
            "{\"id\": \"link\", \"label\": \"Copy Git Link\", \"under\": [\"" + repo + "\"], \"types\": [\"text/plain\"],"
            " \"single\": true, \"command\": [\"./link\"]},"
            "{\"id\": \"thumb\", \"label\": \"Make Thumbnail\", \"types\": [\"image/*\", \"application/pdf\"], \"files\": true,"
            " \"command\": [\"./link\"]},"
            "{\"id\": \"mail\", \"label\": \"Mail\", \"menu\": \"share\", \"command\": [\"./link\"]}]}",
                    {{"link", "#!/bin/sh\necho \"{\\\"copy\\\": \\\"https://git.example.com/$(basename \"$1\")\\\"}\"\n"}});
        writePlugin(folder.path(), "hosts", R"({"folio": 1, "poll": {"command": ["./poll"], "every": 86400},
            "actions": [{"id": "copy", "label": "Copy To", "to": "items", "command": ["./link"]}]})",
                    {{"poll", "#!/bin/sh\necho '{\"items\": [{\"id\": \"nas\", \"name\": \"nas\"}]}'\n"}});

        Plugins plugins("en", {folder.path()}, files.filePath("folio.conf"));
        // Each as menu:label, in the order they come.
        auto actions = [&](const QStringList &names) {
            QStringList paths, list;
            for (const QString &name : names)
                paths << files.filePath(name);
            for (const QVariant &v : plugins.actionsFor(paths))
                list << v.toMap().value("menu").toString() + ":" + v.toMap().value("label").toString();
            return list;
        };
        // Plain entries first, by plugin id, then submenus, wherever they go.
        QTRY_COMPARE(actions({"repo/a.txt"}), QStringList({"main:Copy Git Link", "share:Mail", "main:Copy To"}));
        // A type takes the types that are kinds of it: C is plain text.
        QCOMPARE(actions({"repo/main.c"}), QStringList({"main:Copy Git Link", "share:Mail", "main:Copy To"}));
        QCOMPARE(actions({"elsewhere.txt"}), QStringList({"share:Mail", "main:Copy To"}));
        QCOMPARE(actions({"repo/photo.png"}), QStringList({"main:Make Thumbnail", "share:Mail", "main:Copy To"}));
        QCOMPARE(actions({"repo/photo.png", "repo/report.pdf"}), QStringList({"main:Make Thumbnail", "share:Mail", "main:Copy To"}));
        // Every item has to fit, and a folder is of no type but its own.
        QCOMPARE(actions({"repo/photo.png", "repo/a.txt"}), QStringList({"share:Mail", "main:Copy To"}));
        QCOMPARE(actions({"repo/sub"}), QStringList({"share:Mail", "main:Copy To"}));

        // One in the menu itself runs as one under Share does.
        std::optional<Plugins::Result> result;
        plugins.perform("git", "link", {files.filePath("repo/a.txt")}, {}, [&](const Plugins::Result &r) { result = r; });
        QTRY_VERIFY(result);
        QCOMPARE(result->copy, QString("https://git.example.com/a.txt"));
    }

    void pluginDetailsAreAskedForOnceAndKept()
    {
        QTemporaryDir folder, files;
        for (const char *name : {"a.txt", "b.txt", "photo.png", "slow.txt", "broken.txt", "late.txt"})
            write(files.filePath(name), "x");
        writePlugin(folder.path(), "notes", "{\"folio\": 1, \"details\": {\"command\": [\"./describe\"], \"under\": [\""
                                                + files.path().toUtf8() + "/\"], \"types\": [\"text/*\"]}}",
                    {{"describe", "#!/bin/sh\necho \"$1\" >> asked\ncase \"$1\" in\n"
                                  "  *slow*) exec sleep 5 ;;\n  *broken*) echo 'not json' ;;\n"
                                  "  *late*) sleep 1; echo '[[\"Late\", \"yes\"]]' ;;\n"
                                  "  *) echo '[[\"Lines\", 3], [\"Kind\", \"Lines\"], \"not a row\"]' ;;\nesac\n"},
                     {"i18n/da.json", R"({"Lines": "Linjer"})"}});
        writePlugin(folder.path(), "alpha", R"({"folio": 1, "details": {"command": ["./describe"]}})",
                    {{"describe", "#!/bin/sh\necho '[[\"First\", \"yes\"]]'\n"}});
        Plugins plugins("da", {folder.path()}, files.filePath("folio.conf"));
        QSignalSpy read(&plugins, &Plugins::detailsChanged);
        QVERIFY(read.wait(5000));
        auto asked = [&] {
            QFile file(folder.filePath("notes/asked"));
            return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts)
                                                  : QStringList();
        };
        const QDateTime when = QFileInfo(files.filePath("a.txt")).lastModified();
        int answered = 0;
        auto describe = [&](const QString &name, const QString &mime, const QDateTime &modified, bool wanted = true) {
            plugins.describe(files.filePath(name), mime, modified, [wanted] { return wanted; }, [&] { ++answered; });
        };

        // Nothing's known until the commands answer, each with the path,
        // and then their rows show in plugin id order: labels translated,
        // values as they are, and what isn't a row left out.
        describe("a.txt", "text/plain", when);
        QVERIFY(plugins.details(files.filePath("a.txt"), when).isEmpty());
        QTRY_COMPARE(answered, 2);
        const QVariantList rows{QVariantList{"First", "yes"}, QVariantList{"Linjer", "3"}, QVariantList{"Kind", "Lines"}};
        QCOMPARE(plugins.details(files.filePath("a.txt"), when), rows);
        QCOMPARE(asked(), QStringList({files.filePath("a.txt")}));

        // Coming back to it runs nothing; once it's changed, it's asked again.
        describe("a.txt", "text/plain", when);
        // Negative invariant: cached entry must not spawn another command.
        QTest::qWait(300);
        QCOMPARE(answered, 2);
        describe("a.txt", "text/plain", when.addSecs(1));
        QTRY_COMPARE(answered, 4);
        QCOMPARE(asked().size(), 2);

        // A command is only run for what its manifest says: of its types,
        // inside its folders.
        describe("photo.png", "image/png", when);
        QTRY_COMPARE(answered, 5);
        QCOMPARE(plugins.details(files.filePath("photo.png"), when), QVariantList({QVariantList{"First", "yes"}}));
        QCOMPARE(asked().size(), 2);

        // One the selection has moved on from before its turn isn't run.
        describe("b.txt", "text/plain", when, false);
        // Negative invariant: unwanted item must not run or invoke the callback.
        QTest::qWait(300);
        QCOMPARE(answered, 5);
        QCOMPARE(asked().size(), 2);

        // One that takes too long is ended, and one that prints nonsense
        // has no rows; the other plugins' rows still show.
        QElapsedTimer clock;
        clock.start();
        describe("slow.txt", "text/plain", when);
        describe("broken.txt", "text/plain", when);
        QTRY_COMPARE_WITH_TIMEOUT(answered, 9, 4000);
        QVERIFY(clock.elapsed() < 4000);
        QCOMPARE(plugins.details(files.filePath("slow.txt"), when), QVariantList({QVariantList{"First", "yes"}}));
        QCOMPARE(plugins.details(files.filePath("broken.txt"), when), QVariantList({QVariantList{"First", "yes"}}));
        // Neither is asked again while it's as it was.
        describe("slow.txt", "text/plain", when);
        // Negative invariant: cached failed/timed-out entry is not re-run.
        QTest::qWait(300);
        QCOMPARE(answered, 9);

        // Asked again while it runs, a command runs once and answers both.
        int both = 0;
        for (int i = 0; i < 2; ++i)
            plugins.describe(files.filePath("b.txt"), "text/plain", when, [] { return true; }, [&] { ++both; });
        QTRY_COMPARE(both, 4);
        QCOMPARE(asked().count(files.filePath("b.txt")), 1);

        // F5 forgets what was said, and has it asked again.
        plugins.refresh();
        QVERIFY(plugins.details(files.filePath("a.txt"), when).isEmpty());
        QVERIFY(read.wait(5000));
        describe("a.txt", "text/plain", when);
        QTRY_COMPARE(plugins.details(files.filePath("a.txt"), when), rows);
        // An answer begun before F5 might be older than what replaces it,
        // so it's dropped.
        describe("late.txt", "text/plain", when);
        plugins.refresh();
        QVERIFY(read.wait(5000));
        // Negative invariant: wait past late.txt's 1 s sleep to confirm stale reply is dropped.
        QTest::qWait(1500);
        QVERIFY(plugins.details(files.filePath("late.txt"), when).isEmpty());
    }

    void pluginDetailsOfOthersSurviveAPollChange()
    {
        // A plugin whose poll says something new is asked again about the
        // file; another's answer on its way still counts, and isn't asked
        // for twice.
        QTemporaryDir folder, files;
        write(files.filePath("late.txt"), "x");
        writePlugin(folder.path(), "notes", R"({"folio": 1, "details": {"command": ["./describe"]}})",
                    {{"describe", "#!/bin/sh\necho \"$1\" >> asked\nsleep 1\necho '[[\"Late\", \"yes\"]]'\n"}});
        writePlugin(folder.path(), "pulse",
                    R"({"folio": 1, "poll": {"command": ["./poll"]}, "details": {"command": ["./describe"]},
                        "actions": [{"id": "bump", "label": "Bump", "command": ["./bump"]}]})",
                    {{"poll", "#!/bin/sh\nprintf '{\"actions\": [\"bump\"], \"items\": [{\"id\": \"n\", \"name\": \"%s\"}]}' \"$(cat count 2>/dev/null || echo 0)\"\n"},
                     {"bump", "#!/bin/sh\necho $(( $(cat count 2>/dev/null || echo 0) + 1 )) > count\n"},
                     {"describe", "#!/bin/sh\necho '[]'\n"}});
        Plugins plugins("en", {folder.path()}, files.filePath("folio.conf"));
        QSignalSpy changed(&plugins, &Plugins::detailsChanged);
        QVERIFY(changed.wait(5000));
        const QString path = files.filePath("late.txt");
        const QDateTime when = QFileInfo(path).lastModified();
        plugins.describe(path, "text/plain", when, [] { return true; }, [] {});
        changed.clear();
        plugins.perform("pulse", "bump", {path}, {}, [](const Plugins::Result &) {});
        QVERIFY(changed.wait(3000));
        QTRY_COMPARE(plugins.details(path, when), QVariantList({QVariantList{"Late", "yes"}}));
        QFile asked(folder.filePath("notes/asked"));
        QVERIFY(asked.open(QIODevice::ReadOnly));
        QCOMPARE(asked.readAll().count('\n'), 1);
    }

    void backendShowsPluginDetailsForTheSelectedItem()
    {
        QTemporaryDir folder, home;
        for (const char *name : {"a.txt", "late.txt"})
            write(home.filePath(name), "x");
        // Its state says how files stand; Sync Now changes it, and with it
        // what its poll prints.
        writePlugin(folder.path(), "sync", R"({"folio": 1, "poll": {"command": ["cat", "state"], "every": 86400},
            "actions": [{"id": "sync", "label": "Sync Now", "command": ["./sync"]}],
            "details": {"command": ["./describe"]}})",
                    {{"state", "{}"},
                     {"describe", "#!/bin/sh\ncase \"$1\" in *late*) sleep 1; echo '[[\"Late\", \"yes\"]]' ;;\n"
                                  "  *) echo \"[[\\\"State\\\", \\\"$(cat word 2>/dev/null || echo waiting)\\\"]]\" ;; esac\n"},
                     {"sync", "#!/bin/sh\necho synced > word\necho '{\"places\": []}' > state\n"}});
        Plugins plugins("en", {folder.path()}, home.filePath("folio.conf"));
        QSignalSpy read(&plugins, &Plugins::detailsChanged);
        QVERIFY(read.wait(5000));
        Backend backend(home.path());
        backend.setPlugins(&plugins);
        auto item = [&](const QString &name) {
            return QVariantMap{{"path", home.filePath(name)}, {"kind", "text"}, {"mime", "text/plain"},
                               {"modified", QFileInfo(home.filePath(name)).lastModified()}};
        };
        auto rows = [&] { return backend.details().value("plugins").toList(); };

        backend.describe(item("a.txt"));
        QTRY_COMPARE(rows(), QVariantList({QVariantList{"State", "waiting"}}));

        // An answer for an item the selection has moved on from is dropped.
        backend.describe(item("late.txt"));
        backend.describe(item("a.txt"));
        QCOMPARE(rows(), QVariantList({QVariantList{"State", "waiting"}}));
        // Negative invariant: wait past late.txt's 1 s sleep to confirm stale reply is dropped.
        QTest::qWait(1500);
        QCOMPARE(rows(), QVariantList({QVariantList{"State", "waiting"}}));

        // Neither trashed items nor plugins' own are asked about.
        backend.describe(item("a.txt"), true);
        QVERIFY(rows().isEmpty());
        backend.describe({{"path", "plugin:sync/x"}, {"kind", "item"}});
        QVERIFY(rows().isEmpty());

        // A poll saying something new has the item asked about again.
        backend.describe(item("a.txt"));
        QTRY_COMPARE(rows(), QVariantList({QVariantList{"State", "waiting"}}));
        backend.perform("sync", "sync", {home.filePath("a.txt")});
        QTRY_COMPARE(rows(), QVariantList({QVariantList{"State", "synced"}}));

        // A plugin that stops saying anything takes its rows with it.
        writePlugin(folder.path(), "sync", R"({"folio": 1})");
        plugins.refresh();
        QTRY_VERIFY(rows().isEmpty());
    }

    void pluginViewsListTheirItems()
    {
        QTemporaryDir folder, home;
        writePlugin(folder.path(), "servers", R"({"folio": 1, "poll": {"command": ["./servers"]},
            "view": {"title": "Servers", "label": "All", "icon": "drive"}})",
                    {{"servers", "#!/bin/sh\ncat <<EOF\n{\"items\": ["
                                 "{\"id\": \"z\", \"name\": \"zulu\", \"subtitle\": \"SMB\", \"icon\": \"drive\", \"open\": {\"path\": \"" + home.path().toUtf8() + "\"}},"
                                 "{\"id\": \"a/b\", \"name\": \"alpha\", \"details\": [[\"Host\", \"alpha.example\"]]},"
                                 "{\"id\": \"r\", \"name\": \"relative\", \"open\": {\"path\": \".\"}}]}\nEOF\n"}});
        Plugins plugins("en", {folder.path()}, home.filePath("folio.conf"));
        QTRY_VERIFY(plugins.hasView("plugin:servers"));
        QTRY_COMPARE(plugins.views().value("plugin:servers").toMap().value("items").toList().size(), 3);

        // In the plugin's order, not sorted; / searches the names.
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setItems(plugins.views().value("plugin:servers").toMap().value("items").toList());
        model.setPath("plugin:servers");
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 3);
        const QVariantMap zulu = model.get(0);
        QCOMPARE(zulu.value("name").toString(), QString("zulu"));
        QCOMPARE(zulu.value("kind").toString(), QString("item"));
        QCOMPARE(zulu.value("path").toString(), QString("plugin:servers/z"));
        QCOMPARE(zulu.value("extension").toString(), QString("SMB"));
        QCOMPARE(zulu.value("icon").toString(), QString("drive"));
        QCOMPARE(model.get(1).value("details").toList().at(0).toList(), QVariantList({"Host", "alpha.example"}));
        model.setQuery("ALP");
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 1);

        // A view is a place of its own, named by its title, and opening an
        // item goes where it says.
        Backend backend(home.path());
        backend.setPlugins(&plugins);
        backend.navigate("plugin:servers");
        QCOMPARE(backend.path(), QString("plugin:servers"));
        QCOMPARE(backend.title(), QString("Servers"));
        QCOMPARE(backend.crumbs().size(), 1);
        QCOMPARE(backend.crumbs().at(0).toMap().value("name").toString(), QString("Servers"));
        backend.goUp();
        QCOMPARE(backend.path(), QString("plugin:servers"));
        QVERIFY(backend.goTyped(backend.typedPath()));
        QCOMPARE(backend.path(), QString("plugin:servers"));
        backend.open("plugin:servers/z");
        QCOMPARE(backend.path(), QDir::cleanPath(home.path()));
        // A path that isn't absolute would be wherever Folio was started.
        backend.open("plugin:servers/r");
        QCOMPARE(backend.path(), QDir::cleanPath(home.path()));
        // Nor does it take dropped files.
        QCOMPARE(plugins.views().value("plugin:servers").toMap().value("items").toList().at(2).toMap().value("folder"),
                 QVariant(QString()));
        // A view no plugin has isn't anywhere to go.
        QVERIFY(!backend.goTyped("plugin:nothing"));
        QCOMPARE(backend.path(), QDir::cleanPath(home.path()));
    }

    void pluginPollsArentHeldUpByActions()
    {
        QTemporaryDir folder, home;
        // Its items are what items.json says, each running a command.
        auto items = [](const QStringList &ids, const QString &command) {
            QJsonArray list;
            for (const QString &id : ids)
                list << QJsonObject{{"id", id}, {"name", id}, {"open", QJsonObject{{"run", QJsonArray{"sh", "-c", command}}}}};
            return QJsonDocument(QJsonObject{{"items", list}}).toJson();
        };
        QStringList stuck;
        for (int i = 0; i < 40; ++i)
            stuck << QString("stuck%1").arg(i);
        writePlugin(folder.path(), "acts", R"({"folio": 1, "poll": {"command": ["cat", "items.json"], "every": 86400},
            "view": {"title": "Acts"}})", {{"items.json", items({"quick"}, "true")}});
        Plugins plugins("en", {folder.path()}, home.filePath("folio.conf"));
        auto names = [&] { return namesOf(plugins.views().value("plugin:acts").toMap().value("items").toList()); };
        QTRY_COMPARE(names(), QStringList({"quick"}));

        // An item's command says it's running in the status bar until it's done.
        Backend backend(home.path());
        backend.setPlugins(&plugins);
        backend.open("plugin:acts/quick");
        QCOMPARE(backend.busy(), QString("Opening quick…"));
        QTRY_VERIFY(backend.busy().isEmpty());

        // Actions that never end leave polls and F5 their own threads.
        writePlugin(folder.path(), "acts", R"({"folio": 1, "poll": {"command": ["cat", "items.json"], "every": 86400},
            "view": {"title": "Acts"}})", {{"items.json", items(stuck, "sleep 60")}});
        plugins.refresh();
        QTRY_COMPARE(names(), stuck);
        for (const QString &id : stuck)
            plugins.run("plugin:acts/" + id, [](const Plugins::Result &) {});
        writePlugin(folder.path(), "acts", R"({"folio": 1, "poll": {"command": ["cat", "items.json"], "every": 86400},
            "view": {"title": "Acts"}})", {{"items.json", items({"fresh"}, "true")}});
        plugins.refresh();
        QTRY_COMPARE(names(), QStringList({"fresh"}));
    }

    void pluginPollsOfAReplacedManifestAreDropped()
    {
        QTemporaryDir folder, home;
        const QByteArray old = "#!/bin/sh\ntouch started\nsleep 1\necho '{\"items\": [{\"id\": \"old\", \"name\": \"old\"}]}'\n";
        const QByteArray fresh = "#!/bin/sh\necho '{\"items\": [{\"id\": \"new\", \"name\": \"new\"}]}'\n";
        writePlugin(folder.path(), "swap", R"({"folio": 1, "poll": {"command": ["./old"], "every": 86400},
            "view": {"title": "Swap"}})", {{"old", old}, {"new", fresh}});
        Plugins plugins("en", {folder.path()}, home.filePath("folio.conf"));
        Backend backend(home.path());
        backend.setPlugins(&plugins);
        backend.navigate(home.path());
        QSignalSpy place(&backend, &Backend::placeChanged);
        QTRY_VERIFY(QFileInfo::exists(folder.filePath("swap/started")));

        // F5 while the old manifest's poll runs: its answer is dropped, and
        // the new manifest's command asked instead.
        writePlugin(folder.path(), "swap", R"({"folio": 1, "poll": {"command": ["./new"], "every": 86400},
            "view": {"title": "Swap"}})");
        plugins.refresh();
        auto names = [&] { return namesOf(plugins.views().value("plugin:swap").toMap().value("items").toList()); };
        QTRY_COMPARE(names(), QStringList({"new"}));
        // Negative invariant: wait past old manifest's 1 s poll sleep to confirm its reply is dropped.
        QTest::qWait(1500);
        QCOMPARE(names(), QStringList({"new"}));
        // What the plugins show changed, so the place's names may have too.
        QVERIFY(place.count() > 0);
    }

    void pluginPerformHandlesMissingAndValidActionsSafely()
    {
        QTemporaryDir folder, files;
        const QString targetFile = files.filePath("note.txt");
        write(targetFile, "hello");
        writePlugin(folder.path(), "demo", R"({"folio": 1, "actions": [
            {"id": "first", "label": "First", "command": ["./act"]},
            {"id": "second", "label": "Second", "command": ["./act"], "busy": "Working on %1…"}]})",
                    {{"act", "#!/bin/sh\nprintf '%s' \"$1\" > ran\necho '{\"notice\": \"Done.\"}'\n"}});

        Plugins plugins("en", {folder.path()}, files.filePath("folio.conf"));
        QTRY_COMPARE(plugins.actionsFor({targetFile}).size(), 2);

        // Executing a valid action reads from the manifest's actions list safely.
        std::optional<Plugins::Result> result;
        const QString busy = plugins.perform("demo", "second", {targetFile}, {}, [&](const Plugins::Result &r) { result = r; });
        QCOMPARE(busy, QString("Working on note.txt…"));
        QTRY_VERIFY(result);
        QCOMPARE(result->notice, QString("Done."));
        QVERIFY(result->error.isEmpty());
        QFile ran(folder.filePath("demo/ran"));
        QVERIFY(ran.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(ran.readAll()), targetFile);

        // Missing action and missing plugin finish cleanly with an empty result.
        result.reset();
        QCOMPARE(plugins.perform("demo", "missing", {targetFile}, {}, [&](const Plugins::Result &r) { result = r; }), QString());
        QTRY_VERIFY(result);
        QVERIFY(result->error.isEmpty() && result->notice.isEmpty() && result->copy.isEmpty() && result->path.isEmpty());

        result.reset();
        QCOMPARE(plugins.perform("no-such-plugin", "second", {targetFile}, {}, [&](const Plugins::Result &r) { result = r; }), QString());
        QTRY_VERIFY(result);
        QVERIFY(result->error.isEmpty() && result->notice.isEmpty() && result->copy.isEmpty() && result->path.isEmpty());
    }

    void pluginSymlinkEscapesAndUntrustedAbsoluteCommandsAreRejected()
    {
        QTemporaryDir folder, outside, home;
        const QString outsideCmd = outside.filePath("escape");
        {
            QFile f(outsideCmd);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("#!/bin/sh\necho '{}'\n");
            f.close();
            QVERIFY(f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        }
        const QString outsideSvg = outside.filePath("secret.svg");
        write(outsideSvg, "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24'><path d='M0 0h24v24H0z'/></svg>");

        writePlugin(folder.path(), "confined", R"({"folio": 1,
            "poll": {"command": ["./poll"], "every": 86400},
            "section": {"title": "Confined"}})",
                    {{"good", "#!/bin/sh\necho '{}'\n"},
                     {"nested/run", "#!/bin/sh\necho '{}'\n"},
                     {"icon.svg", "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24'><path d='M0 0h24v24H0z'/></svg>"},
                     {"artwork", "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24'><path d='M0 0h24v24H0z'/></svg>"},
                     {"poll", "#!/bin/sh\ncat <<'EOF'\n"
                              "{\"items\": ["
                              "{\"id\": \"ok\", \"name\": \"ok\", \"icon\": \"icon.svg\"},"
                              "{\"id\": \"alias\", \"name\": \"alias\", \"icon\": \"alias.svg\"},"
                              "{\"id\": \"sym\", \"name\": \"sym\", \"icon\": \"escape.svg\"},"
                              "{\"id\": \"dirsym\", \"name\": \"dirsym\", \"icon\": \"sub/secret.svg\"},"
                              "{\"id\": \"dotdot\", \"name\": \"dotdot\", \"icon\": \"../secret.svg\"}"
                              "]}\nEOF\n"}});
        const QString dir = folder.filePath("confined");
        QVERIFY(QDir(dir).mkpath("nested/deep"));
        QVERIFY(QFile::link(dir + "/nested/deep", dir + "/hop"));
        QVERIFY(QFile::link(outsideCmd, dir + "/run"));
        QVERIFY(QFile::link(outsideCmd, dir + "/escape-cmd"));
        QVERIFY(QFile::link(outside.path(), dir + "/sub"));
        QVERIFY(QFile::link(outsideSvg, dir + "/escape.svg"));
        QVERIFY(QFile::link(dir + "/artwork", dir + "/alias.svg"));
        QVERIFY(QFile::link(dir + "/good", dir + "/internal-link"));

        const auto plugin = Plugins::read({folder.path()}, "en").value(0);
        QCOMPARE(plugin.id, QString("confined"));
        const auto env = QProcessEnvironment::systemEnvironment();

        // Commands inside the plugin folder (including internal symlinks) run.
        QVERIFY(Plugins::execute(plugin, {"./good"}, env, 5000).ok());
        QVERIFY(Plugins::execute(plugin, {"./internal-link"}, env, 5000).ok());

        // Symlinks escaping the plugin folder are rejected, including mixed
        // symlink + ".." paths whose cleaned target escapes.
        QVERIFY(!Plugins::execute(plugin, {"./escape-cmd"}, env, 5000).started);
        QVERIFY(!Plugins::execute(plugin, {"sub/escape"}, env, 5000).started);
        QVERIFY(!Plugins::execute(plugin, {"./hop/../run"}, env, 5000).started);

        // Absolute commands under untrusted/world-writable locations are rejected,
        // including symlinks pointing from an untrusted directory to a trusted binary.
        QVERIFY(QFile::setPermissions(outside.path(), QFile::permissions(outside.path()) | QFileDevice::WriteOther));
        QVERIFY(!Plugins::execute(plugin, {outsideCmd}, env, 5000).started);
        QVERIFY(QFile::setPermissions(outsideCmd, QFile::permissions(outsideCmd) | QFileDevice::WriteOther));
        QVERIFY(!Plugins::execute(plugin, {outsideCmd}, env, 5000).started);

        const QString trueBin = QStandardPaths::findExecutable("true");
        QVERIFY(!trueBin.isEmpty() && QDir::isAbsolutePath(trueBin));
        const QString untrustedLink = outside.filePath("true-link");
        QVERIFY(QFile::link(trueBin, untrustedLink));
        QVERIFY(!Plugins::execute(plugin, {untrustedLink}, env, 5000).started);

        // Trusted absolute system executables still work.
        QVERIFY(Plugins::execute(plugin, {trueBin}, env, 5000).ok());
        const QString envBin = QStandardPaths::findExecutable("env");
        QVERIFY(!envBin.isEmpty() && QDir::isAbsolutePath(envBin));
        QVERIFY(Plugins::execute(plugin, {envBin, trueBin}, env, 5000).ok());

        // SVG icon confinement rejects symlink escapes while keeping valid local icons
        // (including local symlinks whose target has no .svg suffix).
        Plugins plugins("en", {folder.path()}, home.filePath("folio.conf"));
        QTRY_COMPARE(plugins.sections().size(), 1);
        const QVariantList rows = plugins.sections().at(0).toMap().value("rows").toList();
        QCOMPARE(rows.size(), 5);
        QCOMPARE(rows[0].toMap().value("icon").toString(), dir + "/icon.svg");
        QCOMPARE(rows[1].toMap().value("icon").toString(), dir + "/alias.svg");
        QCOMPARE(rows[2].toMap().value("icon").toString(), QString("file"));
        QCOMPARE(rows[3].toMap().value("icon").toString(), QString("file"));
        QCOMPARE(rows[4].toMap().value("icon").toString(), QString("file"));
    }

    void pluginExecuteRespectsEarlyStopAndNormalExitSafely()
    {
        QTemporaryDir folder;
        writePlugin(folder.path(), "runner", R"({"folio": 1})",
                    {{"quick", "#!/bin/sh\necho ok\n"},
                     {"wait", "#!/bin/sh\ntouch \"$1\"\nsleep 30\n"}});
        const auto plugin = Plugins::read({folder.path()}, "en").value(0);
        QCOMPARE(plugin.id, QString("runner"));
        const auto env = QProcessEnvironment::systemEnvironment();

        // Already-stopped execution does not spawn the command at all.
        std::atomic<bool> stop{true};
        const QString neverMarker = folder.filePath("never-started");
        const Plugins::Run skipped = Plugins::execute(plugin, {"./wait", neverMarker}, env, 5000, &stop);
        QVERIFY(!skipped.started);
        QVERIFY(!QFileInfo::exists(neverMarker));

        // Setting stop while running terminates the command promptly.
        stop = false;
        const QString startedMarker = folder.filePath("started");
        std::thread stopper([&] {
            for (int i = 0; i < 200 && !QFileInfo::exists(startedMarker); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            stop = true;
        });
        QElapsedTimer clock;
        clock.start();
        const Plugins::Run stopped = Plugins::execute(plugin, {"./wait", startedMarker}, env, 5000, &stop);
        stopper.join();
        QVERIFY(stopped.started);
        QVERIFY(!stopped.ok());
        QVERIFY(!stopped.timedOut);
        QVERIFY(clock.elapsed() < 3000);

        // Rapid normal exits succeed without affecting the caller's process group.
        stop = false;
        for (int i = 0; i < 10; ++i) {
            const Plugins::Run run = Plugins::execute(plugin, {"./quick"}, env, 5000, &stop);
            QVERIFY(run.ok());
            QCOMPARE(run.out.trimmed(), QByteArray("ok"));
        }
    }

    void tailscalePluginListsOnlineDesktopsByName()
    {
        QTemporaryDir dir;
        const QString bin = binWith(dir.filePath("bin"), {{"tailscale", "#!/bin/sh\ncat <<'EOF'\n" + tailnet() + "\nEOF\n"}});
        const auto path = pathAt(bin);
        const auto plugin = bundledPlugin("tailscale");
        QCOMPARE(plugin.id, QString("tailscale"));
        const Plugins::Run run = runBundled(plugin, plugin.poll, bin, dir.path());
        QVERIFY2(run.ok(), qPrintable(run.lastError));
        const auto output = Plugins::parseOutput(run.out);
        QVERIFY(output);
        // Offline, expired, and sharee machines and phones are left out; the
        // rest go by name, whatever their case.
        QStringList names;
        for (const auto &item : output->items)
            names << item.name;
        QCOMPARE(names, QStringList({"build", "Conference-Room", "studio"}));
        const auto &build = output->items.at(0);
        QCOMPARE(build.id, QString("build.example.ts.net"));
        QCOMPARE(build.icon, QString("peer"));
        QCOMPARE(build.subtitle.toString(), QString("Windows"));
        QCOMPARE(build.details, QJsonArray({QJsonArray{"Host", "build.example.ts.net"}}));
        // Opened over SFTP as itself, its host key accepted: Tailscale has
        // already made sure who's on the other end.
        QCOMPARE(build.open.value("mount").toString(), QString("sftp://build.example.ts.net/"));
        QVERIFY(build.open.value("verified").toBool());

        // Without tailscale (or jq), the plugin is off.
        const auto none = pathAt(dir.filePath("nothing"));
        QVERIFY(bundledPlugin("tailscale").id.isEmpty());
    }

    void tailscalePluginSendsWithTaildrop()
    {
        QTemporaryDir dir;
        const QString bin = binWith(dir.filePath("bin"), {{"tailscale",
            "#!/bin/sh\nprintf '%s|' \"$@\" > \"$HOME/sent\"\n"
            "case \"$*\" in *offline*) echo 'no such peer: offline' >&2; exit 1 ;; esac\n"}});
        const auto path = pathAt(bin);
        const auto plugin = bundledPlugin("tailscale");
        QCOMPARE(plugin.actions.size(), 1);
        QVERIFY(plugin.actions[0].toItems && plugin.actions[0].files);
        const Plugins::Run sent = runBundled(plugin, plugin.actions[0].command + QStringList{"/a b.txt", "/c.txt"}, bin, dir.path(),
                                             {{"FOLIO_TARGET", "studio.example.ts.net"}, {"FOLIO_TARGET_NAME", "studio"}});
        QVERIFY(sent.ok());
        QFile file(dir.filePath("sent"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("file|cp|/a b.txt|/c.txt|studio.example.ts.net:|"));

        // Its failure says which machine, in words Folio can translate.
        const Plugins::Run failed = runBundled(plugin, plugin.actions[0].command + QStringList{"/c.txt"}, bin, dir.path(),
                                               {{"FOLIO_TARGET", "offline.example.ts.net"}, {"FOLIO_TARGET_NAME", "offline"}});
        QVERIFY(!failed.ok());
        const QJsonValue error = QJsonDocument::fromJson(failed.out).object().value("error");
        QCOMPARE(Plugins::text(plugin, error), QString("Couldn't send to offline: no such peer: offline"));
    }

    void tailscalePluginFiltersTargetsAndRequiresOnlineTailnet()
    {
        QTemporaryDir dir;
        const QString pluginsDir = dir.filePath("plugins");
        QDir().mkpath(pluginsDir);
        QVERIFY(QProcess::execute("cp", {"-r", bundled() + "/tailscale", pluginsDir}) == 0);
        const QString file = dir.filePath("notes.txt");
        write(file, "hello");
        const QString statusFile = dir.filePath("status.json");
        const QString failFile = dir.filePath("fail");
        write(statusFile, tailnet());
        const QString bin = binWith(dir.filePath("bin"), {{"tailscale",
            "#!/bin/sh\n"
            "if [ -f '" + failFile.toUtf8() + "' ]; then\n"
            "  cat '" + statusFile.toUtf8() + "'\n"
            "  echo 'failed to connect to local tailscaled' >&2\n"
            "  exit 1\n"
            "fi\n"
            "cat '" + statusFile.toUtf8() + "'\n"}});
        const auto path = pathAt(bin);
        const auto plugin = bundledPlugin("tailscale");
        QCOMPARE(plugin.id, QString("tailscale"));

        Plugins plugins("en", {pluginsDir}, dir.filePath("folio.conf"));
        auto viewNames = [&] {
            QStringList names;
            for (const QVariant &v : plugins.views().value("plugin:tailscale").toMap().value("items").toList())
                names << v.toMap().value("name").toString();
            return names;
        };
        auto taildropTargets = [&] {
            QStringList names;
            for (const QVariant &v : plugins.actionsFor({file})) {
                const QVariantMap action = v.toMap();
                if (action.value("plugin").toString() == "tailscale" && action.value("id").toString() == "taildrop"
                    && action.value("menu").toString() == "share") {
                    for (const QVariant &t : action.value("targets").toList())
                        names << t.toMap().value("name").toString();
                }
            }
            return names;
        };

        // Running, online tailnet: offline, expired, sharee, and phone peers
        // are excluded from both the Tailnet view and Share -> Taildrop.
        const QStringList expected{"build", "Conference-Room", "studio"};
        QTRY_COMPARE(viewNames(), expected);
        QCOMPARE(taildropTargets(), expected);

        // Stopped tailnet with stale Peer.Online == true emits zero items, so
        // Taildrop drops stale targets.
        const QByteArray stalePeer = R"("Peer":{"a":{"HostName":"studio","DNSName":"studio.example.ts.net.","OS":"linux","Online":true}})";
        write(statusFile, R"({"BackendState":"Stopped","Self":{"Online":true},)" + stalePeer + "}");
        {
            const Plugins::Run run = runBundled(plugin, plugin.poll, bin, dir.path());
            QVERIFY2(run.ok(), qPrintable(run.lastError));
            const auto output = Plugins::parseOutput(run.out);
            QVERIFY(output && output->items.isEmpty());
        }
        plugins.refresh();
        QTRY_VERIFY(viewNames().isEmpty());
        QVERIFY(plugins.actionsFor({file}).isEmpty());

        // Restore online state, then test Self.Online == false.
        write(statusFile, tailnet());
        plugins.refresh();
        QTRY_COMPARE(viewNames(), expected);

        write(statusFile, R"({"BackendState":"Running","Self":{"Online":false},)" + stalePeer + "}");
        {
            const Plugins::Run run = runBundled(plugin, plugin.poll, bin, dir.path());
            QVERIFY2(run.ok(), qPrintable(run.lastError));
            const auto output = Plugins::parseOutput(run.out);
            QVERIFY(output && output->items.isEmpty());
        }
        plugins.refresh();
        QTRY_VERIFY(viewNames().isEmpty());
        QVERIFY(plugins.actionsFor({file}).isEmpty());

        // Restore online state, then make `tailscale status --json` exit
        // non-zero even if it printed stale JSON on stdout: poll fails cleanly.
        write(statusFile, tailnet());
        plugins.refresh();
        QTRY_COMPARE(viewNames(), expected);

        write(failFile, "1");
        {
            const Plugins::Run run = runBundled(plugin, plugin.poll, bin, dir.path());
            QVERIFY(!run.ok());
            QCOMPARE(run.code, 1);
            QCOMPARE(run.lastError, QString("failed to connect to local tailscaled"));
        }
        plugins.refresh();
        QTRY_VERIFY(viewNames().isEmpty());
        QVERIFY(plugins.actionsFor({file}).isEmpty());
    }

    void dropboxPluginMarksItsFolder()
    {
        QTemporaryDir home, dir;
        const auto plugin = bundledPlugin("dropbox");
        QCOMPARE(plugin.id, QString("dropbox"));
        auto run = [&](const QString &says, bool installed) {
            const QString bin = dir.filePath(installed ? "bin-" + QString::number(qHash(says)) : "bin-none");
            binWith(bin, installed ? QHash<QString, QByteArray>{{"dropbox-cli", "#!/bin/sh\necho '" + says.toUtf8() + "'\n"}}
                                   : QHash<QString, QByteArray>{});
            const Plugins::Run r = runBundled(plugin, plugin.poll, bin, home.path());
            return r.ok() ? Plugins::parseOutput(r.out) : std::nullopt;
        };
        auto printed = [&](const QString &says) { return run(says, true)->printed; };
        // Nothing to say without a Dropbox folder.
        auto output = run("Up to date", true);
        QVERIFY(output && output->places.isEmpty());

        QDir(home.path()).mkpath("Dropbox");
        // The mark, even without dropbox-cli, but no links.
        output = run({}, false);
        QCOMPARE(output->places.size(), 1);
        QCOMPARE(output->places[0].path, QString("~/Dropbox"));
        QCOMPARE(output->places[0].icon, QString("dropbox.svg"));
        QVERIFY(output->places[0].status.isUndefined());
        QCOMPARE(output->actions, std::optional<QStringList>(QStringList{}));
        // The row never says Dropbox's state; links work while it runs.
        for (const QString &says : QStringList{"Up to date", "Syncing 3 files", "Dropbox isn't running!"}) {
            output = run(says, true);
            QVERIFY(output->places[0].status.isUndefined());
            QCOMPARE(output->actions,
                     std::optional<QStringList>(says.contains("running") ? QStringList{} : QStringList{"link"}));
        }
        // But the poll still prints something new when the state changes, so
        // a file's "syncing" in its details goes once the sync is done, and
        // only then, not with every file Dropbox counts down.
        QVERIFY(printed("Syncing 3 files") != printed("Up to date"));
        QVERIFY(printed("Up to date") != printed("Dropbox isn't running!"));
        QCOMPARE(printed("Syncing 3 files"), printed("Syncing 2 files"));
    }

    void dropboxPluginCopiesLinks()
    {
        QTemporaryDir dir;
        const QString bin = binWith(dir.filePath("bin"), {{"dropbox-cli",
            "#!/bin/sh\ncase \"$2\" in *nope*) echo \"Couldn't get link: not in Dropbox\"; exit 1 ;; esac\n"
            "echo 'https://www.dropbox.com/s/x/'\"$(basename \"$2\")\"\n"}});
        const auto plugin = bundledPlugin("dropbox");
        QCOMPARE(plugin.actions.size(), 1);
        QVERIFY(plugin.actions[0].single);
        QCOMPARE(plugin.actions[0].under, QStringList({"~/Dropbox/"}));
        const Plugins::Run linked = runBundled(plugin, plugin.actions[0].command + QStringList{"/home/me/Dropbox/a \"b\".pdf"}, bin, dir.path());
        QVERIFY(linked.ok());
        const QJsonObject said = QJsonDocument::fromJson(linked.out).object();
        QCOMPARE(said.value("copy").toString(), QString("https://www.dropbox.com/s/x/a \"b\".pdf"));
        QCOMPARE(Plugins::text(plugin, said.value("notice")), QString("Dropbox link for a \"b\".pdf copied."));

        const Plugins::Run failed = runBundled(plugin, plugin.actions[0].command + QStringList{"/home/me/Dropbox/nope.pdf"}, bin, dir.path());
        QVERIFY(!failed.ok());
        QCOMPARE(Plugins::text(plugin, QJsonDocument::fromJson(failed.out).object().value("error")),
                 QString("Couldn't get a Dropbox link for nope.pdf: Couldn't get link: not in Dropbox"));
    }

    void dropboxPluginSaysHowAFileStands()
    {
        QTemporaryDir dir;
        const auto plugin = bundledPlugin("dropbox");
        QCOMPARE(plugin.details, QStringList({"./filestatus"}));
        QCOMPARE(plugin.detailsUnder, QStringList({"~/Dropbox/"}));
        // dropbox-cli filestatus prints "<path>: <status>", or why it can't.
        const QString bin = binWith(dir.filePath("bin"), {{"dropbox-cli",
            "#!/bin/sh\ncase \"$2\" in *stopped*) echo \"Dropbox isn't running!\" ;; *new*) echo \"$2: syncing\" ;;\n"
            "  *ignored*) echo \"$2: unwatched\" ;; *) echo \"$2: up to date\" ;; esac\n"}});
        auto rows = [&](const QString &path, const QString &programs) {
            const Plugins::Run run = runBundled(plugin, plugin.details + QStringList{path}, programs, dir.path());
            return run.ok() ? QJsonDocument::fromJson(run.out).array() : QJsonArray{"failed"};
        };
        QCOMPARE(rows("/home/me/Dropbox/a: b.pdf", bin), QJsonArray({QJsonArray{"Dropbox", "up to date"}}));
        QCOMPARE(rows("/home/me/Dropbox/new.pdf", bin), QJsonArray({QJsonArray{"Dropbox", "syncing"}}));
        // Nothing when Dropbox isn't running, about what it doesn't watch,
        // or without dropbox-cli.
        QCOMPARE(rows("/home/me/Dropbox/stopped.pdf", bin), QJsonArray());
        QCOMPARE(rows("/home/me/Dropbox/ignored.pdf", bin), QJsonArray());
        QCOMPARE(rows("/home/me/Dropbox/a.pdf", binWith(dir.filePath("none"), {})), QJsonArray());
    }

    void localSendPluginNeedsLocalSend()
    {
        QTemporaryDir dir;
        {
            const auto path = pathAt(dir.filePath("nothing"));
            QVERIFY(bundledPlugin("localsend").id.isEmpty());
        }
        const QString bin = binWith(dir.filePath("bin"), {{"localsend", "#!/bin/sh\n"}});
        const auto path = pathAt(bin);
        const auto plugin = bundledPlugin("localsend");
        QCOMPARE(plugin.actions.size(), 1);
        QCOMPARE(plugin.actions[0].label, QString("LocalSend…"));
        QCOMPARE(plugin.actions[0].command, QStringList({"localsend", "--headless", "send"}));
        QVERIFY(plugin.actions[0].detach);
    }

    void pluginActionsWithStaticTargetsTranslateAndPerform()
    {
        QTemporaryDir folder, files;
        const QString photo = files.filePath("photo.png");
        write(photo, "x");
        writePlugin(folder.path(), "convert", R"json({"folio": 1, "actions": [
            {"id": "plain", "label": "Plain", "command": ["./run"]},
            {"id": "export", "label": "Export", "command": ["./run"], "busy": "Exporting to %1…",
             "targets": [{"id": "jpg-low", "name": "JPG (Low)"}, {"id": "png-high", "name": "PNG (High)"}]}]})json",
                    {{"run", "#!/bin/sh\nprintf '%s|' \"$FOLIO_TARGET\" \"$FOLIO_TARGET_NAME\" \"$@\" > ran\n"
                             "echo '{\"notice\": \"Exported.\"}'\n"},
                     {"i18n/da.json", R"json({"Export": "Eksportér", "Exporting to %1…": "Eksporterer til %1…",
                                              "JPG (Low)": "JPG (Lav)", "PNG (High)": "PNG (Høj)", "Exported.": "Eksporteret."})json"}});

        Plugins plugins("da", {folder.path()}, files.filePath("folio.conf"));
        QTRY_COMPARE(plugins.actionsFor({photo}).size(), 2);

        // Plain actions come before static-target submenus; label and target names are translated.
        const QVariantList list = plugins.actionsFor({photo});
        QCOMPARE(list[0].toMap().value("id").toString(), QString("plain"));
        QVERIFY(!list[0].toMap().contains("targets"));

        const QVariantMap menu = list[1].toMap();
        QCOMPARE(menu.value("id").toString(), QString("export"));
        QCOMPARE(menu.value("label").toString(), QString("Eksportér"));
        QCOMPARE(menu.value("menu").toString(), QString("main"));
        const QVariantList targets = menu.value("targets").toList();
        QCOMPARE(targets.size(), 2);
        QCOMPARE(targets[0].toMap().value("id").toString(), QString("jpg-low"));
        QCOMPARE(targets[0].toMap().value("name").toString(), QString("JPG (Lav)"));
        QCOMPARE(targets[1].toMap().value("id").toString(), QString("png-high"));
        QCOMPARE(targets[1].toMap().value("name").toString(), QString("PNG (Høj)"));

        // perform() passes FOLIO_TARGET and translated FOLIO_TARGET_NAME and fills busy with the target name.
        std::optional<Plugins::Result> result;
        const QString busy = plugins.perform("convert", "export", {photo}, "jpg-low",
                                             [&](const Plugins::Result &r) { result = r; });
        QCOMPARE(busy, QString("Eksporterer til JPG (Lav)…"));
        QTRY_VERIFY(result);
        QCOMPARE(result->notice, QString("Eksporteret."));
        QVERIFY(result->error.isEmpty());
        QFile ran(folder.filePath("convert/ran"));
        QVERIFY(ran.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(ran.readAll()), "jpg-low|JPG (Lav)|" + photo + "|");

        // Unknown or missing target for a static-target action finishes cleanly without running.
        result.reset();
        QCOMPARE(plugins.perform("convert", "export", {photo}, "no-such-target",
                                 [&](const Plugins::Result &r) { result = r; }), QString());
        QTRY_VERIFY(result);
        QVERIFY(result->error.isEmpty() && result->notice.isEmpty());
    }

    void transcodePluginTranscodesImagesAndMatchesMediaTypes()
    {
        QTemporaryDir dir;
        // Without magick and ffmpeg on PATH, the bundled plugin is skipped.
        {
            const auto path = pathAt(dir.filePath("nothing"));
            QVERIFY(bundledPlugin("transcode").id.isEmpty());
        }
        {
            const QString onlyMagick = binWith(dir.filePath("only-magick"), {{"magick", "#!/bin/sh\n"}});
            const auto path = pathAt(onlyMagick);
            QVERIFY(bundledPlugin("transcode").id.isEmpty());
        }

        // Verify actionsFor() matching against image, video, text, mixed, and folder selections.
        const QString stubBin = binWith(dir.filePath("stub-bin"), {{"magick", "#!/bin/sh\n"}, {"ffmpeg", "#!/bin/sh\n"}});
        const QString pluginsDir = dir.filePath("plugins");
        QDir().mkpath(pluginsDir);
        QVERIFY(QProcess::execute("cp", {"-r", bundled() + "/transcode", pluginsDir}) == 0);
        const QString pngPath = dir.filePath("photo.png");
        const QString png2Path = dir.filePath("second.png");
        const QString mp4Path = dir.filePath("clip.mp4");
        const QString txtPath = dir.filePath("note.txt");
        const QString subDir = dir.filePath("folder");
        QVERIFY(QDir().mkpath(subDir));
        write(mp4Path, "not-a-real-video");
        write(txtPath, "hello");

        // Synthesize two real PNGs (1600x900) so magick actually resizes and converts them.
        QImage synthetic(1600, 900, QImage::Format_RGB32);
        synthetic.fill(QColor(40, 120, 200));
        QVERIFY(synthetic.save(pngPath, "PNG"));
        QVERIFY(synthetic.save(png2Path, "PNG"));

        {
            const auto path = pathAt(stubBin);
            Plugins plugins("en", {pluginsDir}, dir.filePath("folio.conf"));
            QTRY_COMPARE(plugins.actionsFor({pngPath}).size(), 1);

            const QVariantMap imgAction = plugins.actionsFor({pngPath}).first().toMap();
            QCOMPARE(imgAction.value("plugin").toString(), QString("transcode"));
            QCOMPARE(imgAction.value("id").toString(), QString("transcode-image"));
            QCOMPARE(imgAction.value("label").toString(), QString("Transcode"));
            QCOMPARE(imgAction.value("menu").toString(), QString("main"));
            QCOMPARE(namesOf(imgAction.value("targets").toList()),
                     QStringList({"JPG (High)", "JPG (Medium)", "JPG (Low)", "PNG (High)", "PNG (Medium)", "PNG (Low)"}));

            const QVariantList vidActions = plugins.actionsFor({mp4Path});
            QCOMPARE(vidActions.size(), 1);
            const QVariantMap vidAction = vidActions.first().toMap();
            QCOMPARE(vidAction.value("id").toString(), QString("transcode-video"));
            QCOMPARE(vidAction.value("label").toString(), QString("Transcode"));
            QCOMPARE(namesOf(vidAction.value("targets").toList()),
                     QStringList({"MP4 (4K)", "MP4 (1080p)", "MP4 (720p)", "GIF (1080p)", "GIF (720p)"}));

            // Non-media, mixed image+video, and folders do not match.
            QVERIFY(plugins.actionsFor({txtPath}).isEmpty());
            QVERIFY(plugins.actionsFor({pngPath, mp4Path}).isEmpty());
            QVERIFY(plugins.actionsFor({subDir}).isEmpty());
        }

        // Run the real transcode script with real magick on the synthetic PNGs.
        if (QStandardPaths::findExecutable("magick").isEmpty() || QStandardPaths::findExecutable("ffmpeg").isEmpty())
            QSKIP("magick or ffmpeg not installed");

        Plugins realPlugins("en", {pluginsDir}, dir.filePath("folio-real.conf"));
        QTRY_COMPARE(realPlugins.actionsFor({pngPath}).size(), 1);

        // Single-file transcode to jpg-low: produces photo-low.jpg scaled to width <= 1080.
        std::optional<Plugins::Result> result;
        const QString busy = realPlugins.perform("transcode", "transcode-image", {pngPath}, "jpg-low",
                                                 [&](const Plugins::Result &r) { result = r; });
        QCOMPARE(busy, QString("Transcoding to JPG (Low)…"));
        QTRY_VERIFY_WITH_TIMEOUT(result.has_value(), 15000);
        QVERIFY2(result->error.isEmpty(), qPrintable(result->error));
        QCOMPARE(result->notice, QString("Transcoded."));

        const QString firstOut = dir.filePath("photo-low.jpg");
        QVERIFY(QFileInfo::exists(firstOut));
        QImage firstImg(firstOut);
        QVERIFY(!firstImg.isNull());
        QCOMPARE(firstImg.width(), 1080);

        // Running again on the same file does not clobber photo-low.jpg; writes photo-low-2.jpg.
        QFile firstOrig(firstOut);
        QVERIFY(firstOrig.open(QIODevice::ReadOnly));
        const QByteArray firstBytes = firstOrig.readAll();
        firstOrig.close();
        result.reset();
        realPlugins.perform("transcode", "transcode-image", {pngPath}, "jpg-low",
                            [&](const Plugins::Result &r) { result = r; });
        QTRY_VERIFY_WITH_TIMEOUT(result.has_value(), 15000);
        QVERIFY2(result->error.isEmpty(), qPrintable(result->error));
        QCOMPARE(result->notice, QString("Transcoded."));
        const QString secondOut = dir.filePath("photo-low-2.jpg");
        QVERIFY(QFileInfo::exists(secondOut));
        QFile firstCheck(firstOut);
        QVERIFY(firstCheck.open(QIODevice::ReadOnly));
        QCOMPARE(firstCheck.readAll(), firstBytes);

        // Multi-file transcode produces outputs for both files and reports the file count.
        result.reset();
        realPlugins.perform("transcode", "transcode-image", {pngPath, png2Path}, "jpg-low",
                            [&](const Plugins::Result &r) { result = r; });
        QTRY_VERIFY_WITH_TIMEOUT(result.has_value(), 15000);
        QVERIFY2(result->error.isEmpty(), qPrintable(result->error));
        QCOMPARE(result->notice, QString("Transcoded 2 files."));
        QVERIFY(QFileInfo::exists(dir.filePath("photo-low-3.jpg")));
        QVERIFY(QFileInfo::exists(dir.filePath("second-low.jpg")));

        // Multi-frame animated GIF transcodes cleanly to a single still JPEG.
        const QString gifPath = dir.filePath("anim.gif");
        QCOMPARE(QProcess::execute("magick", {"-size", "120x80", "xc:red", "-size", "120x80", "xc:blue", gifPath}), 0);
        result.reset();
        realPlugins.perform("transcode", "transcode-image", {gifPath}, "jpg-low",
                            [&](const Plugins::Result &r) { result = r; });
        QTRY_VERIFY_WITH_TIMEOUT(result.has_value(), 15000);
        QVERIFY2(result->error.isEmpty(), qPrintable(result->error));
        QCOMPARE(result->notice, QString("Transcoded."));
        QVERIFY(QFileInfo::exists(dir.filePath("anim-low.jpg")));
        QVERIFY(!QImage(dir.filePath("anim-low.jpg")).isNull());

        // EXIF-rotated portrait photo (stored 400x200 with RightTop orientation) rotates upright before stripping.
        const QString rotatedPath = dir.filePath("portrait.tif");
        QCOMPARE(QProcess::execute("magick", {"-size", "400x200", "xc:red", "-orient", "RightTop", rotatedPath}), 0);
        result.reset();
        realPlugins.perform("transcode", "transcode-image", {rotatedPath}, "jpg-low",
                            [&](const Plugins::Result &r) { result = r; });
        QTRY_VERIFY_WITH_TIMEOUT(result.has_value(), 15000);
        QVERIFY2(result->error.isEmpty(), qPrintable(result->error));
        QImage uprightImg(dir.filePath("portrait-low.jpg"));
        QVERIFY(!uprightImg.isNull());
        QCOMPARE(uprightImg.size(), QSize(200, 400));

        // Failed transcode reports an error and leaves no hidden files in the source folder.
        const QString corruptPng = dir.filePath("corrupt.png");
        write(corruptPng, "not a valid png");
        result.reset();
        realPlugins.perform("transcode", "transcode-image", {corruptPng}, "jpg-low",
                            [&](const Plugins::Result &r) { result = r; });
        QTRY_VERIFY_WITH_TIMEOUT(result.has_value(), 15000);
        QVERIFY(!result->error.isEmpty());
        QVERIFY(!QFileInfo::exists(dir.filePath("corrupt-low.jpg")));
        QVERIFY(QDir(dir.path()).entryList({".transcode.*"}, QDir::Dirs | QDir::Hidden).isEmpty());

        // Real video transcoding: generate a tiny synthetic MP4 and test mp4-720p and gif-720p
        // when ffmpeg is built with libx264.
        QProcess encoders;
        encoders.start("ffmpeg", {"-hide_banner", "-encoders"});
        if (encoders.waitForFinished(5000) && encoders.readAllStandardOutput().contains("libx264")) {
            const QString realVideo = dir.filePath("sample.mp4");
            QCOMPARE(QProcess::execute("ffmpeg", {"-nostdin", "-hide_banner", "-loglevel", "error", "-y",
                                                  "-f", "lavfi", "-i", "color=c=blue:s=160x90:d=0.2",
                                                  "-f", "lavfi", "-i", "anullsrc=r=44100:cl=mono", "-shortest",
                                                  "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", realVideo}), 0);
            result.reset();
            realPlugins.perform("transcode", "transcode-video", {realVideo}, "mp4-720p",
                                [&](const Plugins::Result &r) { result = r; });
            QTRY_VERIFY_WITH_TIMEOUT(result.has_value(), 20000);
            QVERIFY2(result->error.isEmpty(), qPrintable(result->error));
            QCOMPARE(result->notice, QString("Transcoded."));
            const QString mp4Out = dir.filePath("sample-720p.mp4");
            QVERIFY(QFileInfo::exists(mp4Out));
            QVERIFY(QFileInfo(mp4Out).size() > 0);
            if (!QStandardPaths::findExecutable("ffprobe").isEmpty()) {
                QProcess probe;
                probe.start("ffprobe", {"-v", "error", "-select_streams", "v:0",
                                        "-show_entries", "stream=width,height", "-of", "csv=p=0:s=x", mp4Out});
                QVERIFY(probe.waitForFinished(5000));
                QCOMPARE(probe.exitCode(), 0);
                QCOMPARE(QString::fromUtf8(probe.readAllStandardOutput()).trimmed(), QString("1280x720"));
            }

            result.reset();
            realPlugins.perform("transcode", "transcode-video", {realVideo}, "gif-720p",
                                [&](const Plugins::Result &r) { result = r; });
            QTRY_VERIFY_WITH_TIMEOUT(result.has_value(), 20000);
            QVERIFY2(result->error.isEmpty(), qPrintable(result->error));
            QCOMPARE(result->notice, QString("Transcoded."));
            const QString gifOut = dir.filePath("sample-720p.gif");
            QVERIFY(QFileInfo::exists(gifOut));
            QImage gifImg(gifOut);
            QVERIFY(!gifImg.isNull());
            QCOMPARE(gifImg.size(), QSize(1280, 720));
        }
    }

    void bundledPluginsTranslateTheirText()
    {
        // Every text the bundled plugins show is English source text, to be
        // looked up in their catalogs like any other plugin's.
        QTemporaryDir copy;
        QVERIFY(QProcess::execute("cp", {"-r", bundled() + "/tailscale", copy.path()}) == 0);
        QDir(copy.filePath("tailscale")).mkpath("i18n");
        write(copy.filePath("tailscale/i18n/da.json"), R"({"Machines": "Maskiner", "Sending to %1…": "Sender til %1…"})");
        const QString bin = binWith(copy.filePath("bin"), {{"tailscale", "#!/bin/sh\n"}});
        const auto path = pathAt(bin);
        const auto plugin = Plugins::read({copy.path()}, "da").value(0);
        QCOMPARE(Plugins::text(plugin, QJsonValue(plugin.viewLabel)), QString("Maskiner"));
        QCOMPARE(Plugins::text(plugin, QJsonArray{plugin.actions[0].busy, "studio"}), QString("Sender til studio…"));
    }

    void backendDestructionCancelsQueuedPluginDescribe()
    {
        QTemporaryDir folder, files;
        QVERIFY(folder.isValid() && files.isValid());
        const QString file = files.filePath("note.txt");
        write(file, "hello");
        writePlugin(folder.path(), "notes", R"({"folio": 1, "details": {"command": ["./describe"]}})",
                    {{"describe", "#!/bin/sh\necho \"$1\" >> asked\necho '[[\"Seen\", \"yes\"]]'\n"}});

        Plugins plugins("en", {folder.path()}, files.filePath("folio.conf"));
        QSignalSpy ready(&plugins, &Plugins::detailsChanged);
        QVERIFY(ready.wait(5000));

        const QDateTime when = QFileInfo(file).lastModified();
        auto entered = std::make_shared<QSemaphore>();
        auto release = std::make_shared<QSemaphore>();
        auto unblock = qScopeGuard([release] { release->release(); });
        // Hold the key in m_asking while a Backend queues behind this waiter.
        QVERIFY(plugins.describe(
            file, "text/plain", when,
            [entered, release] {
                entered->release();
                release->acquire();
                return false;
            },
            [] {}));
        QVERIFY(entered->tryAcquire(1, 5000));

        {
            Backend backend(files.path());
            backend.setPlugins(&plugins);
            backend.describe(QVariantMap{{"path", file}, {"kind", "text"}, {"mime", "text/plain"}, {"modified", when}});
        } // ~Backend() must bump *m_describing so the queued waiter is skipped.

        // A sentinel waiter queued behind the destroyed Backend only has its
        // `wanted` callback invoked if the Backend waiter was skipped rather
        // than running the details command.
        auto sentinelReached = std::make_shared<std::atomic<bool>>(false);
        QVERIFY(plugins.describe(
            file, "text/plain", when,
            [sentinelReached] {
                sentinelReached->store(true);
                return false;
            },
            [] {}));

        release->release();
        QTRY_VERIFY(sentinelReached->load());
        QVERIFY(!QFileInfo::exists(folder.filePath("notes/asked")));
        QVERIFY(plugins.details(file, when).isEmpty());
    }

    void pluginsReloadClearsAskingWaitersWithoutLeaking()
    {
        QTemporaryDir folder, files;
        QVERIFY(folder.isValid() && files.isValid());
        const QString file = files.filePath("doc.txt");
        write(file, "hello");
        writePlugin(folder.path(), "notes", R"({"folio": 1, "details": {"command": ["./describe"]}})",
                    {{"describe", "#!/bin/sh\necho '[[\"Mark\", \"v1\"]]'\n"}});

        Plugins plugins("en", {folder.path()}, files.filePath("folio.conf"));
        QSignalSpy changed(&plugins, &Plugins::detailsChanged);
        QVERIFY(changed.wait(5000));

        const QDateTime when = QFileInfo(file).lastModified();
        auto entered = std::make_shared<QSemaphore>();
        auto release = std::make_shared<QSemaphore>();
        auto unblock = qScopeGuard([release] { release->release(); });
        int staleDone = 0;
        // First waiter blocks before running; second waiter queues behind it.
        QVERIFY(plugins.describe(
            file, "text/plain", when,
            [entered, release] {
                entered->release();
                release->acquire();
                return false;
            },
            [&] { ++staleDone; }));
        QVERIFY(plugins.describe(
            file, "text/plain", when, [] { return true; }, [&] { ++staleDone; }));
        QVERIFY(entered->tryAcquire(1, 5000));

        // Remove the plugin and reload via setLanguage (which does not call
        // refresh()'s global forgetDetails). The queued waiters must not leak
        // or block future describe() calls once the plugin returns.
        QVERIFY(QDir(folder.filePath("notes")).removeRecursively());
        changed.clear();
        plugins.setLanguage("da");
        QVERIFY(changed.wait(5000));
        release->release();
        QCoreApplication::processEvents();
        QCOMPARE(staleDone, 0);

        // Restore the plugin with a new details output and reload again.
        writePlugin(folder.path(), "notes", R"({"folio": 1, "details": {"command": ["./describe"]}})",
                    {{"describe", "#!/bin/sh\necho '[[\"Mark\", \"v2\"]]'\n"}});
        changed.clear();
        plugins.setLanguage("en");
        QVERIFY(changed.wait(5000));

        int doneCount = 0;
        QVERIFY(plugins.describe(
            file, "text/plain", when, [] { return true; }, [&] { ++doneCount; }));
        QTRY_COMPARE(doneCount, 1);
        QCOMPARE(plugins.details(file, when), QVariantList({QVariantList{"Mark", "v2"}}));

        // Changing a plugin's details command on reload drops its stale cache
        // and serves the new command's answer. Also verify that an obsolete
        // queued worker whose wanted() still returns true does not launch the
        // old command once reload bumps the plugin's details generation.
        const QString marker = files.filePath("old-ran");
        writePlugin(folder.path(), "notes", R"({"folio": 1, "details": {"command": ["./describe_old"]}})",
                    {{"describe_old", "#!/bin/sh\necho ran > \"" + marker.toUtf8() + "\"\necho '[[\"Mark\", \"old\"]]'\n"}});
        changed.clear();
        plugins.setLanguage("da");
        QVERIFY(changed.wait(5000));
        QVERIFY(plugins.details(file, when).isEmpty());

        auto entered2 = std::make_shared<QSemaphore>();
        auto release2 = std::make_shared<QSemaphore>();
        auto unblock2 = qScopeGuard([release2] { release2->release(); });
        auto obsoleteWorkerDone = std::make_shared<std::atomic<bool>>(false);
        auto onWorkerFinish = std::shared_ptr<void>(nullptr, [obsoleteWorkerDone](void *) {
            obsoleteWorkerDone->store(true);
        });
        QVERIFY(plugins.describe(
            file, "text/plain", when,
            [entered2, release2, onWorkerFinish] {
                entered2->release();
                release2->acquire();
                return true; // Same file is still selected, but generation changed.
            },
            [&] { ++staleDone; }));
        onWorkerFinish.reset();
        QVERIFY(entered2->tryAcquire(1, 5000));

        writePlugin(folder.path(), "notes", R"({"folio": 1, "details": {"command": ["./describe2"]}})",
                    {{"describe2", "#!/bin/sh\necho '[[\"Mark\", \"v3\"]]'\n"}});
        changed.clear();
        plugins.setLanguage("en");
        QVERIFY(changed.wait(5000));
        QVERIFY(plugins.details(file, when).isEmpty());
        release2->release();
        QTRY_VERIFY(obsoleteWorkerDone->load());

        QVERIFY(plugins.describe(
            file, "text/plain", when, [] { return true; }, [&] { ++doneCount; }));
        QTRY_COMPARE(doneCount, 2);
        QCOMPARE(plugins.details(file, when), QVariantList({QVariantList{"Mark", "v3"}}));
        QCoreApplication::processEvents();
        QVERIFY(!QFileInfo::exists(marker));
        QCOMPARE(staleDone, 0);
    }

    void columnsPluginEmptyTextWrapsInsideColumn()
    {
        QTemporaryDir home, pluginDir;
        QVERIFY(home.isValid() && pluginDir.isValid());
        const QString emptyDir = home.filePath("empty");
        QVERIFY(QDir().mkpath(emptyDir));
        const QString pluginPath = QStringLiteral("plugin:snapshots");
        const QString emptyText = QStringLiteral("No snapshots have been taken yet for <b>this</b> machine");

        writePlugin(pluginDir.path(), "snapshots",
                    R"({"folio": 1, "poll": {"command": ["./poll"]}, "section": {"title": "Snapshots"},
                        "view": {"title": "Snapshots", "label": "All", "empty": "No snapshots have been taken yet for <b>this</b> machine"}})",
                    {{"poll", "#!/bin/sh\necho '{\"items\": []}'\n"}});
        Plugins plugins("en", {pluginDir.path()}, home.filePath("folio.conf"));
        QTRY_VERIFY(plugins.hasView(pluginPath));

        Backend backend(home.path());
        backend.setPlugins(&plugins);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));

        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                width: 900; height: 480; visible: true
                FolderColumns { id: columns; objectName: "columns"; anchors.fill: parent }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ColumnsPluginEmptyTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));

        auto *columns = window->findChild<QQuickItem *>("columns");
        QVERIFY(columns);
        QQuickItem *here = nullptr;
        std::function<void(QQuickItem *)> findHere = [&](QQuickItem *item) {
            if (here)
                return;
            if (item->inherits("QQuickListView") && item->property("model").value<QObject *>() == backend.folder()) {
                here = item;
                return;
            }
            for (QQuickItem *child : item->childItems())
                findHere(child);
        };
        findHere(columns);
        QVERIFY(here);

        QQuickItem *placeholder = nullptr;
        for (QQuickItem *child : here->childItems()) {
            if (child->property("text").isValid() && child->property("textFormat").isValid()) {
                placeholder = child;
                break;
            }
        }
        QVERIFY(placeholder);

        backend.navigate(pluginPath);
        QTRY_VERIFY(backend.path() == pluginPath && !backend.folder()->loading());
        QTRY_VERIFY(placeholder->isVisible());
        QCOMPARE(placeholder->property("text").toString(), emptyText);
        QCOMPARE(placeholder->property("textFormat").toInt(), int(Qt::PlainText));
        QVERIFY(placeholder->x() >= 0);
        QVERIFY(placeholder->x() + placeholder->width() <= here->width());
        QVERIFY(placeholder->property("paintedWidth").toReal() <= placeholder->width() + 1.0);
        QVERIFY(placeholder->property("lineCount").toInt() >= 2);

        // Regular empty folders keep showing "Empty".
        backend.navigate(emptyDir);
        QTRY_VERIFY(backend.path() == emptyDir && !backend.folder()->loading());
        QTRY_COMPARE(placeholder->property("text").toString(), QStringLiteral("Empty"));
    }

    void scriptsDiscoverExecutableAndSkipNonExecutableAndHidden()
    {
        QTemporaryDir data, external;
        QVERIFY(data.isValid() && external.isValid());
        const auto guard = dataHomeAt(data.path());

        QCOMPARE(Scripts::defaultFolders(),
                 QStringList({data.filePath("folio/scripts"), data.filePath("nautilus/scripts")}));
        QVERIFY(Scripts::discover().isEmpty());

        auto writeScript = [](const QString &path, const QByteArray &body = "#!/bin/sh\nexit 0\n", bool exec = true) {
            QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(body);
            file.close();
            QFileDevice::Permissions perms = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
            if (exec)
                perms |= QFileDevice::ExeOwner;
            QVERIFY(file.setPermissions(perms));
        };

        const QString folio = data.filePath("folio/scripts");
        writeScript(folio + "/run.sh");
        writeScript(folio + "/notes.txt", "plain text\n", false);
        writeScript(folio + "/.hidden.sh");
        writeScript(folio + "/.hidden_dir/inside.sh");
        QVERIFY(QDir().mkpath(folio + "/empty_dir"));
        writeScript(folio + "/nonexec_dir/readme.md", "docs\n", false);

        writeScript(external.filePath("target_exec.sh"));
        writeScript(external.filePath("target_nonexec.sh"), "no exec\n", false);
        QVERIFY(QFile::link(external.filePath("target_exec.sh"), folio + "/linked.sh"));
        QVERIFY(QFile::link(external.filePath("target_nonexec.sh"), folio + "/linked_nonexec.sh"));
        QVERIFY(QFile::link(external.filePath("missing.sh"), folio + "/broken.sh"));

        const QList<Scripts::Entry> found = Scripts::discover();
        QCOMPARE(found.size(), 2);
        QCOMPARE(found[0].name, QStringLiteral("linked.sh"));
        QVERIFY(!found[0].isFolder());
        QCOMPARE(found[0].path, folio + "/linked.sh");
        QCOMPARE(found[1].name, QStringLiteral("run.sh"));
        QVERIFY(!found[1].isFolder());
        QCOMPARE(found[1].path, folio + "/run.sh");
    }

    void scriptsSupportNestedSubfoldersAndPreventSymlinkCycles()
    {
        QTemporaryDir data, external;
        QVERIFY(data.isValid() && external.isValid());
        const auto guard = dataHomeAt(data.path());

        auto writeScript = [](const QString &path) {
            QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("#!/bin/sh\nexit 0\n");
            file.close();
            QVERIFY(file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        };

        const QString root = data.filePath("folio/scripts");
        writeScript(root + "/TopScript");
        writeScript(root + "/Media/Convert");
        writeScript(root + "/Media/Images/Resize");
        writeScript(external.filePath("helper.sh"));
        QVERIFY(QFile::link(external.path(), root + "/Shared"));

        // Direct self-cycle, parent cycle, and mutual two-directory cycle.
        QVERIFY(QFile::link(root, root + "/loop_root"));
        QVERIFY(QFile::link(root + "/Media", root + "/Media/loop_parent"));
        writeScript(root + "/CycleA/scriptA");
        QVERIFY(QDir().mkpath(root + "/CycleB"));
        QVERIFY(QFile::link(root + "/CycleB", root + "/CycleA/toB"));
        QVERIFY(QFile::link(root + "/CycleA", root + "/CycleB/toA"));

        const QList<Scripts::Entry> found = Scripts::discover();
        auto findByName = [](const QList<Scripts::Entry> &list, const QString &name) -> const Scripts::Entry * {
            for (const Scripts::Entry &e : list)
                if (e.name == name)
                    return &e;
            return nullptr;
        };

        QVERIFY(!findByName(found, QStringLiteral("loop_root")));

        const Scripts::Entry *top = findByName(found, QStringLiteral("TopScript"));
        QVERIFY(top && !top->isFolder());
        QCOMPARE(top->path, root + "/TopScript");

        const Scripts::Entry *shared = findByName(found, QStringLiteral("Shared"));
        QVERIFY(shared && shared->isFolder() && shared->children.size() == 1);
        QCOMPARE(shared->children[0].name, QStringLiteral("helper.sh"));

        const Scripts::Entry *media = findByName(found, QStringLiteral("Media"));
        QVERIFY(media && media->isFolder());
        QCOMPARE(media->children.size(), 2);
        QCOMPARE(media->children[0].name, QStringLiteral("Convert"));
        QVERIFY(!media->children[0].isFolder());
        QCOMPARE(media->children[1].name, QStringLiteral("Images"));
        QVERIFY(media->children[1].isFolder());
        QCOMPARE(media->children[1].children.size(), 1);
        QCOMPARE(media->children[1].children[0].name, QStringLiteral("Resize"));
        QCOMPARE(media->children[1].children[0].path, root + "/Media/Images/Resize");

        const Scripts::Entry *cycleA = findByName(found, QStringLiteral("CycleA"));
        QVERIFY(cycleA && cycleA->isFolder() && cycleA->children.size() == 1);
        QCOMPARE(cycleA->children[0].name, QStringLiteral("scriptA"));

        const Scripts::Entry *cycleB = findByName(found, QStringLiteral("CycleB"));
        QVERIFY(cycleB && cycleB->isFolder() && cycleB->children.size() == 1);
        QCOMPARE(cycleB->children[0].name, QStringLiteral("toA"));
        QVERIFY(cycleB->children[0].isFolder() && cycleB->children[0].children.size() == 1);
        QCOMPARE(cycleB->children[0].children[0].name, QStringLiteral("scriptA"));
    }

    void scriptsDeduplicateWithFolioPrecedence()
    {
        QTemporaryDir data;
        QVERIFY(data.isValid());
        const auto guard = dataHomeAt(data.path());

        auto writeScript = [](const QString &path, bool exec = true) {
            QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("#!/bin/sh\nexit 0\n");
            file.close();
            QFileDevice::Permissions perms = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
            if (exec)
                perms |= QFileDevice::ExeOwner;
            QVERIFY(file.setPermissions(perms));
        };

        const QString folio = data.filePath("folio/scripts");
        const QString nautilus = data.filePath("nautilus/scripts");

        writeScript(folio + "/dup.sh");
        writeScript(folio + "/only_folio.sh");
        writeScript(folio + "/Tools/shared.sh");
        writeScript(folio + "/Tools/folio_tool.sh");
        writeScript(folio + "/conflict");
        writeScript(folio + "/dir_wins/inner.sh");
        writeScript(folio + "/nonexec_shadow.sh", false);

        writeScript(nautilus + "/dup.sh");
        writeScript(nautilus + "/only_nautilus.sh");
        writeScript(nautilus + "/Tools/shared.sh");
        writeScript(nautilus + "/Tools/nautilus_tool.sh");
        writeScript(nautilus + "/conflict/nested.sh");
        writeScript(nautilus + "/dir_wins");
        writeScript(nautilus + "/nonexec_shadow.sh");

        const QList<Scripts::Entry> found = Scripts::discover();
        auto findByName = [](const QList<Scripts::Entry> &list, const QString &name) -> const Scripts::Entry * {
            for (const Scripts::Entry &e : list)
                if (e.name == name)
                    return &e;
            return nullptr;
        };

        QCOMPARE(found.size(), 7);
        const Scripts::Entry *dup = findByName(found, QStringLiteral("dup.sh"));
        QVERIFY(dup && !dup->isFolder());
        QCOMPARE(dup->path, folio + "/dup.sh");

        const Scripts::Entry *onlyFolio = findByName(found, QStringLiteral("only_folio.sh"));
        QVERIFY(onlyFolio && onlyFolio->path == folio + "/only_folio.sh");

        const Scripts::Entry *onlyNautilus = findByName(found, QStringLiteral("only_nautilus.sh"));
        QVERIFY(onlyNautilus && onlyNautilus->path == nautilus + "/only_nautilus.sh");

        const Scripts::Entry *conflict = findByName(found, QStringLiteral("conflict"));
        QVERIFY(conflict && !conflict->isFolder() && conflict->path == folio + "/conflict");

        const Scripts::Entry *dirWins = findByName(found, QStringLiteral("dir_wins"));
        QVERIFY(dirWins && dirWins->isFolder() && dirWins->children.size() == 1);
        QCOMPARE(dirWins->children[0].path, folio + "/dir_wins/inner.sh");

        const Scripts::Entry *nonExecShadow = findByName(found, QStringLiteral("nonexec_shadow.sh"));
        QVERIFY(nonExecShadow && nonExecShadow->path == nautilus + "/nonexec_shadow.sh");

        const Scripts::Entry *tools = findByName(found, QStringLiteral("Tools"));
        QVERIFY(tools && tools->isFolder() && tools->children.size() == 3);
        QCOMPARE(tools->children[0].name, QStringLiteral("folio_tool.sh"));
        QCOMPARE(tools->children[0].path, folio + "/Tools/folio_tool.sh");
        QCOMPARE(tools->children[1].name, QStringLiteral("nautilus_tool.sh"));
        QCOMPARE(tools->children[1].path, nautilus + "/Tools/nautilus_tool.sh");
        QCOMPARE(tools->children[2].name, QStringLiteral("shared.sh"));
        QCOMPARE(tools->children[2].path, folio + "/Tools/shared.sh");

        Plugins plugins(QStringLiteral("en"), {data.filePath("no-plugins")}, data.filePath("folio.conf"));
        QCOMPARE(plugins.scripts(), Scripts::toVariantList(found));
    }

    void scriptsRunDetachedWithArgsWorkingDirAndNautilusEnv()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString workDir = dir.filePath("work folder");
        QVERIFY(QDir().mkpath(workDir));
        const QString subDir = workDir + "/sub";
        QVERIFY(QDir().mkpath(subDir));
        const QString fileA = workDir + "/hello world.txt";
        const QString fileB = workDir + "/note#1.txt";
        const QString fileNested = subDir + "/IMG_001.jpg";
        write(fileA, "a");
        write(fileB, "b");
        write(fileNested, "c");

        const QString uriA = QUrl::fromLocalFile(fileA).toString(QUrl::FullyEncoded);
        const QString uriB = QUrl::fromLocalFile(fileB).toString(QUrl::FullyEncoded);
        const QString uriNested = QUrl::fromLocalFile(fileNested).toString(QUrl::FullyEncoded);
        const QString uriWork = QUrl::fromLocalFile(workDir).toString(QUrl::FullyEncoded);

        // Environment variable formatting for selection, empty space, and Recents.
        {
            const QProcessEnvironment env = Scripts::environment({fileA, fileB}, workDir);
            QCOMPARE(env.value("NAUTILUS_SCRIPT_SELECTED_FILE_PATHS"), fileA + "\n" + fileB + "\n");
            QCOMPARE(env.value("NAUTILUS_SCRIPT_SELECTED_URIS"), uriA + "\n" + uriB + "\n");
            QCOMPARE(env.value("NAUTILUS_SCRIPT_CURRENT_URI"), uriWork);
        }
        {
            const QProcessEnvironment env = Scripts::environment({}, workDir);
            QVERIFY(env.contains("NAUTILUS_SCRIPT_SELECTED_FILE_PATHS"));
            QCOMPARE(env.value("NAUTILUS_SCRIPT_SELECTED_FILE_PATHS"), QString());
            QVERIFY(env.contains("NAUTILUS_SCRIPT_SELECTED_URIS"));
            QCOMPARE(env.value("NAUTILUS_SCRIPT_SELECTED_URIS"), QString());
            QCOMPARE(env.value("NAUTILUS_SCRIPT_CURRENT_URI"), uriWork);
        }
        {
            const QProcessEnvironment env = Scripts::environment({fileA}, QStringLiteral("recent:"));
            QCOMPARE(env.value("NAUTILUS_SCRIPT_CURRENT_URI"), uriWork);
        }

        auto writeRecorder = [](const QString &scriptPath, const QString &outFile) {
            QFile file(scriptPath);
            QVERIFY(file.open(QIODevice::WriteOnly));
            const QByteArray body =
                "#!/bin/sh\n"
                "out='" + outFile.toUtf8() + "'\n"
                "tmp=\"$out.tmp\"\n"
                "{\n"
                "  printf 'PWD=%s\\n' \"$PWD\"\n"
                "  printf 'ARGC=%s\\n' \"$#\"\n"
                "  for a in \"$@\"; do\n"
                "    printf 'ARG=%s\\n' \"$a\"\n"
                "  done\n"
                "  printf 'PATHS_START\\n%sPATHS_END\\n' \"$NAUTILUS_SCRIPT_SELECTED_FILE_PATHS\"\n"
                "  printf 'URIS_START\\n%sURIS_END\\n' \"$NAUTILUS_SCRIPT_SELECTED_URIS\"\n"
                "  printf 'CURRENT=%s\\n' \"$NAUTILUS_SCRIPT_CURRENT_URI\"\n"
                "} > \"$tmp\" && mv \"$tmp\" \"$out\"\n";
            file.write(body);
            file.close();
            QVERIFY(file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        };

        // Detached launch with descendants of workingDir passes relative CLI args
        // while keeping absolute paths and URIs in Nautilus env vars.
        const QString outSelected = dir.filePath("selected.out");
        const QString scriptSelected = dir.filePath("record_selected.sh");
        writeRecorder(scriptSelected, outSelected);
        QString error;
        QVERIFY2(Scripts::run(scriptSelected, {fileA, fileB, fileNested}, workDir, &error), qPrintable(error));
        QVERIFY(error.isEmpty());
        QTRY_VERIFY(QFile::exists(outSelected));
        const QString expectedSelected =
            "PWD=" + QFileInfo(workDir).canonicalFilePath() + "\n"
            "ARGC=3\n"
            "ARG=hello world.txt\n"
            "ARG=note#1.txt\n"
            "ARG=sub/IMG_001.jpg\n"
            "PATHS_START\n" + fileA + "\n" + fileB + "\n" + fileNested + "\nPATHS_END\n"
            "URIS_START\n" + uriA + "\n" + uriB + "\n" + uriNested + "\nURIS_END\n"
            "CURRENT=" + uriWork + "\n";
        QCOMPARE(QString::fromUtf8(contents(outSelected)), expectedSelected);

        // Outside selections, sibling directories sharing a path prefix, and
        // workingDir itself stay absolute; symlinks inside workingDir stay relative.
        const QString otherDir = dir.filePath("other");
        const QString siblingDir = dir.filePath("work folder2");
        QVERIFY(QDir().mkpath(otherDir));
        QVERIFY(QDir().mkpath(siblingDir));
        const QString fileOutside = otherDir + "/outside.txt";
        const QString fileSibling = siblingDir + "/sibling.txt";
        write(fileOutside, "o");
        write(fileSibling, "s");
        const QString linkOut = workDir + "/link_out.txt";
        QVERIFY(QFile::link(fileOutside, linkOut));

        const QString uriOutside = QUrl::fromLocalFile(fileOutside).toString(QUrl::FullyEncoded);
        const QString uriSibling = QUrl::fromLocalFile(fileSibling).toString(QUrl::FullyEncoded);
        const QString uriLinkOut = QUrl::fromLocalFile(linkOut).toString(QUrl::FullyEncoded);

        const QString outOutside = dir.filePath("outside.out");
        const QString scriptOutside = dir.filePath("record_outside.sh");
        writeRecorder(scriptOutside, outOutside);
        QVERIFY2(Scripts::run(scriptOutside, {fileA, linkOut, fileOutside, fileSibling, workDir}, workDir, &error),
                 qPrintable(error));
        QVERIFY(error.isEmpty());
        QTRY_VERIFY(QFile::exists(outOutside));
        const QString expectedOutside =
            "PWD=" + QFileInfo(workDir).canonicalFilePath() + "\n"
            "ARGC=5\n"
            "ARG=hello world.txt\n"
            "ARG=link_out.txt\n"
            "ARG=" + fileOutside + "\n"
            "ARG=" + fileSibling + "\n"
            "ARG=" + workDir + "\n"
            "PATHS_START\n" + fileA + "\n" + linkOut + "\n" + fileOutside + "\n" + fileSibling + "\n" + workDir + "\nPATHS_END\n"
            "URIS_START\n" + uriA + "\n" + uriLinkOut + "\n" + uriOutside + "\n" + uriSibling + "\n" + uriWork + "\nURIS_END\n"
            "CURRENT=" + uriWork + "\n";
        QCOMPARE(QString::fromUtf8(contents(outOutside)), expectedOutside);

        // Symlinked workingDir resolves canonical descendants to relative args
        // while keeping sibling prefix directories absolute.
        const QString workLink = dir.filePath("work link");
        QVERIFY(QFile::link(workDir, workLink));
        const QString uriWorkLink = QUrl::fromLocalFile(workLink).toString(QUrl::FullyEncoded);
        const QString outSymlink = dir.filePath("symlink.out");
        const QString scriptSymlink = dir.filePath("record_symlink.sh");
        writeRecorder(scriptSymlink, outSymlink);
        QVERIFY2(Scripts::run(scriptSymlink, {fileNested, fileSibling}, workLink, &error), qPrintable(error));
        QVERIFY(error.isEmpty());
        QTRY_VERIFY(QFile::exists(outSymlink));
        const QString expectedSymlink =
            "PWD=" + QFileInfo(workDir).canonicalFilePath() + "\n"
            "ARGC=2\n"
            "ARG=sub/IMG_001.jpg\n"
            "ARG=" + fileSibling + "\n"
            "PATHS_START\n" + fileNested + "\n" + fileSibling + "\nPATHS_END\n"
            "URIS_START\n" + uriNested + "\n" + uriSibling + "\nURIS_END\n"
            "CURRENT=" + uriWorkLink + "\n";
        QCOMPARE(QString::fromUtf8(contents(outSymlink)), expectedSymlink);

        // Detached launch on empty space passes zero args and empty selection vars.
        const QString outEmpty = dir.filePath("empty.out");
        const QString scriptEmpty = dir.filePath("record_empty.sh");
        writeRecorder(scriptEmpty, outEmpty);
        QVERIFY2(Scripts::run(scriptEmpty, {}, workDir, &error), qPrintable(error));
        QTRY_VERIFY(QFile::exists(outEmpty));
        const QString expectedEmpty =
            "PWD=" + QFileInfo(workDir).canonicalFilePath() + "\n"
            "ARGC=0\n"
            "PATHS_START\nPATHS_END\n"
            "URIS_START\nURIS_END\n"
            "CURRENT=" + uriWork + "\n";
        QCOMPARE(QString::fromUtf8(contents(outEmpty)), expectedEmpty);

        // Non-executable or missing scripts fail cleanly with an error.
        const QString nonExec = dir.filePath("no_exec.sh");
        write(nonExec, "#!/bin/sh\nexit 0\n");
        QVERIFY(QFile::setPermissions(nonExec, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        QVERIFY(!Scripts::run(nonExec, {fileA}, workDir, &error));
        QVERIFY(!error.isEmpty());
        error.clear();
        QVERIFY(!Scripts::run(dir.filePath("missing.sh"), {fileA}, workDir, &error));
        QVERIFY(!error.isEmpty());
    }

    void scriptsFallbackToShellOnlyForShebanglessTextScripts()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString workDir = dir.filePath("work");
        const QString scriptsDir = dir.filePath("scripts");
        QVERIFY(QDir().mkpath(workDir) && QDir().mkpath(scriptsDir));
        const QString fileA = workDir + "/hello world.txt";
        write(fileA, "a");

        // An executable text script without a #! line is discovered and runs via /bin/sh.
        const QString outNoShebang = dir.filePath("no_shebang.out");
        const QString noShebang = scriptsDir + "/no_shebang.sh";
        write(noShebang,
              "out='" + outNoShebang.toUtf8() + "'\n"
              "printf 'ARGC=%s|ARG1=%s|PATHS=%s' \"$#\" \"$1\" \"$NAUTILUS_SCRIPT_SELECTED_FILE_PATHS\" > \"$out.tmp\""
              " && mv \"$out.tmp\" \"$out\"\n");
        QVERIFY(QFile::setPermissions(noShebang, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        const QList<Scripts::Entry> found = Scripts::discover({scriptsDir});
        QCOMPARE(found.size(), 1);
        QCOMPARE(found[0].path, noShebang);

        QString error;
        QVERIFY2(Scripts::run(found[0].path, {fileA}, workDir, &error), qPrintable(error));
        QVERIFY(error.isEmpty());
        QTRY_VERIFY(QFile::exists(outNoShebang));
        QCOMPARE(QString::fromUtf8(contents(outNoShebang)),
                 QStringLiteral("ARGC=1|ARG1=hello world.txt|PATHS=") + fileA + "\n");

        // An invalid/foreign ELF binary fails with an error and does not fall back to /bin/sh.
        const QString elfMarker = dir.filePath("elf_ran");
        const QString badElf = scriptsDir + "/bad_elf";
        write(badElf, QByteArray("\x7f" "ELF\n: > '") + elfMarker.toUtf8() + "'\n");
        QVERIFY(QFile::setPermissions(badElf, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        error.clear();
        QVERIFY(!Scripts::run(badElf, {fileA}, workDir, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!QFile::exists(elfMarker));
    }
};

QTEST_MAIN(PluginsTests)
#include "test_plugins.moc"
