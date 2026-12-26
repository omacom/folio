#include "test_helpers.h"

#include <QDBusConnection>
#include <QDBusMetaType>
#include <QDBusServer>
#include <QFontDatabase>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QQmlPropertyMap>
#include <QSignalSpy>

#include <cmath>

#include "chooser.h"
#include "foreignparent.h"
#include "previewer.h"

// WCAG contrast, to check that the tooltip colors read on a palette.
static double contrast(const QColor &a, const QColor &b)
{
    auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
    const auto lum = [&](const QColor &c) {
        return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
    };
    const double x = lum(a), y = lum(b);
    return (std::max(x, y) + .05) / (std::min(x, y) + .05);
}

// Takes the options of a call, as the chooser does.
class OptionsSink : public QObject {
    Q_OBJECT

public:
    QList<QVariantMap> received;

public slots:
    void Take(const QVariantMap &options) { received << options; }
};

// Options as an app's call brings them to the chooser: sent over a D-Bus
// connection of their own, so compound values arrive still marshalled.
static QVariantMap overDBus(const QVariantMap &options)
{
    ChooserFilter::registerTypes();
    qDBusRegisterMetaType<QByteArrayList>();
    QDBusServer server;
    OptionsSink sink;
    QString peer;
    QObject::connect(&server, &QDBusServer::newConnection, &sink, [&](const QDBusConnection &connection) {
        QDBusConnection(connection).registerObject("/", &sink, QDBusConnection::ExportAllSlots);
        peer = connection.name();
    });
    QDBusConnection app = QDBusConnection::connectToPeer(server.address(), "chooser-test-app");
    if (!QTest::qWaitFor([&] { return !peer.isEmpty(); }))
        return {};
    QDBusMessage call = QDBusMessage::createMethodCall({}, "/", {}, "Take");
    call << options;
    app.send(call);
    const bool arrived = QTest::qWaitFor([&] { return !sink.received.isEmpty(); });
    QDBusConnection::disconnectFromPeer("chooser-test-app");
    QDBusConnection::disconnectFromPeer(peer);
    return arrived ? sink.received.value(0) : QVariantMap();
}

static ChooserRequest chooserRequest(ChooserRequest::Mode mode, const QVariantMap &options, QString *error)
{
    return ChooserRequest::read(mode, "Pick", overDBus(options), error);
}

class ThemeChooserTests : public FolioTestBase {
    Q_OBJECT

private slots:
    void themeFallsBack()
    {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
    }

    void themeReadsThePalette()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        write(dir.path() + "/theme/colors.toml",
              "mode = \"light\"\naccent = \"#112233\"\nbackground = \"#FFFCF0\"\nforeground = \"#100F0F\"\n");
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#FFFCF0"));
        // Missing derived backgrounds fall back to the base.
        QCOMPARE(theme.darkBackground(), QColor("#FFFCF0"));
        QVERIFY(theme.light());
    }

    void themeDerivesALighterBackgroundWhenItMatches()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        write(dir.filePath("theme/colors.toml"), "background = \"#101315\"\nforeground = \"#e0e0e0\"\nlighter_background = \"#101315\"\n");
        Theme same(dir.path());
        QCOMPARE(same.background(), QColor("#101315"));
        QVERIFY(same.lighterBackground() != same.background());
        QVERIFY(same.lighterBackground().lightnessF() > same.background().lightnessF());

        write(dir.filePath("theme/colors.toml"), "background = \"#101315\"\nforeground = \"#e0e0e0\"\nlighter_background = \"#2a2e36\"\n");
        Theme distinct(dir.path());
        QCOMPARE(distinct.lighterBackground(), QColor("#2a2e36"));
    }

    // A hover message is a small surface over the pane. It steps away from
    // the pane in the theme's own direction (darker when light, lighter when
    // dark), stays distinct, and writes its words in a readable ink.
    void themePaintsTooltipsFromThePalette()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        write(dir.filePath("theme/colors.toml"),
              "mode = \"light\"\nbackground = \"#faf4ed\"\ndark_background = \"#ede7e1\"\nlighter_background = \"#f2e9e1\"\nforeground = \"#575279\"\n");
        Theme light(dir.path());
        QVERIFY(light.tooltipBackground() != light.lighterBackground());
        QVERIFY(light.tooltipBackground().lightnessF() < light.background().lightnessF());
        QVERIFY(contrast(light.tooltipBackground(), light.background()) >= 1.4);
        QVERIFY(contrast(light.tooltipForeground(), light.tooltipBackground()) >= 4.5);

        write(dir.filePath("theme/colors.toml"),
              "background = \"#1a1b26\"\ndark_background = \"#13141c\"\nlighter_background = \"#24283b\"\nforeground = \"#a9b1d6\"\n");
        Theme dark(dir.path());
        QVERIFY(dark.tooltipBackground() != dark.darkBackground());
        QVERIFY(dark.tooltipBackground().lightnessF() > dark.background().lightnessF());
        QVERIFY(contrast(dark.tooltipBackground(), dark.background()) >= 1.4);
        QVERIFY(contrast(dark.tooltipForeground(), dark.tooltipBackground()) >= 4.5);

        write(dir.filePath("theme/colors.toml"),
              "background = \"#16161a\"\nforeground = \"#c8c8d0\"\n");
        Theme plain(dir.path());
        QVERIFY(contrast(plain.tooltipBackground(), plain.background()) >= 1.4);
        QVERIFY(contrast(plain.tooltipForeground(), plain.tooltipBackground()) >= 4.5);
    }

    // A folder card sits on the pane; when a theme's lighter background nearly
    // matches the background the card nearly vanishes (#24). The fill keeps a
    // floor without touching the palette the rest of Folio draws with.
    void themeFloorsTheFolderCard()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        write(dir.filePath("theme/colors.toml"),
              "background = \"#faf4ed\"\nlighter_background = \"#f2e9e1\"\nforeground = \"#575279\"\n");
        Theme low(dir.path());
        QVERIFY(contrast(low.folderFill(), low.background()) >= 1.4);
        QVERIFY(low.folderFill() != low.lighterBackground());
        // The palette itself is untouched: tiles and panels keep its color.
        QCOMPARE(low.lighterBackground(), QColor("#f2e9e1"));
        // A card that already reads keeps the theme's own color.
        write(dir.filePath("theme/colors.toml"),
              "mode = \"light\"\nbackground = \"#ffffff\"\nlighter_background = \"#c0c0c0\"\nforeground = \"#000000\"\n");
        Theme passing(dir.path());
        QCOMPARE(passing.folderFill(), QColor("#c0c0c0"));
    }

    // Folio's font is the system's fixed-width one, Omarchy's pick, followed
    // live: omarchy-font-set rewrites fontconfig's monospace in
    // ~/.config/fontconfig/fonts.conf, and the window takes it without a
    // restart. Its size scales Folio's text from Omarchy's default, 11pt.
    void themeFollowsTheSystemFont()
    {
        QCOMPARE(Theme::textScaleFor(11), 1.0);
        QCOMPARE(Theme::textScaleFor(13.2), 1.2);
        QCOMPARE(Theme::textScaleFor(22), 2.0);
        QCOMPARE(Theme::textScaleFor(40), 2.0);
        QCOMPARE(Theme::textScaleFor(4), 0.75);
        QCOMPARE(Theme::textScaleFor(-1), 1.0);

        QTemporaryDir config;
        const auto configEnv = envGuard("XDG_CONFIG_HOME", config.path());
        // A real family other than what monospace means now, that fontconfig
        // knows by that name (not a generic one like Monospace, which a
        // machine with few fonts lists as a family of its own).
        const QString before = Theme::resolveFamily("monospace");
        // A machine without fonts (CI's container) resolves monospace to
        // nothing real, and has none to switch to.
        if (before.compare("monospace", Qt::CaseInsensitive) == 0)
            QSKIP("fontconfig knows no real fonts here");
        const QStringList generic{"monospace", "sans-serif", "sans serif", "sans", "serif", "system-ui"};
        QString other;
        for (const QString &family : QFontDatabase::families())
            if (family.compare(before, Qt::CaseInsensitive) != 0 && !generic.contains(family.toLower())
                && Theme::resolveFamily(family) == family) {
                other = family;
                break;
            }
        if (other.isEmpty())
            QSKIP("no second font family is installed");

        Theme theme(config.filePath("theme"));
        QSignalSpy changed(&theme, &Theme::fontChanged);
        theme.followSystemFont();
        QCOMPARE(QGuiApplication::font().family(), theme.fontFamily());
        QVERIFY(theme.fontFamily() != other);

        // As omarchy-font-set writes it.
        QDir(config.path()).mkpath("fontconfig");
        write(config.filePath("fontconfig/fonts.conf"),
              "<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">\n<fontconfig>\n"
              "  <match target=\"pattern\">\n    <test name=\"family\" qual=\"any\"><string>monospace</string></test>\n"
              "    <edit name=\"family\" mode=\"prepend_first\" binding=\"strong\"><string>" + other.toUtf8() + "</string></edit>\n"
              "  </match>\n</fontconfig>\n");
        QTRY_COMPARE_WITH_TIMEOUT(theme.fontFamily(), other, 3000);
        QCOMPARE(QGuiApplication::font().family(), other);
        QVERIFY(changed.count() >= 1);

        // A text size change afterwards keeps that font, rather than
        // resolving monospace again as fontconfig had it at startup.
        QDir(config.path()).mkpath("omarchy");
        write(config.filePath("omarchy/shell.toml"), "[font]\nbase-size = 15\n");
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 1.25, 3000);
        QCOMPARE(theme.fontFamily(), other);
    }

    // `omarchy display text size` writes `[font] base-size` to
    // ~/.config/omarchy/shell.toml (12px = 1.0) via atomic rename without
    // changing the platform's font size. Folio follows that file live.
    void themeFollowsOmarchyTextSize()
    {
        QTemporaryDir config;
        const auto configEnv = envGuard("XDG_CONFIG_HOME", config.path());

        // Parser coverage: sections, comments, clamping, missing/reset.
        QCOMPARE(Theme::shellTextScale(config.filePath("missing.toml")), 0.0);
        const QString probe = config.filePath("probe.toml");
        write(probe, "[bar]\nbase-size = 18\n");
        QCOMPARE(Theme::shellTextScale(probe), 0.0);
        write(probe, "[font] # omarchy\n# base-size = 20\nbase-size = 15 # bigger\n");
        QCOMPARE(Theme::shellTextScale(probe), 1.25);
        write(probe, "[font]\nbase-size = 9\n");
        QCOMPARE(Theme::shellTextScale(probe), 0.75);
        // Omarchy's top stop (20px) is not clipped, and larger sizes clamp at 2.0x.
        write(probe, "[font]\nbase-size = 20\n");
        QVERIFY(qFuzzyCompare(Theme::shellTextScale(probe), 20.0 / 12.0));
        write(probe, "[font]\nbase-size = 24\n");
        QCOMPARE(Theme::shellTextScale(probe), 2.0);
        write(probe, "[font]\nbase-size = 30\n");
        QCOMPARE(Theme::shellTextScale(probe), 2.0);
        write(probe, "[font]\nbase-size = 5\n");
        QCOMPARE(Theme::shellTextScale(probe), 0.75);

        const qreal basePoints = QFontDatabase::systemFont(QFontDatabase::FixedFont).pointSizeF();
        const qreal defaultScale = Theme::textScaleFor(basePoints);

        // Theme's own shell.toml sets the default when the user has no override.
        const QString themeDir = config.filePath("theme");
        QDir(themeDir).mkpath("theme");
        write(themeDir + "/theme/shell.toml", "[font]\nbase-size = 14\n");

        Theme theme(themeDir);
        QSignalSpy changed(&theme, &Theme::fontChanged);
        theme.followSystemFont();
        QVERIFY(qFuzzyCompare(theme.textScale(), 14.0 / 12.0));
        QCOMPARE(QGuiApplication::font().pixelSize(), qRound(13 * (14.0 / 12.0)));

        // Creating ~/.config/omarchy/shell.toml overrides the theme live.
        QDir(config.path()).mkpath("omarchy");
        const QString shellPath = config.filePath("omarchy/shell.toml");
        write(shellPath, "[font]\nbase-size = 15\n");
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 1.25, 2000);
        QCOMPARE(QGuiApplication::font().pixelSize(), qRound(13 * 1.25));
        QVERIFY(changed.count() >= 1);

        // Atomic rename (mktemp + mv), matching omarchy-display-text-size.
        const QString tmp = config.filePath("shell.tmp");
        write(tmp, "[font]\nbase-size = 9\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 0.75, 2000);
        QCOMPARE(QGuiApplication::font().pixelSize(), qRound(13 * 0.75));

        // Removing both user and theme base-size returns to the platform font size.
        QFile::remove(themeDir + "/theme/shell.toml");
        write(tmp, "[font]\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_VERIFY_WITH_TIMEOUT(qFuzzyCompare(theme.textScale(), defaultScale), 2000);

        // UI glyphs scale with theme.textScale unless opted out (`scaled: false`).
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        QQmlComponent glyphComp(&engine, QUrl("qrc:/FolioUI/Glyph.qml"));
        QVERIFY2(glyphComp.isReady(), qPrintable(glyphComp.errorString()));
        std::unique_ptr<QQuickItem> glyph(qobject_cast<QQuickItem *>(glyphComp.create()));
        QVERIFY(glyph);
        std::unique_ptr<QQuickItem> fixedGlyph(
            qobject_cast<QQuickItem *>(glyphComp.createWithInitialProperties({{"scaled", false}, {"size", 76.0}})));
        QVERIFY(fixedGlyph);

        write(tmp, "[font]\nbase-size = 18\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 1.5, 2000);
        QCOMPARE(glyph->implicitWidth(), 27.0);
        QCOMPARE(glyph->implicitHeight(), 27.0);
        QCOMPARE(fixedGlyph->implicitWidth(), 76.0);

        // Omarchy's 20px stop and 2.0x cap (24px) both scale live.
        write(tmp, "[font]\nbase-size = 20\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_VERIFY_WITH_TIMEOUT(qFuzzyCompare(theme.textScale(), 20.0 / 12.0), 2000);
        QCOMPARE(QGuiApplication::font().pixelSize(), qRound(13 * (20.0 / 12.0)));

        write(tmp, "[font]\nbase-size = 24\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 2.0, 2000);
        QCOMPARE(QGuiApplication::font().pixelSize(), 26);
        QCOMPARE(glyph->implicitWidth(), 36.0);
        QCOMPARE(glyph->implicitHeight(), 36.0);
        QCOMPARE(fixedGlyph->implicitWidth(), 76.0);
    }

    void themeFollowsHyprlandRounding()
    {
        QTemporaryDir root;
        QVERIFY(QDir(root.path()).mkpath("theme") && QDir(root.path()).mkpath("bin"));
        const QString response = root.filePath("bin/response.json"), command = root.filePath("bin/hyprctl");
        write(command, "#!/bin/sh\ncat '" + response.toUtf8() + "'\n");
        QVERIFY(QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        write(response, "{\"int\":4}");
        QLocalServer hyprland;
        QVERIFY(hyprland.listen(root.filePath("bin/events.sock")));

        Theme theme(root.filePath("theme"), nullptr, command, hyprland.fullServerName());
        QTRY_COMPARE(theme.radius(), 4);
        QTRY_VERIFY(hyprland.hasPendingConnections());
        QLocalSocket *events = hyprland.nextPendingConnection();
        // A theme switch or an edit ends with Hyprland reading its config
        // again, which it says on its event socket; other events don't count.
        write(response, "{\"int\":6}");
        events->write("activewindow>>folio,Files\nconfigrel");
        events->flush();
        // Negative invariant: unrelated and incomplete events must not trigger hyprctl.
        QTest::qWait(300);
        QCOMPARE(theme.radius(), 4);
        events->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 6);
    }

    void themeReadsAgainWhenHyprlandReloadsMidRead()
    {
        // A reload while a read is still running may come after hyprctl
        // answered, so the answer can be old: it's read once more.
        QTemporaryDir dir, state;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        const QString response = state.filePath("response.json"), command = state.filePath("hyprctl"),
                      reading = state.filePath("reading"), release = state.filePath("release");
        write(command, "#!/bin/sh\n"
                       "r=$(cat '" + response.toUtf8() + "')\n"
                       "touch '" + reading.toUtf8() + "'\n"
                       "i=0\n"
                       "while [ ! -f '" + release.toUtf8() + "' ] && [ $i -lt 500 ]; do\n"
                       "  sleep 0.01\n"
                       "  i=$((i + 1))\n"
                       "done\n"
                       "echo \"$r\"\n");
        QVERIFY(QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        write(response, "{\"int\":1}");
        write(release, "1");
        QLocalServer hyprland;
        QVERIFY(hyprland.listen(state.filePath("events.sock")));

        Theme theme(dir.filePath("theme"), nullptr, command, hyprland.fullServerName());
        QTRY_VERIFY(hyprland.hasPendingConnections());
        QLocalSocket *events = hyprland.nextPendingConnection();
        QTRY_COMPARE(theme.radius(), 1);

        QList<int> seenRadii;
        QObject::connect(&theme, &Theme::changed, &theme, [&] { seenRadii << theme.radius(); });

        // Give the in-flight stale read a distinct value (7) from both initial (1)
        // and post-reload (5) so we can prove the stale read is discarded.
        write(response, "{\"int\":7}");
        QFile::remove(reading);
        QFile::remove(release);
        const auto unblock = qScopeGuard([&] { write(release, "1"); });
        emit qGuiApp->applicationStateChanged(Qt::ApplicationActive);
        QTRY_VERIFY(QFileInfo::exists(reading));
        write(response, "{\"int\":5}");
        events->write("configreloaded>>\n");
        events->flush();
        QTRY_COMPARE(events->bytesToWrite(), qint64(0));
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        write(release, "1");
        QTRY_COMPARE(theme.radius(), 5);
        QVERIFY2(!seenRadii.contains(7), "stale mid-read radius 7 should have been discarded");
    }

    void themeLeavesHyprctlAloneUntilSomethingChanges()
    {
        // Each read runs hyprctl, so it's run when the rounding may have
        // changed, not on a timer for as long as Folio is open.
        // Kept out of the theme folder, which Theme watches.
        QTemporaryDir root;
        QVERIFY(QDir(root.path()).mkpath("theme") && QDir(root.path()).mkpath("bin"));
        const QString calls = root.filePath("bin/calls"), command = root.filePath("bin/hyprctl");
        write(command, "#!/bin/sh\necho . >> '" + calls.toUtf8() + "'\necho '{\"int\":2}'\n");
        QVERIFY(QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QLocalServer hyprland;
        QVERIFY(hyprland.listen(root.filePath("bin/events.sock")));

        Theme theme(root.filePath("theme"), nullptr, command, hyprland.fullServerName());
        QTRY_COMPARE(theme.radius(), 2);
        const auto count = [&] {
            QFile file(calls);
            return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
        };
        const qsizetype first = count();
        // Negative invariant: no background timer invokes hyprctl while idle.
        QTest::qWait(1500);
        QCOMPARE(count(), first);
    }

    void themeAsksForRoundingOnlyWhileActive()
    {
        // The fake hyprctl lives outside the theme folder: Theme watches that
        // folder and its parent, and a change there re-reads the rounding
        // whatever the state. Both sit in a private parent, so other programs'
        // temporary files can't count as a change.
        QTemporaryDir root;
        QVERIFY(QDir(root.path()).mkpath("theme") && QDir(root.path()).mkpath("bin"));
        const QString themeDir = root.filePath("theme");
        const QString response = root.filePath("bin/response.json"), command = root.filePath("bin/hyprctl"),
                      running = root.filePath("bin/running");
        write(command, "#!/bin/sh\necho $$ > '" + running.toUtf8() + "'\ncat '" + response.toUtf8()
                           + "'\nrm -f '" + running.toUtf8() + "'\n");
        QVERIFY(QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        write(response, "{\"int\":3}");

        Theme theme(themeDir, nullptr, command);
        QTRY_COMPARE(theme.radius(), 3);
        // Away from Folio, with no reload, a change goes unnoticed, and it's
        // picked up once Folio is back.
        emit qGuiApp->applicationStateChanged(Qt::ApplicationInactive);
        QCoreApplication::processEvents();
        QTRY_VERIFY(!QFileInfo::exists(running));
        write(response, "{\"int\":6}");
        // Negative invariant: rounding stays unchanged while inactive (no background polling).
        QTest::qWait(1500);
        QCOMPARE(theme.radius(), 3);
        emit qGuiApp->applicationStateChanged(Qt::ApplicationActive);
        QTRY_COMPARE(theme.radius(), 6);
    }

    void chooserReadsWhatTheAppAsks()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("photos");
        const QList<ChooserFilter> filters{{"Images", {{0, "*.png"}, {1, "image/jpeg"}}}, {"Text", {{0, "*.txt"}}}};
        QString error;

        ChooserRequest open = chooserRequest(ChooserRequest::Open,
                                             {{"accept_label", "_Open __here"}, {"multiple", true},
                                              {"current_folder", QFile::encodeName(dir.filePath("photos")) + '\0'},
                                              {"filters", QVariant::fromValue(filters)},
                                              {"current_filter", QVariant::fromValue(filters.at(1))},
                                              {"choices", "ignored"}, {"modal", "ignored"}},
                                             &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(open.mode, ChooserRequest::Open);
        QCOMPARE(open.title, QString("Pick"));
        QCOMPARE(open.acceptLabel, QString("Open _here"));
        QVERIFY(open.multiple);
        QVERIFY(!open.directory);
        QCOMPARE(open.folder, dir.filePath("photos"));
        QCOMPARE(open.filters.size(), 2);
        QCOMPARE(open.filters.at(0).rules.at(1).pattern, QString("image/jpeg"));
        QCOMPARE(open.filter, 1);
        QCOMPARE(open.patterns(), QStringList({"*.txt"}));

        // Nothing asked for: one file from home, every file listed.
        ChooserRequest plain = chooserRequest(ChooserRequest::Open, {{"current_folder", QByteArray("/nowhere/at/all")}}, &error);
        QVERIFY(error.isEmpty());
        QVERIFY(!plain.multiple);
        QCOMPARE(plain.folder, QDir::homePath());
        QCOMPARE(plain.filter, -1);
        QCOMPARE(plain.patterns(), QStringList());

        // The first filter when the app names none of them, and one it names
        // with no list is the only one.
        QCOMPARE(chooserRequest(ChooserRequest::Open, {{"filters", QVariant::fromValue(filters)}}, &error).filter, 0);
        QCOMPARE(chooserRequest(ChooserRequest::Open, {{"filters", QVariant::fromValue(filters)},
                                                       {"current_filter", QVariant::fromValue(ChooserFilter{"Other", {}})}},
                                &error).filter, 0);
        ChooserRequest only = chooserRequest(ChooserRequest::Save, {{"current_filter", QVariant::fromValue(filters.at(0))}}, &error);
        QCOMPARE(only.filters, QList<ChooserFilter>{filters.at(0)});
        QCOMPARE(only.filter, 0);
        // Slashes tell a MIME type from a glob, so rules that would be read
        // as the other kind, or are of no kind, are left out.
        QCOMPARE(only.patterns(), QStringList({"*.png", "image/jpeg"}));
        only.filters[0].rules = {{0, "*/x"}, {1, "png"}, {7, "*.png"}, {1, "text/*"}};
        QCOMPARE(only.patterns(), QStringList({"text/*"}));

        // Choosing a folder lists folders only, whatever the filters.
        ChooserRequest folders = chooserRequest(ChooserRequest::Open, {{"directory", true}, {"filters", QVariant::fromValue(filters)}}, &error);
        QVERIFY(folders.directory);
        QVERIFY(folders.filters.isEmpty());
        QCOMPARE(folders.patterns(), QStringList({"inode/directory"}));

        // Saving: the suggested name, or an existing file's folder and name.
        ChooserRequest save = chooserRequest(ChooserRequest::Save, {{"current_name", "notes.txt"},
                                                                   {"current_folder", QFile::encodeName(dir.path())}}, &error);
        QCOMPARE(save.folder, dir.path());
        QCOMPARE(save.name, QString("notes.txt"));
        save = chooserRequest(ChooserRequest::Save, {{"current_name", "other.txt"},
                                                    {"current_file", QFile::encodeName(dir.filePath("photos/cat.png")) + '\0'}}, &error);
        QCOMPARE(save.folder, dir.filePath("photos"));
        QCOMPARE(save.name, QString("cat.png"));

        ChooserRequest many = chooserRequest(ChooserRequest::SaveFiles, {{"files", QVariant::fromValue(QByteArrayList{
                                                                            QByteArray("b.txt\0", 6), "a.txt", "é.txt"})}}, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(many.files, QStringList({"b.txt", "a.txt", "é.txt"}));
    }

    void chooserRefusesMalformedOptionsAndHostileNames()
    {
        // Any process on the session bus can call the chooser: an option of
        // the wrong type is an error, never a crash or a guess.
        const QList<std::pair<QString, QVariant>> wrong{
            {"accept_label", 5},
            {"multiple", "yes"},
            {"directory", QVariant::fromValue(QDBusVariant(true))},
            {"current_folder", "/tmp"},
            {"filters", QStringList{"*.png"}},
            {"filters", QVariant::fromValue(ChooserFilter{"Images", {}})},
            {"current_filter", QVariant::fromValue(QList<ChooserFilter>{})},
        };
        for (const auto &[key, value] : wrong) {
            QString error;
            ChooserRequest::read(ChooserRequest::Open, "", overDBus({{key, value}}), &error);
            QVERIFY2(error.startsWith(key + " must be of type"), qPrintable(key + ": " + error));
        }
        QString error;
        ChooserRequest::read(ChooserRequest::Save, "", overDBus({{"current_name", QByteArray("x")}}), &error);
        QVERIFY(error.startsWith("current_name"));
        ChooserRequest::read(ChooserRequest::SaveFiles, "", overDBus({{"files", QStringList{"a.txt"}}}), &error);
        QVERIFY(error.startsWith("files must be of type aay"));

        // The names an app gives are names, never paths out of the folder
        // the user picks: a suggested one is cut to its last part, and a
        // SaveFiles list holding anything else is refused.
        const QList<std::pair<QString, QString>> suggested{
            {"../../.bashrc", ".bashrc"}, {"/etc/passwd", "passwd"}, {"..", ""}, {".", ""}, {"a/..", ""}, {"dir/", ""}};
        for (const auto &[name, kept] : suggested) {
            const ChooserRequest save = chooserRequest(ChooserRequest::Save, {{"current_name", name}}, &error);
            QVERIFY(error.isEmpty());
            QCOMPARE(save.name, kept);
        }
        // An existing file has to be a real one, by its full path.
        QCOMPARE(chooserRequest(ChooserRequest::Save, {{"current_file", QByteArray("relative.txt")}}, &error).name, QString());
        QCOMPARE(chooserRequest(ChooserRequest::Save, {{"current_file", QByteArray("/tmp/..")}}, &error).name, QString());
        for (const QByteArray &name : {QByteArray("../x"), QByteArray("a/b"), QByteArray("."), QByteArray(".."),
                                       QByteArray(""), QByteArray("/etc/passwd")}) {
            chooserRequest(ChooserRequest::SaveFiles, {{"files", QVariant::fromValue(QByteArrayList{"fine.txt", name})}}, &error);
            QVERIFY2(error.startsWith("files must be bare file names"), name.constData());
        }
        chooserRequest(ChooserRequest::SaveFiles, {{"files", QVariant::fromValue(QByteArrayList{})}}, &error);
        QVERIFY(!error.isEmpty());
        chooserRequest(ChooserRequest::SaveFiles, {}, &error);
        QVERIFY(!error.isEmpty());
    }

    void chooserAnswersForEachMode()
    {
        QTemporaryDir dir;
        const QString here = dir.path();
        QDir(here).mkpath("sub/deeper");
        write(dir.filePath("a.txt"), "x");
        write(dir.filePath("b.txt"), "x");
        const QString a = dir.filePath("a.txt"), b = dir.filePath("b.txt"), sub = dir.filePath("sub");
        ChooserRequest request;

        // Files: what's picked, folders and plugins' items left out, one
        // unless several are asked for.
        QCOMPARE(request.answer(here, {sub, a, b, "plugin:hosts/nas"}, "ignored"), QStringList({a}));
        request.multiple = true;
        QCOMPARE(request.answer(here, {sub, a, b}, {}), QStringList({a, b}));
        QCOMPARE(request.answer(here, {sub}, {}), QStringList());
        QCOMPARE(request.answer(here, {}, {}), QStringList());

        // Folders: an explicit selection wins; with no folder selected, use
        // the one shown. Files and other non-folders do not count as choices.
        request.directory = true;
        QCOMPARE(request.answer(here, {a, sub, dir.filePath("sub/deeper")}, {}), QStringList({sub, dir.filePath("sub/deeper")}));
        QCOMPARE(request.answer(here, {sub}, {}), QStringList({sub}));
        request.multiple = false;
        QCOMPARE(request.answer(here, {a, sub, dir.filePath("sub/deeper")}, {}), QStringList({sub}));
        QCOMPARE(request.answer(here, {sub}, {}), QStringList({sub}));
        QCOMPARE(request.answer(here, {a}, {}), QStringList({here}));
        QCOMPARE(request.answer(here, {}, {}), QStringList({here}));
        QCOMPARE(request.answer("recent:", {}, {}), QStringList());

        // Saving: the folder shown and the name typed, which the user (only)
        // may make a path; a folder or a missing one is no file to save.
        request = {};
        request.mode = ChooserRequest::Save;
        request.name = "suggested.txt";
        QCOMPARE(request.answer(here, {a}, "new.txt"), QStringList({dir.filePath("new.txt")}));
        QCOMPARE(request.answer(here, {}, " a.txt "), QStringList({dir.filePath(" a.txt ")}));
        QCOMPARE(request.answer(here, {}, "sub/deeper/x.txt"), QStringList({dir.filePath("sub/deeper/x.txt")}));
        QCOMPARE(request.answer(here, {}, "../elsewhere.txt"), QStringList({QFileInfo(here).absolutePath() + "/elsewhere.txt"}));
        QCOMPARE(request.answer(here, {}, "~/x.txt"), QStringList({QDir::homePath() + "/x.txt"}));
        QCOMPARE(request.answer(here, {}, sub), QStringList());
        QCOMPARE(request.answer(here, {}, "sub"), QStringList());
        QCOMPARE(request.answer(here, {}, "new/"), QStringList());
        QCOMPARE(request.answer(here, {}, "missing/x.txt"), QStringList());
        QCOMPARE(request.answer(here, {}, "  "), QStringList());
        QCOMPARE(request.answer("recent:", {}, "x.txt"), QStringList());

        // SaveFiles: each name, in order, in the folder shown.
        request.mode = ChooserRequest::SaveFiles;
        request.files = {"z.txt", "a.txt"};
        QCOMPARE(request.answer(sub, {a}, "typed"), QStringList({sub + "/z.txt", sub + "/a.txt"}));
        QCOMPARE(request.answer("plugin:hosts", {}, {}), QStringList());

        QCOMPARE(ChooserDialog::existing({a, sub + "/z.txt", sub}), QStringList({a, sub}));
        QCOMPARE(ChooserDialog::folders({a, sub + "/z.txt", sub}), QStringList({sub}));
        QVERIFY(QFile::link(dir.filePath("gone"), dir.filePath("link")));
        QCOMPARE(ChooserDialog::existing({dir.filePath("link")}), QStringList({dir.filePath("link")}));
    }

    void chooserFiltersByNameAndType()
    {
        // A search's limit counts only what fits, so the files a filter
        // leaves out can't use it up before the ones it lists.
        {
            QTemporaryDir tree;
            QDir(tree.path()).mkdir("deep");
            for (const char *name : {"x1.txt", "x2.txt", "deep/x3.png"})
                write(tree.filePath(name), "x");
            const auto found = FolderModel::search(tree.path(), "x", false, "name", {}, 1, QLocale(), {"*.png"});
            QCOMPARE(found.size(), 1);
            QCOMPARE(found.first().name, QString("deep/x3.png"));
        }

        const auto entry = [](const QString &name, bool isDir = false) {
            FolderModel::Entry e;
            e.name = name;
            e.path = "/x/" + name;
            e.isDir = isDir;
            e.mime = isDir ? "inode/directory" : QMimeDatabase().mimeTypeForFile(name, QMimeDatabase::MatchExtension).name();
            return e;
        };
        const auto fits = [&](const QStringList &filter, const QString &name) { return FolderModel::fits(filter, entry(name)); };
        QVERIFY(fits({}, "anything"));
        QVERIFY(FolderModel::fits({"*.png"}, entry("photos", true)));
        // Globs ignore case, and match the name, not a search result's path.
        QVERIFY(fits({"*.png"}, "Cat.PNG"));
        QVERIFY(fits({"*.jp*g", "*.png"}, "cat.jpeg"));
        QVERIFY(!fits({"*.png"}, "cat.png.txt"));
        FolderModel::Entry found = entry("cat.png");
        found.name = "sub/cat.png";
        QVERIFY(FolderModel::fits({"cat*"}, found));
        // Types, by name, by group, and by what they inherit.
        QVERIFY(fits({"image/png"}, "cat.png"));
        QVERIFY(!fits({"image/png"}, "cat.jpg"));
        QVERIFY(fits({"image/*"}, "cat.jpg"));
        QVERIFY(!fits({"image/*"}, "notes.txt"));
        QVERIFY(fits({"text/plain"}, "main.c"));
        QVERIFY(fits({"text/*"}, "data.json"));
        QVERIFY(!fits({"text/plain"}, "cat.png"));
        QVERIFY(fits({"*/*"}, "cat.png"));
        // Only folders fit a folder's type.
        QVERIFY(!fits({"inode/directory"}, "notes.txt"));

        // A folder lists what fits, folders always, and lists again when the
        // filter changes.
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("sub");
        for (const char *name : {"a.png", "b.PNG", "c.txt", "d.jpg"})
            write(dir.filePath(name), "x");
        FolderModel model;
        const auto listed = [&] {
            QStringList names;
            for (int row = 0; row < model.rowCount(); ++row)
                names << model.get(row).value("name").toString();
            return names;
        };
        model.setFilter({"*.png"});
        model.setPath(dir.path());
        QTRY_COMPARE(listed(), QStringList({"a.png", "b.PNG", "sub"}));
        model.setFilter({"image/jpeg", "text/plain"});
        QTRY_COMPARE(listed(), QStringList({"c.txt", "d.jpg", "sub"}));
        model.setFilter({});
        QTRY_COMPARE(listed().size(), 5);
    }

    void chooserAnswersExactlyOnce()
    {
        QTemporaryDir dir;
        const QList<ChooserFilter> filters{{"Images", {{0, "*.png"}}}, {"All", {{0, "*"}}}};
        ChooserRequest request;
        request.filters = filters;
        request.filter = 0;
        QList<std::pair<uint, QVariantMap>> replies;
        const auto record = [&](uint response, const QVariantMap &results) { replies.append({response, results}); };

        // Answered, it says so once; nothing after (cancelling, closing, the
        // window going) answers again.
        auto dialog = std::make_unique<ChooserDialog>(request, ":1.7", record);
        QSignalSpy done(dialog.get(), &ChooserDialog::done);
        dialog->accept({});
        QCOMPARE(replies.size(), 0);
        dialog->setFilter(1);
        dialog->setFilter(5);
        QCOMPARE(dialog->filter(), 1);
        dialog->accept({dir.filePath("a b#.png"), "/tmp/é"});
        dialog->accept({"/tmp/again"});
        dialog->cancel();
        QVERIFY(dialog->closeFor(":1.7"));
        dialog.reset();
        QCOMPARE(replies.size(), 1);
        QCOMPARE(replies.at(0).first, 0u);
        QCOMPARE(replies.at(0).second.value("uris").toStringList(),
                 QStringList({QUrl::fromLocalFile(dir.filePath("a b#.png")).toString(QUrl::FullyEncoded), "file:///tmp/%C3%A9"}));
        QVERIFY(replies.at(0).second.value("uris").toStringList().at(0).endsWith("/a%20b%23.png"));
        QCOMPARE(replies.at(0).second.value("current_filter").value<ChooserFilter>(), filters.at(1));
        QVERIFY(done.size() >= 1);

        // A window closed without an answer cancels, once.
        replies.clear();
        dialog = std::make_unique<ChooserDialog>(ChooserRequest{}, ":1.7", record);
        dialog.reset();
        QCOMPARE(replies.size(), 1);
        QCOMPARE(replies.at(0).first, 1u);
        QVERIFY(!replies.at(0).second.contains("current_filter"));

        // Request.Close: only from the app's own caller, and then cancelled.
        replies.clear();
        dialog = std::make_unique<ChooserDialog>(ChooserRequest{}, ":1.7", record);
        QSignalSpy closed(dialog.get(), &ChooserDialog::done);
        QVERIFY(!dialog->closeFor(":1.8"));
        QCOMPARE(replies.size(), 0);
        QCOMPARE(closed.size(), 0);
        QVERIFY(dialog->closeFor(":1.7"));
        QCOMPARE(closed.size(), 1);
        dialog.reset();
        QCOMPARE(replies.size(), 1);
        QCOMPARE(replies.at(0).first, 1u);
    }

    void chooserWindowAnswersFromTheKeyboard()
    {
        // The whole window, as `folio chooser` opens it for each call.
        QTemporaryDir home, plugins;
        QDir(home.path()).mkdir("sub");
        for (const char *name : {"a.txt", "b.png", "c.png"})
            write(home.filePath(name), "x");
        Theme theme(home.filePath("theme"));
        Places places(home.path());
        Plugins plugged("en", {plugins.path()}, home.filePath("folio.conf"));
        Thumbnails thumbnails(plugins.filePath("cache"), {home.filePath("none")});
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        write(home.filePath("language"), "en\n");
        Translator translator(home.filePath("language"));
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugged);
        // A dialog can reply as the window is destroyed after a failed check.
        QList<std::pair<uint, QStringList>> replies;
        Windows windows(&engine, &plugged);

        const auto open = [&](const ChooserRequest &request) -> QQuickWindow * {
            auto *dialog = new ChooserDialog(request, ":1.1", [&](uint response, const QVariantMap &results) {
                replies.append({response, results.value("uris").toStringList()});
            });
            Backend *backend = windows.open(request.folder, {}, dialog);
            if (!backend)
                return nullptr;
            dialog->setParent(backend);
            QQuickWindow *window = nullptr;
            for (QWindow *each : QGuiApplication::topLevelWindows())
                if (each->isVisible() && each->title() == request.title)
                    window = qobject_cast<QQuickWindow *>(each);
            if (window) {
                window->requestActivate();
                if (!QTest::qWaitForWindowFocused(window) || !QTest::qWaitFor([&] { return window->property("settled").toBool(); }))
                    return nullptr;
            }
            return window;
        };
        const auto uri = [&](const QString &name) { return QUrl::fromLocalFile(home.filePath(name)).toString(); };
        // The window's own pane, as its QML sees it.
        const auto paneOf = [](QQuickWindow *window) { return qmlContext(window)->contextProperty("backend").value<Backend *>(); };
        // What the pane lists, by name.
        const auto listed = [](QQuickWindow *window) {
            QStringList names;
            QObject *pane = window->property("activePane").value<QObject *>();
            auto *model = pane->property("paneBackend").value<QObject *>()->property("folder").value<FolderModel *>();
            for (int row = 0; row < model->rowCount(); ++row)
                names << model->get(row).value("name").toString();
            return names;
        };

        // Opening: the app's filter lists what fits, and Return on a file
        // answers with it and closes the window.
        ChooserRequest request;
        request.title = "Open a picture";
        request.folder = home.path();
        request.filters = {{"Pictures", {{1, "image/*"}}}};
        request.filter = 0;
        QQuickWindow *window = open(request);
        QVERIFY(window);
        QTRY_COMPARE(listed(window), QStringList({"b.png", "c.png", "sub"}));
        // The columns show a file's details as a column after it, and the
        // details offer no way to open the file in its app instead.
        const auto column = [&]() -> QQuickItem * {
            QQuickItem *found = nullptr;
            const std::function<void(QQuickItem *)> find = [&](QQuickItem *item) {
                if (!found && item->property("folderPane").isValid() && item->property("takesKeyboard").isValid())
                    found = item;
                for (QQuickItem *child : item->childItems())
                    find(child);
            };
            find(window->contentItem());
            return found;
        };
        // On a file (row 0, b.png), the details column shows without an Open button.
        QTRY_VERIFY(column() && column()->isVisible());
        {
            QQuickItem *open = nullptr;
            const std::function<void(QQuickItem *)> find = [&](QQuickItem *item) {
                // The details' own button: in them, no other says these.
                const QString text = item->property("text").toString();
                if (!open && (text == "Open" || text.startsWith("Open with ")))
                    open = item;
                for (QQuickItem *child : item->childItems())
                    find(child);
            };
            QTRY_VERIFY((find(column()), open));
            QVERIFY(!open->isVisible());
        }
        // Stepping down onto the folder (sub) replaces the details with its contents.
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Down);
        QTRY_VERIFY(!column());
        // Step back up to b.png and press Return to choose it.
        QTest::keyClick(window, Qt::Key_Up);
        QTest::keyClick(window, Qt::Key_Up);
        QTRY_VERIFY(column() && column()->isVisible());
        QPointer<QQuickWindow> closing(window);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(replies, (QList<std::pair<uint, QStringList>>{{0, {uri("b.png")}}}));
        QTRY_VERIFY(!closing);

        // Ctrl+F opens the app's filters, and the keyboard picks one.
        replies.clear();
        request.title = "Filter from the keys";
        request.filters = {{"Pictures", {{1, "image/*"}}}, {"Text", {{0, "*.txt"}}}};
        request.filter = 0;
        window = open(request);
        QVERIFY(window);
        QTRY_COMPARE(listed(window), QStringList({"b.png", "c.png", "sub"}));
        QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        // Return went to the menu, not to the bar's answer.
        QVERIFY(replies.isEmpty());
        QTRY_COMPARE(listed(window), QStringList({"a.txt", "sub"}));
        // From a path being typed too: the menu, not the files, takes the
        // arrows and Return.
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(window->activeFocusItem() && window->activeFocusItem()->property("placeholderText").toString().startsWith("A folder"));
        QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(replies.isEmpty());
        QTRY_COMPARE(listed(window), QStringList({"b.png", "c.png", "sub"}));
        // And from a path typed in the right pane of a split, whose bar
        // leaves the filters to the left one's.
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier | Qt::AltModifier);
        QTRY_VERIFY(window->property("split").toBool());
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(window->activeFocusItem() && window->activeFocusItem()->property("placeholderText").toString().startsWith("A folder"));
        QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(replies.isEmpty());
        QTRY_COMPARE(listed(window), QStringList({"a.txt", "sub"}));
        window->close();
        QTRY_COMPARE(replies, (QList<std::pair<uint, QStringList>>{{1, {}}}));

        // Escape cancels.
        replies.clear();
        request.title = "Open anything";
        request.filters.clear();
        request.filter = -1;
        window = open(request);
        QVERIFY(window);
        QTest::keyClick(window, Qt::Key_Escape);
        QCOMPARE(replies, (QList<std::pair<uint, QStringList>>{{1, {}}}));

        // Choosing a folder lists folders, and answers with the one shown,
        // not the folder the cursor lands on when it arrives.
        replies.clear();
        request.title = "Pick a folder";
        request.directory = true;
        QDir(home.path()).mkpath("pick/inner");
        request.folder = home.filePath("pick");
        window = open(request);
        QVERIFY(window);
        QTRY_COMPARE(listed(window), QStringList({"inner"}));
        // It arrives with no cursor, so no subfolder looks chosen; the
        // arrows still put one on the first.
        const auto cursor = [](QQuickWindow *window) {
            QObject *pane = window->property("activePane").value<QObject *>();
            return pane->property("current").toMap().value("path").toString();
        };
        QCOMPARE(cursor(window), QString());
        QTest::keyClick(window, Qt::Key_Down);
        QTRY_COMPARE(cursor(window), home.filePath("pick/inner"));
        // An item picked to be shown is still shown, though it has the
        // name of the folder just left.
        QDir(home.path()).mkpath("pick/inner/pick");
        paneOf(window)->showItem(home.filePath("pick/inner/pick"));
        QTRY_COMPARE(paneOf(window)->path(), home.filePath("pick/inner"));
        QTRY_COMPARE(cursor(window), home.filePath("pick/inner/pick"));
        paneOf(window)->goUp();
        QTRY_COMPARE(paneOf(window)->path(), home.filePath("pick"));
        QTRY_COMPARE(listed(window), QStringList({"inner"}));
        QCOMPARE(cursor(window), QString());
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(replies, (QList<std::pair<uint, QStringList>>{{0, {uri("pick")}}}));

        // Highlighting a subfolder explicitly returns that subfolder instead
        // of the parent being browsed (#238).
        replies.clear();
        QDir(home.path()).mkpath("pick/sibling");
        window = open(request);
        QVERIFY(window);
        QTRY_COMPARE(listed(window), QStringList({"inner", "sibling"}));
        QCOMPARE(cursor(window), QString());
        QTest::keyClick(window, Qt::Key_Down);
        QTRY_COMPARE(cursor(window), home.filePath("pick/inner"));
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(replies, (QList<std::pair<uint, QStringList>>{{0, {uri("pick/inner")}}}));

        // If the selected subfolder disappears on reload, do not silently
        // substitute a sibling folder.
        replies.clear();
        QDir(home.path()).mkpath("pick/vanish");
        window = open(request);
        QVERIFY(window);
        QTRY_COMPARE(listed(window), QStringList({"inner", "sibling", "vanish"}));
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Down);
        QTRY_COMPARE(cursor(window), home.filePath("pick/vanish"));
        QVERIFY(QDir(home.filePath("pick/vanish")).removeRecursively());
        paneOf(window)->folder()->reload();
        QTRY_COMPARE(listed(window), QStringList({"inner", "sibling"}));
        QCOMPARE(cursor(window), QString());
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(replies, (QList<std::pair<uint, QStringList>>{{0, {uri("pick")}}}));
        QVERIFY(QDir(home.filePath("pick/sibling")).removeRecursively());

        // Saving starts in the name; a name that's taken asks first, and
        // Escape there only stops the asking.
        replies.clear();
        request = {};
        request.mode = ChooserRequest::Save;
        request.title = "Save the notes";
        request.folder = home.path();
        request.name = "a.txt";
        window = open(request);
        QVERIFY(window);
        QTRY_VERIFY(window->activeFocusItem() && window->activeFocusItem()->property("text").toString() == "a.txt");
        // Saving answers with the folder shown too: no cursor on arriving
        // in one, nor on coming back up out of a subfolder.
        QCOMPARE(cursor(window), QString());
        paneOf(window)->navigate(home.filePath("pick"));
        QTRY_COMPARE(listed(window), QStringList({"inner"}));
        QCOMPARE(cursor(window), QString());
        // A search in the same folder puts the cursor on the first match.
        paneOf(window)->folder()->setQuery("inner");
        QTRY_COMPARE(cursor(window), home.filePath("pick/inner"));
        paneOf(window)->goUp();
        QTRY_COMPARE(paneOf(window)->path(), home.path());
        QTRY_VERIFY(listed(window).contains("pick"));
        QCOMPARE(cursor(window), QString());
        // Nor on going back to a folder that isn't the one just left's.
        paneOf(window)->navigate(home.filePath("pick/inner"));
        QTRY_COMPARE(listed(window), QStringList({"pick"}));
        paneOf(window)->back();
        QTRY_COMPARE(paneOf(window)->path(), home.path());
        QTRY_VERIFY(listed(window).contains("pick"));
        QCOMPARE(cursor(window), QString());
        // Nor on going back before the folder left had even loaded.
        QDir(home.path()).mkpath("pick/unseen");
        paneOf(window)->navigate(home.filePath("pick/unseen"));
        paneOf(window)->back();
        QTRY_VERIFY(paneOf(window)->folder()->path() == home.path() && !paneOf(window)->folder()->loading());
        // Negative invariant: late unseen-folder load must not restore a cursor.
        QTest::qWait(100);
        QCOMPARE(cursor(window), QString());
        QTest::keyClick(window, Qt::Key_Return);
        QTest::keyClick(window, Qt::Key_Escape);
        QVERIFY(replies.isEmpty());
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_COMPARE(window->activeFocusItem()->property("text").toString(), QString("Replace"));
        // Tab goes round the prompt's buttons, not the window behind it.
        QTest::keyClick(window, Qt::Key_Tab);
        QTRY_COMPARE(window->activeFocusItem()->property("text").toString(), QString("Cancel"));
        QTest::keyClick(window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_COMPARE(window->activeFocusItem()->property("text").toString(), QString("Replace"));
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(replies, (QList<std::pair<uint, QStringList>>{{0, {uri("a.txt")}}}));

        // Saving files whose name a folder here has: no file can replace a
        // folder, so it neither answers nor offers to.
        replies.clear();
        ChooserRequest files;
        files.mode = ChooserRequest::SaveFiles;
        files.title = "Save the files";
        files.folder = home.path();
        files.files = {"new.txt", "sub"};
        window = open(files);
        QVERIFY(window);
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(paneOf(window)->message().contains("sub"));
        QVERIFY(paneOf(window)->notice().isEmpty());
        QVERIFY(replies.isEmpty());
        QVERIFY(window->activeFocusItem()->property("text").toString() != "Replace");
        window->close();
        QTRY_COMPARE(replies, (QList<std::pair<uint, QStringList>>{{1, {}}}));

        // With nothing in the way, the files go into the folder shown.
        replies.clear();
        files.title = "Save more files";
        files.files = {"new.txt", "other.txt"};
        window = open(files);
        QVERIFY(window);
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(replies, (QList<std::pair<uint, QStringList>>{{0, {uri("new.txt"), uri("other.txt")}}}));

        // A folder's name typed to save under goes into that folder, spaces
        // and all, as a file's name is kept.
        replies.clear();
        QDir(home.path()).mkdir(" sp ");
        QDir(home.path()).mkdir("sp");
        ChooserRequest into;
        into.mode = ChooserRequest::Save;
        into.title = "Save into a folder";
        into.folder = home.path();
        window = open(into);
        QVERIFY(window);
        QTRY_VERIFY(window->activeFocusItem() && window->activeFocusItem()->property("placeholderText").toString() == "Name");
        for (const char key : QByteArray(" sp "))
            QTest::keyClick(window, key);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(paneOf(window)->path(), home.filePath(" sp "));
        QVERIFY(replies.isEmpty());
        window->close();
        QTRY_COMPARE(replies, (QList<std::pair<uint, QStringList>>{{1, {}}}));

        // Tab goes round to the bar as to the window's other parts: out of
        // the name and back into it when saving, and to the answer when
        // opening.
        replies.clear();
        into.title = "Tab to the name";
        window = open(into);
        QVERIFY(window);
        const auto focusedName = [&] {
            return window->activeFocusItem() && window->activeFocusItem()->property("placeholderText").toString() == "Name";
        };
        QTRY_VERIFY(focusedName());
        QTest::keyClick(window, Qt::Key_Tab);
        QTRY_VERIFY(!focusedName());
        QTest::keyClick(window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY(focusedName());
        window->close();
        QTRY_COMPARE(replies, (QList<std::pair<uint, QStringList>>{{1, {}}}));

        replies.clear();
        QDir(home.path()).mkdir("ren");
        write(home.filePath("ren/x.txt"), "x");
        request = {};
        request.title = "Tab to the answer";
        request.folder = home.filePath("ren");
        window = open(request);
        QVERIFY(window);
        QTRY_COMPARE(listed(window), QStringList({"x.txt"}));
        QTest::keyClick(window, Qt::Key_Tab);
        QTRY_COMPARE(window->activeFocusItem()->property("text").toString(), QString("Open"));
        QTest::keyClick(window, Qt::Key_Tab);
        QTRY_VERIFY(window->activeFocusItem()->property("text").toString() != "Open");

        // A pane's own dialog keeps the answer waiting: Ctrl+Return in a
        // rename doesn't answer the app from under it. (Tab goes on from
        // the sidebar to the files.)
        QTest::keyClick(window, Qt::Key_Tab);
        QTest::keyClick(window, Qt::Key_F2);
        QTRY_COMPARE(window->activeFocusItem()->property("text").toString(), QString("x.txt"));
        QPointer<QQuickWindow> safeWin(window);
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!safeWin
                    || !safeWin->property("activePane").value<QObject *>()->property("asking").toBool());
        QVERIFY(safeWin);
        QVERIFY(replies.isEmpty());
        window->close();
        QTRY_COMPARE(replies, (QList<std::pair<uint, QStringList>>{{1, {}}}));

        // Closed without an answer, it cancels; the window going takes the
        // dialog with it, and nothing answers twice.
        replies.clear();
        request.title = "Save elsewhere";
        window = open(request);
        QVERIFY(window);
        closing = window;
        window->close();
        QTRY_VERIFY(!closing);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCOMPARE(replies, (QList<std::pair<uint, QStringList>>{{1, {}}}));
    }

    void foreignParentParsesWaylandAndX11Handles()
    {
        const auto wl = ForeignParent::parse("wayland:abc-123_handle");
        QCOMPARE(wl.kind, ForeignParent::ParsedHandle::Kind::Wayland);
        QCOMPARE(wl.wayland, QString("abc-123_handle"));

        const auto x11 = ForeignParent::parse("x11:2a00001");
        QCOMPARE(x11.kind, ForeignParent::ParsedHandle::Kind::X11);
        QCOMPARE(x11.x11, WId(0x2a00001));

        QCOMPARE(ForeignParent::parse("").kind, ForeignParent::ParsedHandle::Kind::None);
        QCOMPARE(ForeignParent::parse("wayland:").kind, ForeignParent::ParsedHandle::Kind::None);
        QCOMPARE(ForeignParent::parse("x11:nothex").kind, ForeignParent::ParsedHandle::Kind::None);
        QCOMPARE(ForeignParent::parse("other:123").kind, ForeignParent::ParsedHandle::Kind::None);
    }

    void chooserKeepsBothColumnsVisibleAtLargeTextScale_data()
    {
        QTest::addColumn<int>("textPixels");
        QTest::addColumn<bool>("choose");
        QTest::newRow("chooser-1.5x") << 18 << true;
        QTest::newRow("chooser-1.0x") << 12 << true;
        QTest::newRow("window-1.5x") << 18 << false;
    }

    void chooserKeepsBothColumnsVisibleAtLargeTextScale()
    {
        QFETCH(int, textPixels);
        QFETCH(bool, choose);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath("Parent/Current/Selected folder"));
        write(dir.filePath("Parent/Current/Selected folder/Inside.txt"), "hello");
        write(dir.filePath("Parent/Current/Notes.txt"), "notes");

        const QString configHome = QString::fromLocal8Bit(qgetenv("XDG_CONFIG_HOME"));
        QVERIFY(QDir(configHome).mkpath("omarchy"));
        write(configHome + "/omarchy/shell.toml", "[font]\nbase-size = " + QByteArray::number(textPixels) + '\n');

        Translator translator(dir.filePath("language"));
        Theme theme(dir.filePath("theme"));
        theme.followSystemFont();
        QCOMPARE(theme.textScale(), textPixels / 12.0);
        Places places(dir.path());
        Plugins plugins("en", {}, dir.filePath("folio.conf"));
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        Windows windows(&engine, &plugins);
        ChooserRequest request;
        request.title = "Open a file";
        request.folder = dir.filePath("Parent/Current");
        ChooserDialog dialog(request, ":1.1", [](uint, const QVariantMap &) {});
        Backend *backend = windows.open(request.folder, {}, choose ? &dialog : nullptr);
        QVERIFY(backend);
        auto *window = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
        QVERIFY(window);
        const auto close = qScopeGuard([&] { closeAndFlush(window); });
        if (!choose)
            window->resize(875, 600);
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(window));
        QTRY_VERIFY(window->property("settled").toBool());
        QCOMPARE(window->width(), 875);
        QTRY_COMPARE(backend->folder()->count(), 2);

        auto *pane = window->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        QQuickItem *here = nullptr;
        for (QQuickItem *item : pane->findChildren<QQuickItem *>()) {
            if (item->inherits("QQuickListView") && item->property("model").value<QObject *>() == backend->folder()) {
                here = item;
                break;
            }
        }
        QVERIFY(here);
        QQuickItem *viewport = here->parentItem();
        while (viewport && !viewport->property("contentX").isValid())
            viewport = viewport->parentItem();
        QVERIFY(viewport);

        const QString selectedPath = dir.filePath("Parent/Current/Selected folder");
        const int folderRow = backend->folder()->indexOfPath(selectedPath);
        QVERIFY(folderRow >= 0);
        for (int tries = 0; tries <= folderRow && here->property("currentIndex").toInt() < folderRow; ++tries)
            QTest::keyClick(window, Qt::Key_Down);
        QTRY_COMPARE(here->property("currentIndex").toInt(), folderRow);
        QTRY_VERIFY(here->mapToItem(viewport, QPointF()).x() >= -1);

        QQuickItem *inside = nullptr;
        for (QQuickItem *item : pane->findChildren<QQuickItem *>()) {
            if (item->inherits("QQuickListView")) {
                const auto *model = qobject_cast<FolderModel *>(item->property("model").value<QObject *>());
                if (model && model->path() == selectedPath && item->isVisible()) {
                    inside = item;
                    break;
                }
            }
        }
        QVERIFY(inside);
        QTRY_VERIFY(qobject_cast<FolderModel *>(inside->property("model").value<QObject *>())->count() == 1);
        if (choose) {
            QTRY_VERIFY(inside->mapToItem(viewport, QPointF(inside->width(), 0)).x() <= viewport->width() + 1);
            if (textPixels == 18) {
                QCOMPARE(here->width(), std::floor((viewport->width() - 1) / 2.0));
                // Too narrow for two readable columns (e.g. a narrow split chooser):
                // keep the preferred scrollable width instead of crushing rows.
                window->resize(720, 600);
                QTRY_COMPARE(here->width(), 390.0);
                window->resize(875, 600);
                QTRY_COMPARE(here->width(), std::floor((viewport->width() - 1) / 2.0));
            } else {
                QCOMPARE(here->width(), 260.0);
            }
        } else {
            QCOMPARE(here->width(), 390.0);
            QCOMPARE(inside->width(), here->width());
            QTRY_VERIFY(inside->mapToItem(viewport, QPointF(inside->width(), 0)).x() > viewport->width());
        }
        QTest::keyClick(window, Qt::Key_Right);
        QTRY_COMPARE(backend->path(), selectedPath);
    }

    void columnsScaleDetailsMinimumWidthWithTextScale()
    {
        QTemporaryDir home, config;
        QVERIFY(home.isValid() && config.isValid());
        QVERIFY(QDir(home.path()).mkpath("Pictures"));
        const QString imgPath = home.filePath("Pictures/landscape-gradient.png");
        QImage img(320, 240, QImage::Format_RGB32);
        img.fill(Qt::darkCyan);
        QVERIFY(img.save(imgPath, "PNG"));

        const auto configEnv = envGuard("XDG_CONFIG_HOME", config.path());
        QVERIFY(QDir(config.path()).mkpath("omarchy"));
        write(config.filePath("omarchy/shell.toml"), "[font]\nbase-size = 16\n");

        Theme theme(config.filePath("theme"));
        theme.followSystemFont();
        QTRY_VERIFY(qFuzzyCompare(theme.textScale(), 16.0 / 12.0));

        Backend backend(home.path());
        backend.navigate(home.filePath("Pictures"));
        QTRY_COMPARE(backend.folder()->rowCount(), 1);
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("places", QVariantMap{{"devices", QVariantList()}, {"home", home.path()}});
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));

        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                id: win
                width: 700; height: 600; visible: true
                property alias cursor: columns.currentIndex
                QtObject {
                    id: mockPane
                    readonly property var current: columns.selected
                    readonly property bool inTrash: false
                    readonly property int currentIndex: columns.currentIndex
                    readonly property var paneBackend: backend
                    readonly property var paneFileOps: QtObject {
                        signal modesChanged(var paths)
                        function appsFor() { return [{ name: "Media Viewer", id: "mv", isDefault: true }, { name: "Other", id: "o", isDefault: false }] }
                        function defaultAppName() { return "Media Viewer" }
                    }
                }
                FolderColumns {
                    id: columns
                    objectName: "columns"
                    anchors.fill: parent
                    detailsPane: mockPane
                }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ColumnsScaledTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *columns = window->findChild<QQuickItem *>("columns");
        QVERIFY(columns);

        const int expectedCol = qRound(260 * theme.textScale());
        const int expectedStep = expectedCol + 1;
        const int expectedMinDetails = qRound(300 * theme.textScale());
        QCOMPARE(columns->property("columnWidth").toInt(), expectedCol);
        QCOMPARE(columns->property("minDetailsWidth").toInt(), expectedMinDetails);

        const auto detailsItem = [&]() -> QQuickItem * {
            return columns->property("details").value<QQuickItem *>();
        };

        // At 700 px (< columnStep + minDetailsWidth = 748 at 16 px text size),
        // details stay hidden so the active column isn't crowded out.
        root->setProperty("cursor", 0);
        QCoreApplication::processEvents();
        QVERIFY(!detailsItem());

        // At exact threshold (columnStep + minDetailsWidth) and a realistic pane
        // height (600 px window minus surrounding chrome), details appear at
        // the scaled minimum width and its controls fit without truncation or clipping.
        window->resize(expectedStep + expectedMinDetails, 540);
        QTRY_VERIFY(detailsItem() && detailsItem()->isVisible());
        QTRY_COMPARE(detailsItem()->width(), qreal(expectedMinDetails));

        QQuickItem *nameLabel = nullptr;
        QQuickItem *opensWithLabel = nullptr;
        QQuickItem *openBtnLabel = nullptr;
        QQuickItem *openBtn = nullptr;
        for (QQuickItem *child : detailsItem()->findChildren<QQuickItem *>()) {
            const QString text = child->property("text").toString();
            if (child->inherits("QQuickAbstractButton") && text == "Open with Media Viewer")
                openBtn = child;
            if (child->inherits("QQuickText")) {
                if (text == "landscape-gradient.png")
                    nameLabel = child;
                else if (text == "Media Viewer")
                    opensWithLabel = child;
                else if (text == "Open with Media Viewer")
                    openBtnLabel = child;
            }
        }
        QVERIFY(nameLabel && opensWithLabel && openBtnLabel && openBtn);
        // Verify Opens with button computes a non-truncating implicitWidth for
        // Media Viewer, and at a pane width with room for the host/CI font
        // metrics none of the filename, Opens with, or Open button truncate.
        QQuickItem *opensWithBtn = nullptr;
        for (QQuickItem *child : detailsItem()->findChildren<QQuickItem *>()) {
            if (child->inherits("QQuickAbstractButton") && child->property("text").toString() == "Media Viewer") {
                opensWithBtn = child;
                break;
            }
        }
        QVERIFY(opensWithBtn);
        QVERIFY2(opensWithBtn->implicitWidth() >= opensWithLabel->implicitWidth() + 24,
                 qPrintable(QString("opensWith implicitWidth %1 too small for label %2")
                                .arg(opensWithBtn->implicitWidth()).arg(opensWithLabel->implicitWidth())));
        QTRY_VERIFY2(!nameLabel->property("truncated").toBool(),
                     qPrintable(QString("name w=%1 imp=%2").arg(nameLabel->width()).arg(nameLabel->implicitWidth())));
        const QPointF bottomRight = openBtn->mapToItem(detailsItem(), QPointF(openBtn->width(), openBtn->height()));
        QVERIFY2(bottomRight.y() <= detailsItem()->height(),
                 qPrintable(QString("openButton bottom %1 exceeds pane height %2")
                                .arg(bottomRight.y()).arg(detailsItem()->height())));
        // Container fallback fonts (e.g. bare archlinux CI) can have much wider
        // glyphs than Omarchy's monospace font; widen details to accommodate
        // the installed font's label widths before asserting zero elision.
        const int neededDetails = qMax(expectedMinDetails,
                                       qMax(qCeil(opensWithBtn->implicitWidth() * 2.5),
                                            qCeil(openBtnLabel->implicitWidth()) + 120));
        const int wideEnough = expectedStep + neededDetails;
        if (window->width() < wideEnough)
            window->resize(wideEnough, 540);
        QTRY_VERIFY2(!opensWithLabel->property("truncated").toBool(),
                     qPrintable(QString("opensWith w=%1 imp=%2 detailsW=%3")
                                    .arg(opensWithLabel->width()).arg(opensWithLabel->implicitWidth())
                                    .arg(detailsItem()->width())));
        QTRY_VERIFY2(!openBtnLabel->property("truncated").toBool(),
                     qPrintable(QString("openBtn w=%1 imp=%2 detailsW=%3")
                                    .arg(openBtnLabel->width()).arg(openBtnLabel->implicitWidth())
                                    .arg(detailsItem()->width())));
    }

    void cliHelpAndFlags()
    {
        const QString folio = QCoreApplication::applicationDirPath() + "/folio";
        QVERIFY2(QFileInfo::exists(folio), qPrintable("missing binary: " + folio));

        auto run = [&](const QStringList &args, bool headless = false) {
            QProcess proc;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            if (headless) {
                env.remove("DISPLAY");
                env.remove("WAYLAND_DISPLAY");
                env.remove("QT_QPA_PLATFORM");
            } else {
                env.insert("QT_QPA_PLATFORM", "offscreen");
            }
            env.insert("QT_QPA_PLATFORMTHEME", "generic");
            proc.setProcessEnvironment(env);
            proc.start(folio, args);
            struct Result { bool finished; int code; QByteArray out; QByteArray err; };
            if (!proc.waitForFinished(5000)) {
                proc.kill();
                proc.waitForFinished(2000);
                return Result{false, -1, proc.readAllStandardOutput(), proc.readAllStandardError()};
            }
            return Result{proc.exitStatus() == QProcess::NormalExit, proc.exitCode(),
                          proc.readAllStandardOutput(), proc.readAllStandardError()};
        };

        // `--help` and `-h` print usage to stdout and exit 0, even without a display server.
        for (const QString &flag : {QString("--help"), QString("-h")}) {
            const auto r = run({flag}, true);
            QVERIFY2(r.finished, qPrintable(flag + " hung or crashed"));
            QCOMPARE(r.code, 0);
            QVERIFY2(r.out.contains("usage: folio"), r.out.constData());
            QVERIFY2(r.out.contains("--help"), r.out.constData());
            QVERIFY2(r.err.isEmpty(), r.err.constData());
        }

        // Qt's own flags (like `-platform offscreen`) are stripped by QGuiApplication
        // before Folio checks options, without needing `--help` to bypass Qt startup.
        {
            const auto r = run({"-platform", "offscreen", "--unknown-flag"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY(r.out.isEmpty());
            QVERIFY2(r.err.contains("unknown option: --unknown-flag"), r.err.constData());
            QVERIFY2(!r.err.contains("-platform"), r.err.constData());
        }
        {
            const auto r = run({"-platform", "offscreen", "-style", "fusion", "-reverse",
                                "-qmljsdebugger=port:0", "preview", "--", "/nonexistent/file"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY(r.out.isEmpty());
            QVERIFY2(r.err.contains("no such file: /nonexistent/file"), r.err.constData());
            QVERIFY2(r.err.contains("usage: folio preview"), r.err.constData());
            QVERIFY2(!r.err.contains("unknown option"), r.err.constData());
        }
        // Headless `--help` still recognizes subcommands after leading Qt flags.
        {
            const auto r = run({"-platform", "offscreen", "preview", "--help"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 0);
            QVERIFY2(r.out.contains("usage: folio preview"), r.out.constData());
            QVERIFY2(r.err.isEmpty(), r.err.constData());
        }
        {
            const auto r = run({"--platform", "offscreen", "-style", "fusion",
                                "-qmljsdebugger=port:0", "preview", "--help"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 0);
            QVERIFY2(r.out.contains("usage: folio preview"), r.out.constData());
            QVERIFY2(r.err.isEmpty(), r.err.constData());
        }
        {
            const auto r = run({"-platform", "offscreen", "chooser", "--help"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 0);
            QVERIFY2(r.out.contains("usage: folio"), r.out.constData());
            QVERIFY2(r.err.isEmpty(), r.err.constData());
        }
        // Leading Qt flags before `chooser` still enter chooser mode instead of
        // opening a main window with "chooser" as a path, and explicit
        // `-platformtheme` cannot bypass `QT_QPA_PLATFORMTHEME=generic` even
        // after `--` or when nested inside a Pass-2 flag like `-style`.
        for (const QStringList &chooserArgs : {
                 QStringList{"-platform", "offscreen", "-platformtheme", "xdgdesktopportal", "chooser"},
                 QStringList{"-platform", "offscreen", "chooser", "--", "-platformtheme", "xdgdesktopportal"},
                 QStringList{"-platform", "offscreen", "-style", "-platformtheme", "xdgdesktopportal", "fusion", "chooser"},
             }) {
            QProcess proc;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.remove("DISPLAY");
            env.remove("WAYLAND_DISPLAY");
            env.remove("QT_QPA_PLATFORM");
            env.remove("QT_QPA_PLATFORMTHEME");
            env.insert("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent-folio-dbus");
            env.insert("QT_DEBUG_PLUGINS", "1");
            env.insert("QT_FORCE_STDERR_LOGGING", "1");
            proc.setProcessEnvironment(env);
            proc.start(folio, chooserArgs);
            QVERIFY2(proc.waitForFinished(5000), "chooser with leading Qt flags opened a window instead of exiting");
            QCOMPARE(proc.exitStatus(), QProcess::NormalExit);
            QCOMPARE(proc.exitCode(), 1);
            const QByteArray err = proc.readAllStandardError();
            QVERIFY2(err.contains("libqoffscreen.so\" loaded") || err.contains("loaded library"), err.constData());
            QVERIFY2(!err.contains("libqxdgdesktopportal.so\" loaded"), err.constData());
        }
        // Pass-1 Qt option operands named `-platformtheme` are preserved intact,
        // and `--` consumed as an operand of an unconditional Qt flag still reaches subcommands.
        {
            const auto r = run({"-platform", "offscreen", "-platformpluginpath", "-platformtheme", "chooser", "--unknown"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY2(r.err.contains("unknown option: --unknown"), r.err.constData());
        }
        {
            const auto r = run({"-platform", "offscreen", "-qwindowtitle", "--", "preview", "--help"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 0);
            QVERIFY2(r.out.contains("usage: folio preview"), r.out.constData());
            QVERIFY2(r.err.isEmpty(), r.err.constData());
        }
        {
            const auto r = run({"-platform", "offscreen", "chooser", "--unknown"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY2(r.err.contains("unknown option: --unknown"), r.err.constData());
        }
        // Non-universal Qt flags like `-geometry` and `--` separators are not
        // swallowed as option operands during headless help scanning.
        {
            const auto r = run({"-platform", "offscreen", "-geometry", "--", "--help"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY(r.out.isEmpty());
            QVERIFY2(r.err.contains("unknown option: -geometry"), r.err.constData());
        }
        {
            const auto r = run({"-platform", "offscreen", "preview", "--sort", "--", "--help"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY(r.out.isEmpty());
            QVERIFY2(r.err.contains("invalid sort mode: --"), r.err.constData());
        }

        // Unknown flags fail fast with exit code 1 and an error on stderr instead of opening a window.
        for (const QString &flag : {QString("--unknown-flag"), QString("-x")}) {
            const auto r = run({flag});
            QVERIFY2(r.finished, qPrintable(flag + " hung or opened a window"));
            QCOMPARE(r.code, 1);
            QVERIFY(r.out.isEmpty());
            QVERIFY2(r.err.contains("unknown option: " + flag.toUtf8()), r.err.constData());
            QVERIFY2(r.err.contains("usage: folio"), r.err.constData());
        }

        // Subcommand help, unknown option rejection, and `--` end-of-options handling.
        {
            const auto r = run({"preview", "--help"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 0);
            QVERIFY2(r.out.contains("usage: folio preview"), r.out.constData());
            QVERIFY2(r.err.isEmpty(), r.err.constData());
        }
        {
            const auto r = run({"preview", "--unknown"});
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY2(r.err.contains("unknown option: --unknown"), r.err.constData());
        }
        {
            const auto r = run({"preview", "--hidden", "--help"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 0);
            QVERIFY2(r.out.contains("usage: folio preview"), r.out.constData());
            QVERIFY2(r.err.isEmpty(), r.err.constData());
        }
        {
            const auto r = run({"preview", "--", "--help"});
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY2(r.err.contains("no such file: --help"), r.err.constData());
        }
        {
            const auto r = run({"preview", "--", "-nonexistent-file"});
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY2(!r.err.contains("unknown option"), r.err.constData());
            QVERIFY2(r.err.contains("usage: folio preview"), r.err.constData());
        }
        {
            const auto r = run({"chooser", "--help"}, true);
            QVERIFY(r.finished);
            QCOMPARE(r.code, 0);
            QVERIFY2(r.out.contains("usage: folio"), r.out.constData());
            QVERIFY2(r.err.isEmpty(), r.err.constData());
        }
        {
            const auto r = run({"chooser", "--unknown"});
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY2(r.err.contains("unknown option: --unknown"), r.err.constData());
        }
        // `preview --sort` rejects unknown sort modes instead of silently falling back.
        {
            const auto r = run({"preview", "--sort", "bogus", "/nonexistent/file"});
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY(r.out.isEmpty());
            QVERIFY2(r.err.contains("invalid sort mode: bogus"), r.err.constData());
            QVERIFY2(r.err.contains("usage: folio preview"), r.err.constData());
        }
        {
            const auto r = run({"preview", "--sort"});
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY2(r.err.contains("option requires an argument: --sort"), r.err.constData());
        }
        {
            const auto r = run({"preview", "--sort", "--help"});
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY2(r.err.contains("invalid sort mode: --help"), r.err.constData());
        }
        {
            const auto r = run({"preview", "--sort", "modified", "/nonexistent/file"});
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY2(!r.err.contains("invalid sort mode"), r.err.constData());
            QVERIFY2(r.err.contains("no such file: /nonexistent/file"), r.err.constData());
        }
        {
            const auto r = run({"preview", "--folders-first", "--sort", "modified", "/nonexistent/file"});
            QVERIFY(r.finished);
            QCOMPARE(r.code, 1);
            QVERIFY2(!r.err.contains("unknown option"), r.err.constData());
            QVERIFY2(r.err.contains("no such file: /nonexistent/file"), r.err.constData());
        }
    }

    void cliPreviewAcceptsBrokenSymlinksAndLoops()
    {
        const QString folio = QCoreApplication::applicationDirPath() + "/folio";
        QVERIFY2(QFileInfo::exists(folio), qPrintable("missing binary: " + folio));

        QTemporaryDir dir;
        const QString realTxt = dir.filePath("real.txt");
        const QString brokenTxt = dir.filePath("broken.txt");
        const QString loopA = dir.filePath("loop-a");
        const QString loopB = dir.filePath("loop-b");
        const QString missingPath = dir.filePath("really-missing");
        write(realTxt, "hello");
        QVERIFY(QFile::link("/nonexistent/missing.txt", brokenTxt));
        QVERIFY(QFile::link("loop-b", loopA));
        QVERIFY(QFile::link("loop-a", loopB));

        // Previewer::canPreview (used by `folio preview`) accepts regular files,
        // broken symlinks, and symlink loops, while rejecting empty/missing paths.
        QVERIFY(Previewer::canPreview(realTxt));
        QVERIFY(Previewer::canPreview(brokenTxt));
        QVERIFY(Previewer::canPreview(loopA));
        QVERIFY(!Previewer::canPreview({}));
        QVERIFY(!Previewer::canPreview(missingPath));

        // A genuinely missing path still exits 1 with "no such file".
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("QT_QPA_PLATFORM", "offscreen");
        env.insert("QT_QPA_PLATFORMTHEME", "generic");
        QProcess missing;
        missing.setProcessEnvironment(env);
        missing.start(folio, {"preview", "--", missingPath});
        QVERIFY(missing.waitForFinished(5000));
        QCOMPARE(missing.exitCode(), 1);
        const QByteArray err = missing.readAllStandardError();
        QVERIFY2(err.contains("no such file"), err.constData());
    }

    void modalAndChooserTypingGateWindowAndPaneShortcuts()
    {
        QTemporaryDir home, pluginsDir;
        QVERIFY(home.isValid());
        QVERIFY(QDir(home.path()).mkdir("sub"));
        write(home.filePath("a.txt"), "alpha");
        write(home.filePath("b.png"), "png");
        write(home.filePath("note.txt"), "note");
        write(home.filePath("sub/inside.txt"), "inside");

        Theme theme(home.filePath("theme"));
        Places places(home.path());
        Plugins plugins("en", {pluginsDir.path()}, home.filePath("folio.conf"));
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        write(home.filePath("language"), "en\n");
        Translator translator(home.filePath("language"));

        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);

        QStringList bindingWarnings;
        QObject::connect(&engine, &QQmlEngine::warnings, [&](const QList<QQmlError> &list) {
            for (const QQmlError &w : list) {
                const QString msg = w.toString();
                if (msg.contains("Binding loop") || msg.contains("TypeError")
                    || msg.contains("ReferenceError") || msg.contains("Unable to assign"))
                    bindingWarnings << msg;
            }
        });

        Windows windows(&engine, &plugins, &places);

        const auto filterMenuOf = [](QQuickWindow *w) -> QObject * {
            for (QObject *obj : w->findChildren<QObject *>()) {
                if (obj->inherits("QQuickMenu") && obj->parent()
                    && obj->parent()->property("glyph").toString() == "filter")
                    return obj;
            }
            return nullptr;
        };

        // 1) Save chooser: typing `/` and `Ctrl+Z` in ChooserBar's name field
        //    must NOT open FolderPane search or undo files on disk, and modals
        //    / HelpOverlay must gate Ctrl+F and view/navigation shortcuts.
        {
            ChooserRequest req;
            req.mode = ChooserRequest::Save;
            req.title = "Save gating check";
            req.folder = home.path();
            req.name = "draft.txt";
            req.filters = {{"Pictures", {{1, "image/*"}}}, {"Text", {{0, "*.txt"}}}};
            req.filter = 1;

            auto *dialog = new ChooserDialog(req, ":1.1", [](uint, const QVariantMap &) {});
            Backend *backend = windows.open(req.folder, {}, dialog);
            QVERIFY(backend);
            dialog->setParent(backend);

            QQuickWindow *window = nullptr;
            for (QWindow *each : QGuiApplication::topLevelWindows())
                if (each->isVisible() && each->title() == req.title)
                    window = qobject_cast<QQuickWindow *>(each);
            QVERIFY(window);
            window->requestActivate();
            QVERIFY(QTest::qWaitForWindowFocused(window));
            QTRY_VERIFY(window->property("settled").toBool());

            auto *pane = window->property("activePane").value<QQuickItem *>();
            QVERIFY(pane);
            auto *fileOps = pane->property("paneFileOps").value<FileOps *>();
            QVERIFY(fileOps);

            // Create an undoable rename on disk so Ctrl+Z would revert it if leaked.
            QCOMPARE(fileOps->rename(home.filePath("note.txt"), "renamed.txt"), QString());
            QVERIFY(QFileInfo::exists(home.filePath("renamed.txt")));
            QVERIFY(!QFileInfo::exists(home.filePath("note.txt")));

            // Wait for Save chooser's name field to hold focus.
            QTRY_VERIFY(window->activeFocusItem()
                        && window->activeFocusItem()->property("placeholderText").toString() == "Name");
            QQuickItem *nameField = window->activeFocusItem();
            QVERIFY(window->property("chooserTyping").toBool());
            QVERIFY(pane->property("typing").toBool());
            QVERIFY(!pane->property("paneKeys").toBool());

            // Typing `/` into the name field stays inside nameField (does NOT open search).
            // focusName() selects the stem before ".txt", so typing "sub/new" produces "sub/new.txt".
            for (const char ch : QByteArray("sub/new"))
                QTest::keyClick(window, ch);
            QCoreApplication::processEvents();
            QCOMPARE(window->activeFocusItem(), nameField);
            QCOMPARE(nameField->property("text").toString(), QString("sub/new.txt"));
            QVERIFY(!pane->property("editingPath").toBool());

            // Ctrl+Z and Ctrl+Shift+Z / Ctrl+Y in nameField must NOT undo the file rename on disk.
            QTest::keyClick(window, Qt::Key_Z, Qt::ControlModifier);
            QTest::keyClick(window, Qt::Key_Z, Qt::ControlModifier | Qt::ShiftModifier);
            QTest::keyClick(window, Qt::Key_Y, Qt::ControlModifier);
            QCoreApplication::processEvents();
            QVERIFY2(QFileInfo::exists(home.filePath("renamed.txt")), "Ctrl+Z leaked out of ChooserBar nameField to FileOps::undo()");
            QVERIFY(!QFileInfo::exists(home.filePath("note.txt")));

            // Open ChooserBar's Replace confirmation modal and verify Ctrl+F,
            // Ctrl+1/2/3, zoom, and Alt+Home do not fire behind it.
            nameField->setProperty("text", "a.txt");
            QTest::keyClick(window, Qt::Key_Return);
            QTRY_VERIFY(window->property("chooserAsking").toBool());
            QVERIFY(pane->property("modalOpen").toBool());

            QObject *filterMenu = filterMenuOf(window);
            QVERIFY(filterMenu);
            const QString modeBefore = pane->property("viewMode").toString();
            const QString otherMode = modeBefore == "list" ? "grid" : "list";
            const Qt::Key otherModeKey = otherMode == "list" ? Qt::Key_2 : Qt::Key_3;

            QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
            QTest::keyClick(window, otherModeKey, Qt::ControlModifier);
            QTest::keyClick(window, Qt::Key_Equal, Qt::ControlModifier);
            QCoreApplication::processEvents();
            QVERIFY(!filterMenu->property("visible").toBool());
            QCOMPARE(pane->property("viewMode").toString(), modeBefore);
            QCOMPARE(pane->property("zoom").toReal(), 1.0);

            // Escape closes Replace confirm.
            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!window->property("chooserAsking").toBool());

            // HelpOverlay also blocks Ctrl+F and Ctrl+1/2/3.
            window->setProperty("helpVisible", true);
            QTRY_VERIFY(window->property("helpVisible").toBool());
            QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
            QTest::keyClick(window, otherModeKey, Qt::ControlModifier);
            QCoreApplication::processEvents();
            QVERIFY(!filterMenu->property("visible").toBool());
            QCOMPARE(pane->property("viewMode").toString(), modeBefore);
            window->setProperty("helpVisible", false);
            QTRY_VERIFY(!window->property("helpVisible").toBool());

            // Pane modal (RenameDialog) also blocks Ctrl+F and Ctrl+1/2/3.
            const QVariantMap renameTarget{{"path", home.filePath("a.txt")}, {"isDir", false}};
            QMetaObject::invokeMethod(pane, "openRename", Q_ARG(QVariant, renameTarget));
            QTRY_VERIFY(pane->property("asking").toBool());
            QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
            QTest::keyClick(window, otherModeKey, Qt::ControlModifier);
            QCoreApplication::processEvents();
            QVERIFY(!filterMenu->property("visible").toBool());
            QCOMPARE(pane->property("viewMode").toString(), modeBefore);
            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!pane->property("asking").toBool());

            closeAndFlush(window);
        }

        // 2) Normal window with split pane: Ctrl+W, Ctrl+1/2/3, zoom,
        //    Alt+Left/Home, thumb BackButton, and view.onLoaded focus must
        //    all respect modal dialogs and HelpOverlay.
        {
            const QWindowList before = QGuiApplication::topLevelWindows();
            Backend *leftBackend = windows.open(home.path());
            QVERIFY(leftBackend);
            QTRY_VERIFY(leftBackend->folder()->count() > 0);
            QQuickWindow *window = nullptr;
            for (QWindow *each : QGuiApplication::topLevelWindows()) {
                if (!before.contains(each) && qmlContext(each)
                    && qmlContext(each)->contextProperty("backend").value<Backend *>() == leftBackend) {
                    window = qobject_cast<QQuickWindow *>(each);
                    break;
                }
            }
            QVERIFY(window);
            window->setProperty("settled", true);
            window->resize(1000, 620);
            window->show();
            window->requestActivate();
            QVERIFY(QTest::qWaitForWindowExposed(window));
            QVERIFY(QTest::qWaitForWindowActive(window));

            // Navigate into sub so Back history exists.
            leftBackend->navigate(home.filePath("sub"));
            QTRY_COMPARE(leftBackend->path(), home.filePath("sub"));

            // Split into two panes.
            QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier | Qt::AltModifier);
            QTRY_VERIFY(window->property("split").toBool());
            auto *rightPane = window->property("rightPane").value<QQuickItem *>();
            QVERIFY(rightPane);
            auto *rightBackend = rightPane->property("paneBackend").value<Backend *>();
            auto *rightFileOps = rightPane->property("paneFileOps").value<FileOps *>();
            QVERIFY(rightBackend && rightFileOps);
            rightBackend->navigate(home.path());
            QTRY_COMPARE(rightBackend->path(), home.path());
            rightBackend->navigate(home.filePath("sub"));
            QTRY_COMPARE(rightBackend->path(), home.filePath("sub"));

            // Open New Folder dialog in rightPane -> opens RenameDialog in new-folder mode.
            QVERIFY(QMetaObject::invokeMethod(rightPane, "openNewFolder", Q_ARG(QVariant, home.filePath("sub"))));
            QTRY_VERIFY(rightPane->property("asking").toBool());
            QVERIFY(!QFileInfo::exists(home.filePath("sub/Untitled Folder")));
            QQuickItem *renameField = window->activeFocusItem();
            QVERIFY(renameField);

            const QString modeBefore = rightPane->property("viewMode").toString();
            const QString otherMode = modeBefore == "list" ? "grid" : "list";
            const Qt::Key otherModeKey = otherMode == "list" ? Qt::Key_2 : Qt::Key_3;

            // Ctrl+W, view switch, zoom, navigation, and thumb BackButton must NOT fire while RenameDialog is open.
            QTest::keyClick(window, Qt::Key_W, Qt::ControlModifier);
            QTest::keyClick(window, otherModeKey, Qt::ControlModifier);
            QTest::keyClick(window, Qt::Key_Equal, Qt::ControlModifier);
            QTest::keyClick(window, Qt::Key_Left, Qt::AltModifier);
            QTest::keyClick(window, Qt::Key_Home, Qt::AltModifier);
            QTest::mouseClick(window, Qt::BackButton, Qt::NoModifier,
                              rightPane->mapToScene(QPointF(rightPane->width() / 2, rightPane->height() / 2)).toPoint());
            QCoreApplication::processEvents();
            QVERIFY2(window->property("split").toBool(), "Ctrl+W closed split pane while RenameDialog was open");
            QVERIFY(rightPane->property("asking").toBool());
            QCOMPARE(rightPane->property("viewMode").toString(), modeBefore);
            QCOMPARE(rightPane->property("zoom").toReal(), 1.0);
            QCOMPARE(rightBackend->path(), home.filePath("sub"));

            // Reloading the view while a modal is open must not steal focus from the modal.
            rightPane->setProperty("viewMode", otherMode);
            QCoreApplication::processEvents();
            QCOMPARE(window->activeFocusItem(), renameField);
            rightPane->setProperty("viewMode", modeBefore);
            QCoreApplication::processEvents();
            QCOMPARE(window->activeFocusItem(), renameField);

            // Escape cancels RenameDialog and discards the empty new folder.
            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!rightPane->property("asking").toBool());
            QVERIFY(!QFileInfo::exists(home.filePath("sub/Untitled Folder")));

            // HelpOverlay must also gate Ctrl+W, Ctrl+1/2/3, zoom, Alt+Left/Home, and BackButton.
            window->setProperty("helpVisible", true);
            QTRY_VERIFY(window->property("helpVisible").toBool());
            QTest::keyClick(window, Qt::Key_W, Qt::ControlModifier);
            QTest::keyClick(window, otherModeKey, Qt::ControlModifier);
            QTest::keyClick(window, Qt::Key_Equal, Qt::ControlModifier);
            QTest::keyClick(window, Qt::Key_Left, Qt::AltModifier);
            QTest::keyClick(window, Qt::Key_Home, Qt::AltModifier);
            QTest::mouseClick(window, Qt::BackButton, Qt::NoModifier,
                              rightPane->mapToScene(QPointF(rightPane->width() / 2, rightPane->height() / 2)).toPoint());
            QCoreApplication::processEvents();
            QVERIFY(window->property("split").toBool());
            QCOMPARE(rightPane->property("viewMode").toString(), modeBefore);
            QCOMPARE(rightPane->property("zoom").toReal(), 1.0);
            QCOMPARE(rightBackend->path(), home.filePath("sub"));

            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!window->property("helpVisible").toBool());

            // With no modal active, Ctrl+W closes the split pane — even from the path bar.
            QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
            QTRY_VERIFY(rightPane->property("editingPath").toBool());
            QTest::keyClick(window, Qt::Key_W, Qt::ControlModifier);
            QTRY_VERIFY(!window->property("split").toBool());

            closeAndFlush(window);
        }

        // Verify no circular binding or QML type/reference errors were emitted.
        QVERIFY2(bindingWarnings.isEmpty(), qPrintable(bindingWarnings.join("\n")));
    }

    void clickingColumnsAncestorOrInsideFocusesPane()
    {
        QTemporaryDir dir;
        const QString parentDir = dir.filePath("parent");
        const QString childDir = dir.filePath("parent/child");
        QVERIFY(QDir(dir.path()).mkpath("parent/child"));
        write(dir.filePath("other.txt"), "o");
        write(dir.filePath("parent/sibling.txt"), "s");
        write(dir.filePath("parent/child/leaf.txt"), "l");

        // Wide enough for both split panes to fit 3 columns + PreviewPane
        // (3 * 261 + 300 = 1083 px per pane) once revealEnd lays out the row.
        FolioWindowFixture f(dir.path(), parentDir, QStringLiteral("columns"), QSize(2400, 640), 2, 900);
        QVERIFY(f.ready);

        const auto findRowInColumn = [&](const QString &folderPath, const QString &itemPath) -> QQuickItem * {
            QQuickItem *column = findVisibleItem(f.rightPane, [&](QQuickItem *item) {
                auto *model = qobject_cast<FolderModel *>(item->property("model").value<QObject *>());
                return model && model->path() == folderPath;
            });
            return column ? findVisibleItem(column, [&](QQuickItem *item) {
                return item->property("path").toString() == itemPath;
            }) : nullptr;
        };

        // 1. Clicking an item in the inactive pane's inside preview column focuses that pane.
        QMetaObject::invokeMethod(f.leftPane, "focusView");
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.leftPane);
        QTRY_VERIFY(f.leftPane->hasActiveFocus());
        QVERIFY(!f.rightPane->hasActiveFocus());

        QQuickItem *leafRow = nullptr;
        QTRY_VERIFY((leafRow = findRowInColumn(childDir, dir.filePath("parent/child/leaf.txt"))) != nullptr);
        f.clickInPane(f.rightPane, leafRow);
        QTRY_COMPARE(f.rightBackend->path(), childDir);
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.rightPane);
        QTRY_VERIFY(f.rightPane->hasActiveFocus());
        QTRY_VERIFY(f.rightPane->property("fileKeys").toBool());

        // 2. Clicking a file in the inactive pane's ancestor column focuses that pane.
        QMetaObject::invokeMethod(f.leftPane, "focusView");
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.leftPane);
        QTRY_VERIFY(f.leftPane->hasActiveFocus());
        QVERIFY(!f.rightPane->hasActiveFocus());

        QQuickItem *siblingRow = nullptr;
        QTRY_VERIFY((siblingRow = findRowInColumn(parentDir, dir.filePath("parent/sibling.txt"))) != nullptr);
        f.clickInPane(f.rightPane, siblingRow);
        QTRY_COMPARE(f.rightBackend->path(), parentDir);
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.rightPane);
        QTRY_VERIFY(f.rightPane->hasActiveFocus());
        QTRY_VERIFY(f.rightPane->property("fileKeys").toBool());

        // 3. Clicking a directory in an ancestor column selects it in that
        // column (showing its contents in `inside` without cascading into it)
        // and moves focus out of the sidebar back to the pane.
        f.rightBackend->navigate(childDir);
        QTRY_COMPARE(f.rightBackend->folder()->count(), 1);
        QMetaObject::invokeMethod(f.sidebar, "focusSidebar");
        QTRY_VERIFY(f.sidebar->hasActiveFocus());
        QVERIFY(!f.rightPane->hasActiveFocus());

        QQuickItem *parentRow = nullptr;
        QTRY_VERIFY((parentRow = findRowInColumn(dir.path(), parentDir)) != nullptr);
        f.clickInPane(f.rightPane, parentRow);
        QTRY_COMPARE(f.rightBackend->path(), dir.path());
        QTRY_COMPARE(f.rightBackend->folder()->selectedPaths(), QStringList({parentDir}));
        QTRY_VERIFY(!f.sidebar->hasActiveFocus());
        QTRY_VERIFY(f.rightPane->hasActiveFocus());
        QTRY_VERIFY(f.rightPane->property("fileKeys").toBool());

        // 4. Right-clicking an ancestor column in the inactive pane focuses that pane before opening the menu.
        QMetaObject::invokeMethod(f.leftPane, "focusView");
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.leftPane);
        QTRY_VERIFY(f.leftPane->hasActiveFocus());
        QVERIFY(!f.rightPane->hasActiveFocus());
        QSignalSpy rightFocused(f.rightPane, &QQuickItem::activeFocusChanged);
        QQuickItem *otherRow = nullptr;
        QTRY_VERIFY((otherRow = findRowInColumn(dir.path(), dir.filePath("other.txt"))) != nullptr);
        f.clickInPane(f.rightPane, otherRow, Qt::RightButton);
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.rightPane);
        QVERIFY(!rightFocused.isEmpty() && rightFocused.first().first().toBool());
        QVERIFY(!f.leftPane->hasActiveFocus());
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(f.rightPane->hasActiveFocus());

        // 5. Clicking empty space below the rows in an inactive pane's inside
        // or ancestor column focuses that pane and folder with no selection.
        const auto findColumn = [&](const QString &folderPath) -> QQuickItem * {
            return findVisibleItem(f.rightPane, [&](QQuickItem *item) {
                auto *model = qobject_cast<FolderModel *>(item->property("model").value<QObject *>());
                return model && model->path() == folderPath;
            });
        };
        f.rightBackend->showItem(parentDir);
        QTRY_COMPARE(f.rightBackend->path(), dir.path());
        QTRY_COMPARE(f.rightBackend->folder()->selectedPaths(), QStringList({parentDir}));

        QMetaObject::invokeMethod(f.leftPane, "focusView");
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.leftPane);
        QQuickItem *insideCol = nullptr;
        QTRY_VERIFY((insideCol = findColumn(parentDir)) != nullptr);
        const QPoint insideEmpty = insideCol->mapToScene(QPointF(insideCol->width() / 2, insideCol->height() - 40)).toPoint();
        QTest::mouseClick(f.window, Qt::LeftButton, {}, insideEmpty);
        QTRY_COMPARE(f.rightBackend->path(), parentDir);
        QTRY_VERIFY(!f.rightBackend->folder()->loading());
        QTRY_COMPARE(f.rightPane->property("currentIndex").toInt(), -1);
        QCOMPARE(f.rightBackend->folder()->selectedCount(), 0);
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.rightPane);
        QTRY_VERIFY(f.rightPane->hasActiveFocus());
        QTRY_VERIFY(f.rightPane->property("fileKeys").toBool());

        // Reloading the folder after an empty-space click must keep it unselected.
        {
            QSignalSpy reloaded(f.rightBackend->folder(), &FolderModel::loaded);
            f.rightBackend->folder()->reload();
            QTRY_VERIFY(!reloaded.isEmpty());
            QTRY_VERIFY(!f.rightBackend->folder()->loading());
            QCOMPARE(f.rightPane->property("currentIndex").toInt(), -1);
            QCOMPARE(f.rightBackend->folder()->selectedCount(), 0);
        }

        // Clicking empty space in an inactive pane's ancestor column focuses it unselected too.
        QMetaObject::invokeMethod(f.leftPane, "focusView");
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.leftPane);
        QQuickItem *ancCol = nullptr;
        QTRY_VERIFY((ancCol = findColumn(dir.path())) != nullptr);
        const QPoint ancEmpty = ancCol->mapToScene(QPointF(ancCol->width() / 2, ancCol->height() - 40)).toPoint();
        QTest::mouseClick(f.window, Qt::LeftButton, {}, ancEmpty);
        QTRY_COMPARE(f.rightBackend->path(), dir.path());
        QTRY_VERIFY(!f.rightBackend->folder()->loading());
        QTRY_COMPARE(f.rightPane->property("currentIndex").toInt(), -1);
        QCOMPARE(f.rightBackend->folder()->selectedCount(), 0);
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.rightPane);
        QTRY_VERIFY(f.rightPane->hasActiveFocus());
        QTRY_VERIFY(f.rightPane->property("fileKeys").toBool());

        {
            QSignalSpy reloaded(f.rightBackend->folder(), &FolderModel::loaded);
            f.rightBackend->folder()->reload();
            QTRY_VERIFY(!reloaded.isEmpty());
            QTRY_VERIFY(!f.rightBackend->folder()->loading());
            QCOMPARE(f.rightPane->property("currentIndex").toInt(), -1);
            QCOMPARE(f.rightBackend->folder()->selectedCount(), 0);
        }

        // Down arrow immediately starts selecting from row 0 in that focused folder.
        QTest::keyClick(f.window, Qt::Key_Down);
        QTRY_COMPARE(f.rightPane->property("currentIndex").toInt(), 0);
        QCOMPARE(f.rightBackend->folder()->selectedCount(), 1);
    }

    // F2 on several selected items replaces text in their names, what it
    // would do said as it's typed; on one item it's the single rename.
    void f2OnSeveralItemsReplacesTextInTheirNames()
    {
        QTemporaryDir dir;
        for (const char *name : {"a 1.txt", "a 2.txt", "b.txt", "y-1.txt"})
            write(dir.filePath(name), name);
        const QStringList before{"a 1.txt", "a 2.txt", "b.txt", "y-1.txt"};
        FolioWindowFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1000, 640), 4);
        QVERIFY(f.ready);
        FolderModel *folder = f.backend->folder();
        QMetaObject::invokeMethod(f.pane, "focusView");
        QTRY_VERIFY(f.pane->property("fileKeys").toBool());
        // The pane's dialog that's up, by a property only it has.
        const auto shown = [&](const char *property) {
            return findVisibleItem(f.pane, [&](QQuickItem *item) { return item->metaObject()->indexOfProperty(property) >= 0; });
        };
        const auto focused = [&] { return f.window->activeFocusItem(); };
        const auto colorOf = [](QQuickItem *text) { return text->property("color").value<QColor>(); };
        const auto names = [&] { return QDir(dir.path()).entryList(QDir::Files); };

        // One selected: its name to edit, as before.
        QTRY_COMPARE(f.pane->property("current").toMap().value("path").toString(), dir.filePath("a 1.txt"));
        QCOMPARE(folder->selectedCount(), 1);
        QTest::keyClick(f.window, Qt::Key_F2);
        QTRY_VERIFY(shown("creating"));
        QVERIFY(!shown("applyProblem"));
        QCOMPARE(focused()->property("text").toString(), QString("a 1.txt"));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("asking").toBool());

        // Two selected: what to replace is asked for, not said to be wrong,
        // and there's nothing to rename yet.
        QTest::keyClick(f.window, Qt::Key_Down, Qt::ShiftModifier);
        QTRY_COMPARE(folder->selectedCount(), 2);
        QTest::keyClick(f.window, Qt::Key_F2);
        QQuickItem *dialog = nullptr;
        QTRY_VERIFY((dialog = shown("applyProblem")));
        QVERIFY(!shown("creating"));
        QQuickItem *summary = findVisibleItem(dialog, [](QQuickItem *item) {
            return item->inherits("QQuickText") && item->property("text").toString() == "Type what to replace.";
        });
        QVERIFY(summary);
        QCOMPARE(colorOf(summary), f.theme.foreground());
        const auto button = [&](const QString &text) {
            return findVisibleItem(dialog, [&](QQuickItem *item) {
                return item->inherits("QQuickAbstractButton") && item->property("text").toString() == text;
            });
        };
        QQuickItem *renameButton = button("Rename");
        QQuickItem *regexBox = button("Regex");
        QVERIFY(renameButton && regexBox);
        QVERIFY(!renameButton->isEnabled());
        // A name as the list of them shows it.
        const auto listed = [&](const QString &name) {
            return findVisibleItem(dialog, [&](QQuickItem *item) {
                return item->inherits("QQuickText") && item->property("text").toString() == name;
            });
        };

        // Typed, it says how many names change and lists each as it would be.
        QQuickItem *findField = focused();
        QVERIFY(dialog->isAncestorOf(findField));
        typeText(f.window, "a ");
        QTest::keyClick(f.window, Qt::Key_Tab);
        QQuickItem *replaceField = focused();
        QVERIFY(replaceField != findField && dialog->isAncestorOf(replaceField));
        typeText(f.window, "y-");
        QTRY_COMPARE(summary->property("text").toString(), QString("2 names change."));
        QTRY_VERIFY(listed("y-1.txt") && listed("y-2.txt"));
        QCOMPARE(colorOf(summary), f.theme.foreground());
        QVERIFY(renameButton->isEnabled());

        // A name that's taken only renaming finds: nothing's renamed, the
        // dialog stays and says why until what's asked changes.
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_COMPARE(summary->property("text").toString(), QString("y-1.txt already exists here."));
        QCOMPARE(colorOf(summary), f.theme.red());
        QVERIFY(shown("applyProblem"));
        QCOMPARE(names(), before);
        // Rename tries again, as the drive may say otherwise by then.
        QVERIFY(renameButton->isEnabled());
        QVERIFY(QFile::rename(dir.filePath("y-1.txt"), dir.filePath("y-2.txt")));
        replaceField->forceActiveFocus();
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_COMPARE(summary->property("text").toString(), QString("y-2.txt already exists here."));
        QVERIFY(QFile::rename(dir.filePath("y-2.txt"), dir.filePath("y-1.txt")));
        QCOMPARE(names(), before);
        // Regex checked, or not, is asking something else.
        clickItem(f.window, regexBox);
        QTRY_COMPARE(summary->property("text").toString(), QString("2 names change."));
        QTRY_VERIFY(listed("y-1.txt") && listed("y-2.txt"));
        clickItem(f.window, regexBox);
        QTRY_VERIFY(!regexBox->property("checked").toBool());
        replaceField->forceActiveFocus();
        QMetaObject::invokeMethod(replaceField, "selectAll");
        typeText(f.window, "x-");
        QTRY_COMPARE(summary->property("text").toString(), QString("2 names change."));
        QTRY_VERIFY(listed("x-1.txt") && listed("x-2.txt"));
        QVERIFY(!listed("y-1.txt"));
        QVERIFY(renameButton->isEnabled());

        // The pattern's hint shows only while Regex is checked.
        QQuickItem *hint = nullptr;
        for (QQuickItem *item : dialog->findChildren<QQuickItem *>())
            if (item->inherits("QQuickText") && item->property("text").toString().startsWith("Perl-style pattern (PCRE2). \\1 is the first group."))
                hint = item;
        QVERIFY(hint);
        QVERIFY(!hint->isVisible());
        clickItem(f.window, regexBox);
        QTRY_VERIFY(regexBox->property("checked").toBool());
        QTRY_VERIFY(hint->isVisible());

        // A pattern that isn't valid says so, and Enter renames nothing.
        findField->forceActiveFocus();
        QMetaObject::invokeMethod(findField, "selectAll");
        typeText(f.window, "(");
        QTRY_VERIFY(summary->property("text").toString().startsWith("Not a valid pattern: "));
        QCOMPARE(colorOf(summary), f.theme.red());
        QVERIFY(!renameButton->isEnabled());
        QTest::keyClick(f.window, Qt::Key_Return);
        QCoreApplication::processEvents();
        QVERIFY(shown("applyProblem"));
        QCOMPARE(names(), before);

        // Unchecked, the same text is plain, found nowhere: no problem, and
        // still nothing to rename.
        clickItem(f.window, regexBox);
        QTRY_VERIFY(!regexBox->property("checked").toBool());
        QTRY_COMPARE(summary->property("text").toString(), QString("No names change."));
        QCOMPARE(colorOf(summary), f.theme.foreground());
        QVERIFY(!renameButton->isEnabled());
        QVERIFY(!hint->isVisible());
        // Nor does Enter take it for done.
        findField->forceActiveFocus();
        QTest::keyClick(f.window, Qt::Key_Return);
        QCoreApplication::processEvents();
        QVERIFY(shown("applyProblem"));
        QCOMPARE(names(), before);

        // Enter renames them, as one change to undo, and the dialog goes.
        findField->forceActiveFocus();
        QMetaObject::invokeMethod(findField, "selectAll");
        typeText(f.window, "a ");
        QTRY_VERIFY(renameButton->isEnabled());
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
        QCOMPARE(names(), (QStringList{"b.txt", "x-1.txt", "x-2.txt", "y-1.txt"}));
        QCOMPARE(f.pane->property("paneFileOps").value<FileOps *>()->undoName(), QString("Undo Rename"));
        FileOps::forgetHistory();
    }

    // The names of the items being renamed, each as it is and as it would
    // be, follow what's typed; an extension is left alone unless it's asked
    // for. A click on a name puts it in Replace and renames nothing, and the
    // keyboard reaches the list past the checkboxes. Opened again on other
    // items it lists those, and renames them as it listed them.
    void batchRenameListsEachNameAsItIsAndWouldBe()
    {
        QTest::failOnWarning(QRegularExpression("BatchRenameDialog"));
        QTemporaryDir dir, away;
        for (const char *name : {"a 1.txt", "a 2.txt"})
            write(dir.filePath(name), name);
        QVERIFY(QDir(dir.path()).mkpath("my.dir"));
        const QStringList before{"a 1.txt", "a 2.txt", "my.dir"};
        const auto names = [&] { return QDir(dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot); };
        FileOps::forgetHistory();
        FolioWindowFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1000, 800), 3);
        QVERIFY(f.ready);
        // English from its catalog, for the count's one form.
        QCoreApplication::installTranslator(&f.translator);
        const auto untranslated = qScopeGuard([&] { QCoreApplication::removeTranslator(&f.translator); });
        FolderModel *folder = f.backend->folder();
        auto *ops = f.pane->property("paneFileOps").value<FileOps *>();
        QVERIFY(ops);
        QSignalSpy renamed(ops, &FileOps::renamed);
        QMetaObject::invokeMethod(f.pane, "focusView");
        QTRY_VERIFY(f.pane->property("fileKeys").toBool());
        QTest::keyClick(f.window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(folder->selectedCount(), 3);
        QTest::keyClick(f.window, Qt::Key_F2);
        QQuickItem *dialog = nullptr;
        QTRY_VERIFY((dialog = findVisibleItem(f.pane, [](QQuickItem *item) {
                         return item->metaObject()->indexOfProperty("applyProblem") >= 0;
                     })));
        const auto focused = [&] { return f.window->activeFocusItem(); };
        // As drawn: a theme's mixed color can come back in another spec.
        const auto colorOf = [](QObject *item) { return item->property("color").value<QColor>().rgba(); };
        const auto button = [&](const QString &text) {
            return findVisibleItem(dialog, [&](QQuickItem *item) {
                return item->inherits("QQuickAbstractButton") && item->property("text").toString() == text;
            });
        };
        const auto said = [&](const QString &text) {
            return findVisibleItem(dialog, [&](QQuickItem *item) {
                return item->inherits("QQuickText") && item->property("text").toString() == text;
            });
        };
        QQuickItem *extensionBox = button("Include extension");
        QQuickItem *regexBox = button("Regex");
        QVERIFY(extensionBox && regexBox);
        QVERIFY(!extensionBox->property("checked").toBool());
        // Side by side at this width, in that order, mirrored right to left.
        const auto sideBySide = [&](bool mirrored) {
            const QRectF extension(extensionBox->mapToScene(QPointF(0, 0)), extensionBox->size());
            const QRectF regex(regexBox->mapToScene(QPointF(0, 0)), regexBox->size());
            return qFuzzyCompare(extension.top() + 1, regex.top() + 1)
                   && (mirrored ? regex.right() <= extension.left() : extension.right() <= regex.left());
        };
        QTRY_VERIFY(sideBySide(false));
        {
            const Qt::LayoutDirection direction = QGuiApplication::layoutDirection();
            const auto restoreDirection = qScopeGuard([direction] { QGuiApplication::setLayoutDirection(direction); });
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
            QTRY_VERIFY(sideBySide(true));
        }
        QTRY_VERIFY(sideBySide(false));
        QVERIFY(said("Click a name to put it in Replace."));
        QVERIFY(said("Current") && said("New"));
        QQuickItem *list = findVisibleItem(dialog, [](QQuickItem *item) { return item->inherits("QQuickListView"); });
        QVERIFY(list);
        // The bordered box the list is in, under its headings.
        QQuickItem *box = dialog->findChild<QQuickItem *>("namesBox");
        QVERIFY(box && box->isAncestorOf(list));
        const auto edgeOf = [&] { return colorOf(box->property("border").value<QObject *>()); };
        const auto delegates = [&] { return list->property("contentItem").value<QQuickItem *>()->childItems(); };
        // Its names as drawn in it, not its hover tip's.
        const auto textsOf = [](QQuickItem *row) {
            QList<QQuickItem *> texts;
            for (QQuickItem *item : row->findChildren<QQuickItem *>())
                if (item->inherits("QQuickText") && row->isAncestorOf(item))
                    texts << item;
            return texts;
        };
        // Each row as shown, its name now and after.
        const auto rows = [&] {
            QStringList shown;
            for (QQuickItem *row : delegates()) {
                const QList<QQuickItem *> texts = textsOf(row);
                if (texts.size() == 2)
                    shown << texts[0]->property("text").toString() + " | " + texts[1]->property("text").toString();
            }
            shown.sort();
            return shown;
        };
        const auto row = [&](const QString &name) -> QQuickItem * {
            for (QQuickItem *row : delegates())
                if (const QList<QQuickItem *> texts = textsOf(row);
                    texts.size() == 2 && texts[0]->property("text").toString() == name)
                    return row;
            return nullptr;
        };
        const auto rowAt = [&](int index) -> QQuickItem * {
            for (QQuickItem *row : delegates())
                if (row->property("index").toInt() == index)
                    return row;
            return nullptr;
        };
        // The rows whose new name is marked as changing, in the theme's
        // yellow; every other name, current or new, in its foreground.
        QVERIFY(f.theme.yellow().rgba() != f.theme.foreground().rgba());
        const auto marked = [&] {
            QStringList marked;
            for (QQuickItem *row : delegates()) {
                const QList<QQuickItem *> texts = textsOf(row);
                if (texts.size() != 2)
                    continue;
                if (colorOf(texts[0]) != f.theme.foreground().rgba())
                    return QStringList{"current name in another color"};
                if (colorOf(texts[1]) == f.theme.yellow().rgba())
                    marked << texts[0]->property("text").toString();
                else if (colorOf(texts[1]) != f.theme.foreground().rgba())
                    return QStringList{"new name in another color"};
            }
            marked.sort();
            return marked;
        };

        // Opened with nothing in Replace, each name listed as it is.
        QQuickItem *findField = focused();
        QVERIFY(findField && dialog->isAncestorOf(findField));
        QCOMPARE(findField->property("text").toString(), QString());
        QTRY_COMPARE(rows(), QStringList({"a 1.txt | a 1.txt", "a 2.txt | a 2.txt", "my.dir | my.dir"}));
        QCOMPARE(marked(), QStringList());

        // As it's typed, each name that changes is shown as it would be.
        typeText(f.window, "a ");
        QTest::keyClick(f.window, Qt::Key_Tab);
        QQuickItem *replaceField = focused();
        QVERIFY(replaceField != findField && dialog->isAncestorOf(replaceField));
        typeText(f.window, "x-");
        QTRY_COMPARE(rows(), QStringList({"a 1.txt | x-1.txt", "a 2.txt | x-2.txt", "my.dir | my.dir"}));
        QVERIFY(said("2 names change."));
        QCOMPARE(marked(), QStringList({"a 1.txt", "a 2.txt"}));

        // A dot is found before a file's extension, and anywhere in a
        // folder's name.
        findField->forceActiveFocus();
        QMetaObject::invokeMethod(findField, "selectAll");
        typeText(f.window, ".");
        replaceField->forceActiveFocus();
        QMetaObject::invokeMethod(replaceField, "selectAll");
        typeText(f.window, "_");
        QTRY_COMPARE(rows(), QStringList({"a 1.txt | a 1.txt", "a 2.txt | a 2.txt", "my.dir | my_dir"}));
        QVERIFY(said("1 name changes."));
        QCOMPARE(marked(), QStringList({"my.dir"}));
        // A name that's taken only renaming finds stands until what's asked
        // changes, as checking Include extension does; with the extension
        // included, the dot in it is found too.
        write(dir.filePath("my_dir"), "taken");
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_VERIFY(said("my_dir already exists here."));
        QCOMPARE(colorOf(said("my_dir already exists here.")), f.theme.red().rgba());
        clickItem(f.window, extensionBox);
        QTRY_VERIFY(extensionBox->property("checked").toBool());
        QTRY_COMPARE(rows(), QStringList({"a 1.txt | a 1_txt", "a 2.txt | a 2_txt", "my.dir | my_dir"}));
        QTRY_VERIFY(said("3 names change."));
        QVERIFY(!said("my_dir already exists here."));
        QVERIFY(QFile::rename(dir.filePath("my_dir"), away.filePath("my_dir")));
        QCOMPARE(names(), before);
        QCOMPARE(renamed.count(), 0);

        // While there's a problem, the names are listed as they are.
        clickItem(f.window, regexBox);
        QTRY_VERIFY(said("Two items would be named _______."));
        // The hint's examples, each of which works with the extension left
        // out (renameAllReplacesInEachName has them).
        QVERIFY(said("Perl-style pattern (PCRE2). \\1 is the first group.\n"
                     "^ → 2026-  ·  $ → -v2  ·  (\\w+)-(\\w+) → \\2-\\1"));
        QCOMPARE(rows(), QStringList({"a 1.txt | a 1.txt", "a 2.txt | a 2.txt", "my.dir | my.dir"}));
        QCOMPARE(marked(), QStringList());
        clickItem(f.window, regexBox);
        QTRY_VERIFY(said("3 names change."));

        // A click on a name puts in Replace what's searched of it: all of it
        // with the extension, and renames nothing.
        QVERIFY(edgeOf() != f.theme.accent().rgba());
        clickItem(f.window, row("a 2.txt"));
        QTRY_COMPARE(findField->property("text").toString(), QString("a 2.txt"));
        QVERIFY(findField->hasActiveFocus());
        // Without, what's before it; a folder has none.
        clickItem(f.window, extensionBox);
        QTRY_VERIFY(!extensionBox->property("checked").toBool());
        clickItem(f.window, row("a 1.txt"));
        QTRY_COMPARE(findField->property("text").toString(), QString("a 1"));
        QVERIFY(findField->hasActiveFocus());
        clickItem(f.window, row("my.dir"));
        QTRY_COMPARE(findField->property("text").toString(), QString("my.dir"));
        QVERIFY(dialog->isVisible());
        QCOMPARE(names(), before);
        QCOMPARE(renamed.count(), 0);
        QCOMPARE(ops->undoName(), QString());

        // Tab goes from the fields over the checkboxes to the list, which
        // shows it has the keyboard, and where Down moves and Enter or Space
        // does what a click does; on to the buttons.
        list->setProperty("currentIndex", 0);
        replaceField->forceActiveFocus();
        QTest::keyClick(f.window, Qt::Key_Tab);
        QCOMPARE(focused(), extensionBox);
        QTest::keyClick(f.window, Qt::Key_Tab);
        QCOMPARE(focused(), regexBox);
        QTest::keyClick(f.window, Qt::Key_Tab);
        // The list, or the row it has current.
        QVERIFY(list->hasActiveFocus());
        QCOMPARE(edgeOf(), f.theme.accent().rgba());
        QTest::keyClick(f.window, Qt::Key_Down);
        QTRY_COMPARE(list->property("currentIndex").toInt(), 1);
        QColor current = f.theme.accent();
        current.setAlphaF(0.18);
        QCOMPARE(colorOf(rowAt(1)), current.rgba());
        QCOMPARE(QColor::fromRgba(colorOf(rowAt(0))).alpha(), 0);
        const QString second = textsOf(rowAt(1)).value(0)->property("text").toString();
        QVERIFY(before.contains(second));
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_VERIFY(findField->hasActiveFocus());
        QCOMPARE(findField->property("text").toString(), second == "my.dir" ? second : second.chopped(4));
        const QString first = textsOf(rowAt(0)).value(0)->property("text").toString();
        list->forceActiveFocus();
        list->setProperty("currentIndex", 0);
        QTest::keyClick(f.window, Qt::Key_Space);
        QTRY_VERIFY(findField->hasActiveFocus());
        QCOMPARE(findField->property("text").toString(), first == "my.dir" ? first : first.chopped(4));
        findField->setProperty("text", QString());
        list->forceActiveFocus();
        QTest::keyClick(f.window, Qt::Key_Enter, Qt::KeypadModifier);
        QTRY_VERIFY(findField->hasActiveFocus());
        QCOMPARE(findField->property("text").toString(), first == "my.dir" ? first : first.chopped(4));
        QCOMPARE(names(), before);
        QCOMPARE(renamed.count(), 0);
        QCOMPARE(ops->undoName(), QString());
        list->forceActiveFocus();
        QTest::keyClick(f.window, Qt::Key_Tab);
        QCOMPARE(focused(), button("Cancel"));

        // Escape leaves them alone, from the list too.
        clickItem(f.window, extensionBox);
        clickItem(f.window, regexBox);
        QTRY_VERIFY(extensionBox->property("checked").toBool() && regexBox->property("checked").toBool());
        list->forceActiveFocus();
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
        QCOMPARE(names(), before);

        // Opened again on two of them: their names, nothing in Replace, and
        // the extension left out again. What it lists is what's renamed:
        // without the extension, then with it, each undone after.
        const auto reopen = [&] {
            QMetaObject::invokeMethod(f.pane, "focusView");
            QTRY_VERIFY(f.pane->property("fileKeys").toBool());
            QTRY_VERIFY(folder->indexOf("a 2.txt") >= 0 && folder->indexOf("my.dir") >= 0);
            folder->selectRows({folder->indexOf("a 2.txt"), folder->indexOf("my.dir")});
            QTRY_COMPARE(folder->selectedCount(), 2);
            QTest::keyClick(f.window, Qt::Key_F2);
            QTRY_VERIFY((dialog = findVisibleItem(f.pane, [](QQuickItem *item) {
                             return item->metaObject()->indexOfProperty("applyProblem") >= 0;
                         })));
            extensionBox = button("Include extension");
            regexBox = button("Regex");
            list = findVisibleItem(dialog, [](QQuickItem *item) { return item->inherits("QQuickListView"); });
            QVERIFY(extensionBox && regexBox && list);
            QTRY_VERIFY((findField = focused()) && dialog->isAncestorOf(findField));
            QCOMPARE(findField->property("text").toString(), QString());
            QVERIFY(!extensionBox->property("checked").toBool());
            QVERIFY(!regexBox->property("checked").toBool());
            QTRY_COMPARE(rows(), QStringList({"a 2.txt | a 2.txt", "my.dir | my.dir"}));
            typeText(f.window, ".");
            QTest::keyClick(f.window, Qt::Key_Tab);
            replaceField = focused();
            QCOMPARE(replaceField->property("text").toString(), QString());
            typeText(f.window, "_");
        };
        const auto renameAsListed = [&](const QStringList &listed, const QStringList &renamedTo) {
            QTRY_COMPARE(rows(), listed);
            replaceField->forceActiveFocus();
            QTest::keyClick(f.window, Qt::Key_Return);
            QTRY_VERIFY(!f.pane->property("asking").toBool());
            QCOMPARE(names(), renamedTo);
            ops->undo();
            QTRY_VERIFY(ops->busy().isEmpty());
            QCOMPARE(names(), before);
        };
        reopen();
        QVERIFY(said("1 name changes."));
        renameAsListed({"a 2.txt | a 2.txt", "my.dir | my_dir"}, {"a 1.txt", "a 2.txt", "my_dir"});
        reopen();
        clickItem(f.window, extensionBox);
        renameAsListed({"a 2.txt | a 2_txt", "my.dir | my_dir"}, {"a 1.txt", "a 2_txt", "my_dir"});
        FileOps::forgetHistory();
    }

    // More than eight items scroll within eight rows, and what's typed
    // changes what's in them without moving the list.
    void batchRenameListScrollsAndKeepsItsPlace()
    {
        QTest::failOnWarning(QRegularExpression("BatchRenameDialog"));
        QTemporaryDir dir;
        for (int i = 1; i <= 12; ++i)
            write(dir.filePath(QString("f%1.txt").arg(i, 2, 10, QChar('0'))), "x");
        FolioWindowFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1000, 900), 12);
        QVERIFY(f.ready);
        QMetaObject::invokeMethod(f.pane, "focusView");
        QTRY_VERIFY(f.pane->property("fileKeys").toBool());
        QTest::keyClick(f.window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(f.backend->folder()->selectedCount(), 12);
        QTest::keyClick(f.window, Qt::Key_F2);
        QQuickItem *dialog = nullptr;
        QTRY_VERIFY((dialog = findVisibleItem(f.pane, [](QQuickItem *item) {
                         return item->metaObject()->indexOfProperty("applyProblem") >= 0;
                     })));
        QQuickItem *findField = f.window->activeFocusItem();
        QVERIFY(findField && dialog->isAncestorOf(findField));
        QQuickItem *list = findVisibleItem(dialog, [](QQuickItem *item) { return item->inherits("QQuickListView"); });
        QVERIFY(list);
        QCOMPARE(list->property("count").toInt(), 12);
        QTRY_VERIFY(list->height() > 0 && list->property("contentHeight").toReal() > list->height());

        list->forceActiveFocus();
        for (int i = 0; i < 11; ++i)
            QTest::keyClick(f.window, Qt::Key_Down);
        QTRY_COMPARE(list->property("currentIndex").toInt(), 11);
        QTRY_VERIFY(list->property("contentY").toReal() > 0);
        const qreal scrolled = list->property("contentY").toReal();
        const auto last = [&] {
            QStringList texts;
            for (QQuickItem *row : list->property("contentItem").value<QQuickItem *>()->childItems())
                if (row->property("index").toInt() == 11)
                    for (QQuickItem *item : row->findChildren<QQuickItem *>())
                        if (item->inherits("QQuickText") && row->isAncestorOf(item))
                            texts << item->property("text").toString();
            return texts.join(" | ");
        };
        QCOMPARE(last(), QString("f12.txt | f12.txt"));
        findField->forceActiveFocus();
        typeText(f.window, "f1");
        QTRY_COMPARE(last(), QString("f12.txt | 2.txt"));
        QCOMPARE(list->property("contentY").toReal(), scrolled);
        QCOMPARE(list->property("currentIndex").toInt(), 11);
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
    }

    // Enter before anything's typed renames nothing and leaves the dialog
    // up. With Regex checked, a click on a name puts it in Replace escaped,
    // so that it finds just that name.
    void batchRenameWaitsForWhatToReplaceAndEscapesAPattern()
    {
        QTest::failOnWarning(QRegularExpression("BatchRenameDialog"));
        QTemporaryDir dir;
        for (const char *name : {"a (1).txt", "a 1.txt"})
            write(dir.filePath(name), name);
        const QStringList before{"a (1).txt", "a 1.txt"};
        const auto names = [&] { return QDir(dir.path()).entryList(QDir::Files); };
        FileOps::forgetHistory();
        FolioWindowFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1000, 800), 2);
        QVERIFY(f.ready);
        auto *ops = f.pane->property("paneFileOps").value<FileOps *>();
        QVERIFY(ops);
        QSignalSpy renamed(ops, &FileOps::renamed);
        QMetaObject::invokeMethod(f.pane, "focusView");
        QTRY_VERIFY(f.pane->property("fileKeys").toBool());
        QTest::keyClick(f.window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(f.backend->folder()->selectedCount(), 2);
        QTest::keyClick(f.window, Qt::Key_F2);
        QQuickItem *dialog = nullptr;
        QTRY_VERIFY((dialog = findVisibleItem(f.pane, [](QQuickItem *item) {
                         return item->metaObject()->indexOfProperty("applyProblem") >= 0;
                     })));
        QQuickItem *findField = f.window->activeFocusItem();
        QVERIFY(findField && dialog->isAncestorOf(findField));

        QTest::keyClick(f.window, Qt::Key_Return);
        QTest::keyClick(f.window, Qt::Key_Enter, Qt::KeypadModifier);
        QCoreApplication::processEvents();
        QVERIFY(dialog->isVisible());
        QVERIFY(f.pane->property("asking").toBool());
        QCOMPARE(names(), before);
        QCOMPARE(renamed.count(), 0);
        QCOMPARE(ops->undoName(), QString());

        QQuickItem *regexBox = findVisibleItem(dialog, [](QQuickItem *item) {
            return item->inherits("QQuickAbstractButton") && item->property("text").toString() == "Regex";
        });
        QQuickItem *list = findVisibleItem(dialog, [](QQuickItem *item) { return item->inherits("QQuickListView"); });
        QVERIFY(regexBox && list);
        // Each row as shown, its name now and after, and the row of a name.
        const auto textsOf = [](QQuickItem *row) {
            QStringList texts;
            for (QQuickItem *item : row->findChildren<QQuickItem *>())
                if (item->inherits("QQuickText") && row->isAncestorOf(item))
                    texts << item->property("text").toString();
            return texts;
        };
        const auto rows = [&] {
            QStringList shown;
            for (QQuickItem *row : list->property("contentItem").value<QQuickItem *>()->childItems())
                if (const QStringList texts = textsOf(row); texts.size() == 2)
                    shown << texts.join(" | ");
            shown.sort();
            return shown;
        };
        const auto row = [&](const QString &name) -> QQuickItem * {
            for (QQuickItem *row : list->property("contentItem").value<QQuickItem *>()->childItems())
                if (const QStringList texts = textsOf(row); texts.size() == 2 && texts[0] == name)
                    return row;
            return nullptr;
        };
        // The card takes its place once the list has its height, and a click
        // aimed at where the checkbox is before then would miss it.
        QTRY_VERIFY(list->height() > 0);
        clickItem(f.window, regexBox);
        QTRY_VERIFY(regexBox->property("checked").toBool());
        QTRY_VERIFY(row("a (1).txt"));
        // Below the pattern's hint, the list is Tabbed to, then Enter on it.
        regexBox->forceActiveFocus();
        QTest::keyClick(f.window, Qt::Key_Tab);
        QTRY_VERIFY(list->hasActiveFocus());
        list->setProperty("currentIndex", row("a (1).txt")->property("index"));
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_COMPARE(findField->property("text").toString(), QString("a \\(1\\)"));
        QVERIFY(findField->hasActiveFocus());
        QTest::keyClick(f.window, Qt::Key_Tab);
        typeText(f.window, "b");
        QTRY_COMPARE(rows(), QStringList({"a (1).txt | b.txt", "a 1.txt | a 1.txt"}));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
        QCOMPARE(names(), before);
    }

    // A click on a name leaves it to be replaced by nothing yet: what with
    // is asked for, not said to be wrong, and nothing's renamed until it's
    // typed. Any other problem is still in red, and replacing part of a name
    // with nothing renames.
    void batchRenameAsksWhatToReplaceAClickedNameWith()
    {
        QTest::failOnWarning(QRegularExpression("BatchRenameDialog"));
        QTemporaryDir dir;
        const QStringList before{"shot 1-folio.png", "shot 2.png", "shot 3.png"};
        for (const QString &name : before)
            write(dir.filePath(name), name.toUtf8());
        const auto names = [&] { return QDir(dir.path()).entryList(QDir::Files); };
        FileOps::forgetHistory();
        FolioWindowFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1000, 800), 3);
        QVERIFY(f.ready);
        // English from its catalog, for the count's one form.
        QCoreApplication::installTranslator(&f.translator);
        const auto untranslated = qScopeGuard([&] { QCoreApplication::removeTranslator(&f.translator); });
        auto *ops = f.pane->property("paneFileOps").value<FileOps *>();
        QVERIFY(ops);
        QSignalSpy renamed(ops, &FileOps::renamed);
        QMetaObject::invokeMethod(f.pane, "focusView");
        QTRY_VERIFY(f.pane->property("fileKeys").toBool());
        QTest::keyClick(f.window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(f.backend->folder()->selectedCount(), 3);
        QTest::keyClick(f.window, Qt::Key_F2);
        QQuickItem *dialog = nullptr;
        QTRY_VERIFY((dialog = findVisibleItem(f.pane, [](QQuickItem *item) {
                         return item->metaObject()->indexOfProperty("applyProblem") >= 0;
                     })));
        QQuickItem *findField = f.window->activeFocusItem();
        QVERIFY(findField && dialog->isAncestorOf(findField));
        const auto button = [&](const QString &text) {
            return findVisibleItem(dialog, [&](QQuickItem *item) {
                return item->inherits("QQuickAbstractButton") && item->property("text").toString() == text;
            });
        };
        QQuickItem *renameButton = button("Rename");
        QQuickItem *regexBox = button("Regex");
        QQuickItem *list = findVisibleItem(dialog, [](QQuickItem *item) { return item->inherits("QQuickListView"); });
        QQuickItem *summary = findVisibleItem(dialog, [](QQuickItem *item) {
            return item->inherits("QQuickText") && item->property("text").toString() == "Type what to replace.";
        });
        QVERIFY(renameButton && regexBox && list && summary);
        const auto said = [&] { return summary->property("text").toString(); };
        const auto colorOf = [](QQuickItem *text) { return text->property("color").value<QColor>().rgba(); };
        // A row by its current name, and each row as shown, its name now
        // and after.
        const auto textsOf = [](QQuickItem *row) {
            QStringList texts;
            for (QQuickItem *item : row->findChildren<QQuickItem *>())
                if (item->inherits("QQuickText") && row->isAncestorOf(item))
                    texts << item->property("text").toString();
            return texts;
        };
        const auto row = [&](const QString &name) -> QQuickItem * {
            for (QQuickItem *row : list->property("contentItem").value<QQuickItem *>()->childItems())
                if (const QStringList texts = textsOf(row); texts.size() == 2 && texts[0] == name)
                    return row;
            return nullptr;
        };
        const auto rows = [&] {
            QStringList shown;
            for (QQuickItem *row : list->property("contentItem").value<QQuickItem *>()->childItems())
                if (const QStringList texts = textsOf(row); texts.size() == 2)
                    shown << texts.join(" | ");
            shown.sort();
            return shown;
        };
        const QStringList asTheyAre{"shot 1-folio.png | shot 1-folio.png", "shot 2.png | shot 2.png",
                                    "shot 3.png | shot 3.png"};

        // Typed, a name left empty is wrong: nothing to replace it with may
        // be what's meant.
        typeText(f.window, "shot 3");
        QTRY_COMPARE(said(), QString("A name can't be empty."));
        QCOMPARE(colorOf(summary), f.theme.red().rgba());
        QVERIFY(!renameButton->isEnabled());

        // Clicked, a name's all in Replace, with nothing to replace it with.
        QTRY_VERIFY(row("shot 2.png"));
        clickItem(f.window, row("shot 2.png"));
        QTRY_COMPARE(findField->property("text").toString(), QString("shot 2"));
        QTRY_COMPARE(said(), QString("Type what to replace it with."));
        QCOMPARE(colorOf(summary), f.theme.foreground().rgba());
        QVERIFY(!renameButton->isEnabled());
        QCOMPARE(rows(), asTheyAre);
        QVERIFY(findField->hasActiveFocus());
        QTest::keyClick(f.window, Qt::Key_Return);
        QCoreApplication::processEvents();
        QVERIFY(f.pane->property("asking").toBool());
        QCOMPARE(said(), QString("Type what to replace it with."));
        QCOMPARE(names(), before);
        QCOMPARE(renamed.count(), 0);
        QCOMPARE(ops->undoName(), QString());

        // Typed, what it changes is said as ever; taken back, it's asked
        // for again.
        QTest::keyClick(f.window, Qt::Key_Tab);
        QQuickItem *replaceField = f.window->activeFocusItem();
        QVERIFY(replaceField != findField && dialog->isAncestorOf(replaceField));
        typeText(f.window, "x");
        QTRY_COMPARE(said(), QString("1 name changes."));
        QCOMPARE(colorOf(summary), f.theme.foreground().rgba());
        QVERIFY(renameButton->isEnabled());
        QTest::keyClick(f.window, Qt::Key_Backspace);
        QTRY_COMPARE(said(), QString("Type what to replace it with."));
        QCOMPARE(colorOf(summary), f.theme.foreground().rgba());
        QVERIFY(!renameButton->isEnabled());
        // Replaced with only a space, the name's still empty: that's wrong.
        typeText(f.window, " ");
        QTRY_COMPARE(said(), QString("A name can't be empty."));
        QCOMPARE(colorOf(summary), f.theme.red().rgba());
        QTest::keyClick(f.window, Qt::Key_Backspace);
        QTRY_COMPARE(said(), QString("Type what to replace it with."));
        // Once Replace is typed in, a name left empty is wrong again, even
        // as the click had it.
        findField->forceActiveFocus();
        QMetaObject::invokeMethod(findField, "selectAll");
        typeText(f.window, "shot 2");
        QTRY_COMPARE(said(), QString("A name can't be empty."));
        QCOMPARE(colorOf(summary), f.theme.red().rgba());
        QVERIFY(!renameButton->isEnabled());

        // A pattern that isn't valid is still a problem, in red, with
        // nothing to replace with.
        clickItem(f.window, regexBox);
        QTRY_VERIFY(regexBox->property("checked").toBool());
        findField->forceActiveFocus();
        QMetaObject::invokeMethod(findField, "selectAll");
        typeText(f.window, "(");
        QTRY_VERIFY(said().startsWith("Not a valid pattern: "));
        QCOMPARE(colorOf(summary), f.theme.red().rgba());
        QVERIFY(!renameButton->isEnabled());

        // Replacing part of a name with nothing renames it.
        clickItem(f.window, regexBox);
        QTRY_VERIFY(!regexBox->property("checked").toBool());
        findField->forceActiveFocus();
        QMetaObject::invokeMethod(findField, "selectAll");
        typeText(f.window, "-folio");
        QTRY_COMPARE(said(), QString("1 name changes."));
        QCOMPARE(colorOf(summary), f.theme.foreground().rgba());
        QCOMPARE(rows(), QStringList({"shot 1-folio.png | shot 1.png", "shot 2.png | shot 2.png",
                                      "shot 3.png | shot 3.png"}));
        QVERIFY(renameButton->isEnabled());
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
        QCOMPARE(names(), QStringList({"shot 1.png", "shot 2.png", "shot 3.png"}));
        QCOMPARE(contents(dir.filePath("shot 1.png")), QByteArray("shot 1-folio.png"));
        ops->undo();
        QTRY_VERIFY(ops->busy().isEmpty());
        QCOMPARE(names(), before);

        // Opened again, nothing of a click before is kept: Replace set some
        // other way, a name left empty is wrong.
        const auto reopen = [&] {
            QMetaObject::invokeMethod(f.pane, "focusView");
            QTRY_VERIFY(f.pane->property("fileKeys").toBool());
            QTest::keyClick(f.window, Qt::Key_A, Qt::ControlModifier);
            QTRY_COMPARE(f.backend->folder()->selectedCount(), 3);
            QTest::keyClick(f.window, Qt::Key_F2);
            QTRY_VERIFY(f.pane->property("asking").toBool());
            QTRY_VERIFY(findField->hasActiveFocus());
            QTRY_COMPARE(said(), QString("Type what to replace."));
        };
        reopen();
        QTRY_VERIFY(row("shot 3.png"));
        QTRY_VERIFY(list->height() >= row("shot 3.png")->height());
        clickItem(f.window, row("shot 3.png"));
        QTRY_COMPARE(said(), QString("Type what to replace it with."));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
        reopen();
        findField->setProperty("text", QString("shot 3"));
        QTRY_COMPARE(said(), QString("A name can't be empty."));
        QCOMPARE(colorOf(summary), f.theme.red().rgba());
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
        QCOMPARE(names(), before);
        FileOps::forgetHistory();
    }

    // A name a click put in Replace follows the checkboxes: with its
    // extension or without, escaped as a pattern or not, still asking what
    // to replace it with, and the keyboard stays on the checkbox. Typed
    // over, Replace is left alone. Opened again, nothing of it is kept.
    void batchRenameRefillsAClickedNameAsTheCheckboxesChange()
    {
        QTest::failOnWarning(QRegularExpression("BatchRenameDialog"));
        QTemporaryDir dir;
        const QStringList before{"a (1).txt", "b.txt"};
        for (const QString &name : before)
            write(dir.filePath(name), name.toUtf8());
        const auto names = [&] { return QDir(dir.path()).entryList(QDir::Files); };
        FolioWindowFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1000, 800), 2);
        QVERIFY(f.ready);
        const auto open = [&] {
            QMetaObject::invokeMethod(f.pane, "focusView");
            QTRY_VERIFY(f.pane->property("fileKeys").toBool());
            QTest::keyClick(f.window, Qt::Key_A, Qt::ControlModifier);
            QTRY_COMPARE(f.backend->folder()->selectedCount(), 2);
            QTest::keyClick(f.window, Qt::Key_F2);
            QTRY_VERIFY(f.pane->property("asking").toBool());
        };
        open();
        QQuickItem *dialog = nullptr;
        QTRY_VERIFY((dialog = findVisibleItem(f.pane, [](QQuickItem *item) {
                         return item->metaObject()->indexOfProperty("applyProblem") >= 0;
                     })));
        QQuickItem *findField = f.window->activeFocusItem();
        QVERIFY(findField && dialog->isAncestorOf(findField));
        const auto button = [&](const QString &text) {
            return findVisibleItem(dialog, [&](QQuickItem *item) {
                return item->inherits("QQuickAbstractButton") && item->property("text").toString() == text;
            });
        };
        QQuickItem *renameButton = button("Rename");
        QQuickItem *extensionBox = button("Include extension");
        QQuickItem *regexBox = button("Regex");
        QQuickItem *list = findVisibleItem(dialog, [](QQuickItem *item) { return item->inherits("QQuickListView"); });
        QQuickItem *summary = findVisibleItem(dialog, [](QQuickItem *item) {
            return item->inherits("QQuickText") && item->property("text").toString() == "Type what to replace.";
        });
        QVERIFY(renameButton && extensionBox && regexBox && list && summary);
        const auto replace = [&] { return findField->property("text").toString(); };
        const auto row = [&](const QString &name) -> QQuickItem * {
            for (QQuickItem *row : list->property("contentItem").value<QQuickItem *>()->childItems())
                for (QQuickItem *item : row->findChildren<QQuickItem *>())
                    if (item->inherits("QQuickText") && row->isAncestorOf(item)
                        && item->property("text").toString() == name)
                        return row;
            return nullptr;
        };
        // Still asking what to replace the clicked name with, as after the
        // click itself.
        const auto asking = [&] {
            return summary->property("text").toString() == "Type what to replace it with."
                   && summary->property("color").value<QColor>().rgba() == f.theme.foreground().rgba()
                   && !renameButton->isEnabled();
        };

        QTRY_VERIFY(row("a (1).txt"));
        // The list has no height yet as the dialog opens, and a click aimed
        // at where a row is then would miss it.
        QTRY_VERIFY(list->height() >= row("a (1).txt")->height());
        clickItem(f.window, row("a (1).txt"));
        QTRY_COMPARE(replace(), QString("a (1)"));
        QTRY_VERIFY(asking());

        // With the extension, and without again, by a click on the checkbox.
        clickItem(f.window, extensionBox);
        QTRY_VERIFY(extensionBox->property("checked").toBool());
        QTRY_COMPARE(replace(), QString("a (1).txt"));
        QTRY_VERIFY(asking());
        QVERIFY(extensionBox->hasActiveFocus());
        clickItem(f.window, extensionBox);
        QTRY_VERIFY(!extensionBox->property("checked").toBool());
        QTRY_COMPARE(replace(), QString("a (1)"));
        QTRY_VERIFY(asking());
        QVERIFY(extensionBox->hasActiveFocus());

        // Escaped as a pattern, and plain again, by Space on the checkbox;
        // with the extension too.
        regexBox->forceActiveFocus();
        QTest::keyClick(f.window, Qt::Key_Space);
        QTRY_VERIFY(regexBox->property("checked").toBool());
        QTRY_COMPARE(replace(), QString("a \\(1\\)"));
        QTRY_VERIFY(asking());
        QVERIFY(regexBox->hasActiveFocus());
        clickItem(f.window, extensionBox);
        QTRY_COMPARE(replace(), QString("a \\(1\\)\\.txt"));
        QTRY_VERIFY(asking());
        clickItem(f.window, extensionBox);
        QTRY_COMPARE(replace(), QString("a \\(1\\)"));
        regexBox->forceActiveFocus();
        QTest::keyClick(f.window, Qt::Key_Space);
        QTRY_VERIFY(!regexBox->property("checked").toBool());
        QTRY_COMPARE(replace(), QString("a (1)"));
        QTRY_VERIFY(asking());
        QVERIFY(regexBox->hasActiveFocus());

        // Typed in, Replace stays as typed whatever is checked.
        findField->forceActiveFocus();
        QTest::keyClick(f.window, Qt::Key_End);
        typeText(f.window, "x");
        QTRY_COMPARE(replace(), QString("a (1)x"));
        clickItem(f.window, extensionBox);
        QTRY_VERIFY(extensionBox->property("checked").toBool());
        QCOMPARE(replace(), QString("a (1)x"));
        clickItem(f.window, regexBox);
        QTRY_VERIFY(regexBox->property("checked").toBool());
        QCOMPARE(replace(), QString("a (1)x"));
        clickItem(f.window, regexBox);
        QTRY_VERIFY(!regexBox->property("checked").toBool());
        QCOMPARE(replace(), QString("a (1)x"));

        // Closed after a click with the extension included: opened again,
        // Replace is empty and the checkbox off, with no name put back.
        clickItem(f.window, row("b.txt"));
        QTRY_COMPARE(replace(), QString("b.txt"));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
        open();
        QTRY_VERIFY(findField->hasActiveFocus());
        QCOMPARE(replace(), QString());
        QVERIFY(!extensionBox->property("checked").toBool());
        QTRY_COMPARE(summary->property("text").toString(), QString("Type what to replace."));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
        QCOMPARE(names(), before);
    }

    // Hovered, a row whose names are cut short shows both in full, the
    // current one over the new one, wrapped within the window; a row whose
    // names fit shows nothing. Hovering picks nothing and renames nothing.
    void batchRenameShowsNamesCutShortInFullOnHover()
    {
        QTest::failOnWarning(QRegularExpression("BatchRenameDialog"));
        QTemporaryDir dir;
        const QString longName = QString("Photos from the long summer by the sea ").repeated(5) + "1.txt";
        for (const QString &name : {QString("a.txt"), longName})
            write(dir.filePath(name), name.toUtf8());
        const auto names = [&] {
            QStringList names = QDir(dir.path()).entryList(QDir::Files);
            names.sort();
            return names;
        };
        const QStringList before = names();
        QCOMPARE(before.size(), 2);
        FolioWindowFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1000, 800), 2);
        QVERIFY(f.ready);
        QMetaObject::invokeMethod(f.pane, "focusView");
        QTRY_VERIFY(f.pane->property("fileKeys").toBool());
        QTest::keyClick(f.window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(f.backend->folder()->selectedCount(), 2);
        QTest::keyClick(f.window, Qt::Key_F2);
        QQuickItem *dialog = nullptr;
        QTRY_VERIFY((dialog = findVisibleItem(f.pane, [](QQuickItem *item) {
                         return item->metaObject()->indexOfProperty("applyProblem") >= 0;
                     })));
        QQuickItem *findField = f.window->activeFocusItem();
        QVERIFY(findField && dialog->isAncestorOf(findField));
        QQuickItem *list = findVisibleItem(dialog, [](QQuickItem *item) { return item->inherits("QQuickListView"); });
        QVERIFY(list);
        // A row by the name it's drawn with, its hover tip, and where the
        // pointer is over it.
        const auto row = [&](const QString &name) -> QQuickItem * {
            for (QQuickItem *row : list->property("contentItem").value<QQuickItem *>()->childItems())
                for (QQuickItem *item : row->findChildren<QQuickItem *>())
                    if (item->inherits("QQuickText") && row->isAncestorOf(item)
                        && item->property("text").toString() == name)
                        return row;
            return nullptr;
        };
        const auto tipOf = [](QQuickItem *row) -> QObject * {
            for (QObject *object : row->findChildren<QObject *>())
                if (object->inherits("QQuickToolTip"))
                    return object;
            return nullptr;
        };
        const auto areaOf = [](QQuickItem *row) -> QQuickItem * {
            for (QQuickItem *item : row->findChildren<QQuickItem *>())
                if (item->inherits("QQuickMouseArea"))
                    return item;
            return nullptr;
        };
        // Moved twice, as a move to where the pointer already is, left there
        // by an earlier test, goes unseen.
        const auto hover = [&](QQuickItem *item) {
            const QPoint at = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
            QTest::mouseMove(f.window, at + QPoint(1, 0));
            QTest::mouseMove(f.window, at);
        };
        QTRY_VERIFY(row(longName) && row("a.txt"));
        QQuickItem *longRow = row(longName), *shortRow = row("a.txt");
        QObject *longTip = tipOf(longRow), *shortTip = tipOf(shortRow);
        QVERIFY(longTip && shortTip && areaOf(shortRow));
        // At once, so that one that shouldn't show would have by now.
        shortTip->setProperty("delay", 0);
        const int current = list->property("currentIndex").toInt();

        hover(longRow);
        QTRY_VERIFY(longTip->property("visible").toBool());
        QCOMPARE(longTip->property("text").toString(), longName + "\n" + longName);
        // Wider than the window on one line, it wraps within it.
        auto *tipText = longTip->property("contentItem").value<QQuickItem *>();
        QVERIFY(tipText);
        QVERIFY(longTip->property("implicitWidth").toReal() > f.window->width());
        QTRY_VERIFY(tipText->property("lineCount").toInt() > 2);
        const QPointF tipLeft = tipText->mapToScene(QPointF(0, 0));
        QVERIFY(tipLeft.x() >= 0 && tipLeft.x() + tipText->width() <= f.window->width());
        QCOMPARE(list->property("currentIndex").toInt(), current);

        hover(shortRow);
        QTRY_VERIFY(areaOf(shortRow)->property("containsMouse").toBool());
        QTRY_VERIFY(!longTip->property("visible").toBool());
        QVERIFY(!shortTip->property("visible").toBool());
        QCOMPARE(list->property("currentIndex").toInt(), current);
        QVERIFY(findField->hasActiveFocus());
        QCOMPARE(findField->property("text").toString(), QString());
        QCOMPARE(names(), before);

        // The new name in full under the current one.
        typeText(f.window, "summer");
        QTest::keyClick(f.window, Qt::Key_Tab);
        typeText(f.window, "winter");
        hover(longRow);
        QTRY_VERIFY(longTip->property("visible").toBool());
        QTRY_COMPARE(longTip->property("text").toString(),
                     longName + "\n" + QString(longName).replace("summer", "winter"));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
        QCOMPARE(names(), before);
    }

    // Recents lists files from anywhere: several in two folders aren't
    // renamed together, which the dialog says as Rename… opens it.
    void batchRenameRefusesItemsFromSeveralFolders()
    {
        QTemporaryDir dir, data;
        const auto restore = dataHomeAt(data.path());
        QVERIFY(QDir(dir.path()).mkpath("one") && QDir(dir.path()).mkpath("two"));
        write(dir.filePath("one/a.txt"), "1");
        write(dir.filePath("two/a.txt"), "2");
        QVERIFY(FolderModel::recordRecent(dir.filePath("one/a.txt")));
        QVERIFY(FolderModel::recordRecent(dir.filePath("two/a.txt")));
        FolioWindowFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1000, 640), 2);
        QVERIFY(f.ready);
        f.backend->navigate(FolderModel::recentPath());
        QTRY_COMPARE(f.backend->folder()->count(), 2);
        QMetaObject::invokeMethod(f.pane, "focusView");
        QTRY_VERIFY(f.pane->property("keys").toBool());
        QTest::keyClick(f.window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(f.backend->folder()->selectedCount(), 2);

        QTest::keyClick(f.window, Qt::Key_Menu);
        QObject *menu = nullptr;
        QTRY_VERIFY([&] {
            for (QObject *child : f.pane->findChildren<QObject *>())
                if (child->metaObject()->indexOfProperty("forSelection") >= 0)
                    menu = child;
            return menu && menu->property("opened").toBool();
        }());
        QVERIFY(menu->property("forSelection").toBool());
        int rename = -1;
        for (int i = 0; i < menu->property("count").toInt(); ++i)
            if (QQuickItem *entry = menuItemAt(menu, i); entry && entry->property("text").toString() == "Rename…")
                rename = i;
        QVERIFY(rename >= 0);
        clickMenuItem(f.window, menu, rename);

        QQuickItem *dialog = nullptr;
        QTRY_VERIFY((dialog = findVisibleItem(f.pane, [](QQuickItem *item) {
                         return item->metaObject()->indexOfProperty("applyProblem") >= 0;
                     })));
        const QString refused = "These items aren't all in one folder.";
        QQuickItem *summary = findVisibleItem(dialog, [&](QQuickItem *item) {
            return item->inherits("QQuickText") && item->property("text").toString() == refused;
        });
        QVERIFY(summary);
        QCOMPARE(summary->property("color").value<QColor>(), f.theme.red());
        QQuickItem *renameButton = findVisibleItem(dialog, [](QQuickItem *item) {
            return item->inherits("QQuickAbstractButton") && item->property("text").toString() == "Rename";
        });
        QVERIFY(renameButton && !renameButton->isEnabled());

        // Typing doesn't change it, and Enter renames nothing.
        QTRY_VERIFY(f.window->activeFocusItem() && dialog->isAncestorOf(f.window->activeFocusItem()));
        typeText(f.window, "a");
        QTest::keyClick(f.window, Qt::Key_Return);
        QCoreApplication::processEvents();
        QCOMPARE(summary->property("text").toString(), refused);
        QVERIFY(dialog->isVisible());
        QVERIFY(QFileInfo::exists(dir.filePath("one/a.txt")) && QFileInfo::exists(dir.filePath("two/a.txt")));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("asking").toBool());
    }

    void textScaleLayoutControlsAndFileRow()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto configEnv = envGuard("XDG_CONFIG_HOME", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        const QString shellPath = dir.filePath("omarchy/shell.toml");
        write(shellPath, "[font]\nbase-size = 12\n");

        Theme theme(dir.filePath("theme"));
        theme.followSystemFont();
        QCOMPARE(theme.textScale(), 1.0);

        Translator translator(dir.filePath("language"), dir.path());
        FileOps fileOps;
        Backend backend(dir.path());

        QQmlEngine engine;
        QStringList warnings;
        QObject::connect(&engine, &QQmlEngine::warnings, [&](const QList<QQmlError> &list) {
            for (const QQmlError &w : list) {
                const QString msg = w.toString();
                if (!msg.contains(QStringLiteral("QML Settings:")))
                    warnings << msg;
            }
        });
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("backend", &backend);

        QQmlComponent comp(&engine);
        comp.setData(R"qml(
            import QtQuick
            import QtQuick.Controls
            import QtQuick.Layouts

            ApplicationWindow {
                id: win
                width: 900; height: 600; visible: true
                property bool settled: true
                property bool helpVisible: false
                property alias rowWidth: fileRow.width
                property var chooser: QtObject {
                    readonly property string mode: "save"
                    readonly property string name: "report.txt"
                    readonly property string acceptLabel: ""
                    readonly property var patterns: []
                    signal done()
                    function answer() { return [] }
                    function existing() { return [] }
                    function folders() { return [] }
                    function cancel() {}
                    function accept() {}
                }

                Column {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    spacing: 8

                    PlainButton { id: shortBtn; objectName: "shortBtn"; text: "OK" }
                    PlainButton { id: longBtn; objectName: "longBtn"; text: "Keep Both Files" }
                    PlainField { id: field; objectName: "field"; width: 320; text: "document.txt" }
                    FolioMenuItem { id: menuItem; objectName: "menuItem"; width: 240; text: "Rename…"; keys: "F2" }
                    FileRow {
                        id: fileRow
                        objectName: "fileRow"
                        width: 480
                        index: 0
                        name: "quarterly-financial-report-2026.txt"
                        path: "/tmp/quarterly-financial-report-2026.txt"
                        isDir: false
                        kind: "text"
                        mime: "text/plain"
                        extension: "TXT"
                        size: 1048576
                        modified: new Date(2026, 0, 15, 14, 30)
                        itemCount: 0
                        icon: ""
                        selected: false
                        depth: 0
                        expanded: false
                        detailed: true
                        tree: true
                    }
                }

                ChooserBar {
                    id: chooserBar
                    objectName: "chooserBar"
                    anchors.fill: parent
                    pane: null
                }
            }
        )qml", QUrl("qrc:/FolioUI/TextScaleControlsTest.qml"));
        QVERIFY2(comp.isReady(), qPrintable(comp.errorString()));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QCoreApplication::processEvents();

        auto *shortBtn = window->findChild<QQuickItem *>("shortBtn");
        auto *longBtn = window->findChild<QQuickItem *>("longBtn");
        auto *field = window->findChild<QQuickItem *>("field");
        auto *menuItem = window->findChild<QQuickItem *>("menuItem");
        auto *fileRow = window->findChild<QQuickItem *>("fileRow");
        auto *chooserBar = window->findChild<QQuickItem *>("chooserBar");
        QVERIFY(shortBtn && longBtn && field && menuItem && fileRow && chooserBar);

        auto textOf = [](QQuickItem *control) -> QQuickItem * {
            auto *content = control->property("contentItem").value<QQuickItem *>();
            return content && content->inherits("QQuickText") ? content : nullptr;
        };

        // 1. At textScale == 1.0, layout dimensions stay pixel-identical.
        QCOMPARE(shortBtn->implicitWidth(), 88.0);
        QCOMPARE(shortBtn->implicitHeight(), 36.0);
        QCOMPARE(field->implicitHeight(), 38.0);
        QCOMPARE(menuItem->implicitHeight(), 32.0);
        QCOMPARE(chooserBar->property("barHeight").toInt(), 60);
        QCOMPARE(fileRow->implicitHeight(), 32.0);

        root->setProperty("rowWidth", 379);
        QCoreApplication::processEvents();
        QCOMPARE(fileRow->property("showSize").toBool(), false);
        QCOMPARE(fileRow->property("showDate").toBool(), false);
        root->setProperty("rowWidth", 380);
        QCoreApplication::processEvents();
        QCOMPARE(fileRow->property("showSize").toBool(), true);
        QCOMPARE(fileRow->property("showDate").toBool(), false);
        root->setProperty("rowWidth", 479);
        QCoreApplication::processEvents();
        QCOMPARE(fileRow->property("showSize").toBool(), true);
        QCOMPARE(fileRow->property("showDate").toBool(), false);
        root->setProperty("rowWidth", 480);
        QCoreApplication::processEvents();
        QCOMPARE(fileRow->property("showSize").toBool(), true);
        QCOMPARE(fileRow->property("showDate").toBool(), true);

        // 2. Switch live to textScale == 1.5 (base-size = 18).
        const QString tmp = dir.filePath("shell.tmp");
        write(tmp, "[font]\nbase-size = 18\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 1.5, 2000);
        QCoreApplication::processEvents();

        // PlainButton expands both height and width so text never clips.
        QQuickItem *shortLabel = textOf(shortBtn);
        QQuickItem *longLabel = textOf(longBtn);
        QVERIFY(shortLabel && longLabel);
        QVERIFY2(shortBtn->implicitHeight() >= 54.0, qPrintable(QString("shortBtn implicitHeight=%1").arg(shortBtn->implicitHeight())));
        QVERIFY(shortBtn->height() >= shortBtn->implicitHeight());
        QVERIFY(shortBtn->height() >= shortLabel->implicitHeight() + 12.0 - 0.5);
        QVERIFY(shortBtn->width() >= shortLabel->implicitWidth() + 32.0 - 0.5);
        QVERIFY(longBtn->height() >= longBtn->implicitHeight());
        QVERIFY(longBtn->height() >= longLabel->implicitHeight() + 12.0 - 0.5);
        QVERIFY(longBtn->width() >= longLabel->implicitWidth() + 32.0 - 0.5);

        // PlainField and FolioMenuItem expand cleanly without clipping.
        QVERIFY(field->implicitHeight() >= 57.0);
        QVERIFY(field->height() >= field->implicitHeight());
        QVERIFY(menuItem->implicitHeight() >= 42.0);
        auto *menuContent = menuItem->property("contentItem").value<QQuickItem *>();
        QVERIFY(menuContent && menuItem->height() >= menuContent->implicitHeight());

        // FileRow scales its row height and column breakpoints (570 / 720) so
        // columns never overflow or crush the filename at 1.5x.
        QCOMPARE(fileRow->implicitHeight(), 48.0);
        auto verifyFileRowFits = [&](int w, bool expectSize, bool expectDate) {
            root->setProperty("rowWidth", w);
            QCoreApplication::processEvents();
            QCOMPARE(fileRow->property("showSize").toBool(), expectSize);
            QCOMPARE(fileRow->property("showDate").toBool(), expectDate);
            QQuickItem *rowLayout = nullptr;
            for (QQuickItem *child : fileRow->childItems()) {
                if (child->inherits("QQuickRowLayout")) {
                    rowLayout = child;
                    break;
                }
            }
            QVERIFY(rowLayout);
            QTRY_VERIFY2(
                [&] {
                    for (QQuickItem *col : rowLayout->childItems()) {
                        if (!col->isVisible())
                            continue;
                        const QPointF right = col->mapToItem(fileRow, QPointF(col->width(), col->height()));
                        if (right.x() > fileRow->width() + 0.5 || right.y() > fileRow->height() + 0.5)
                            return false;
                    }
                    return true;
                }(),
                qPrintable(QString("FileRow child overflows at width=%1 depth=%2").arg(w).arg(fileRow->property("depth").toInt())));
            for (QQuickItem *col : rowLayout->childItems()) {
                if (!col->isVisible())
                    continue;
                if (col->inherits("QQuickText")) {
                    QVERIFY2(fileRow->height() >= col->implicitHeight(),
                             qPrintable(QString("FileRow clips text: row=%1 text=%2").arg(fileRow->height()).arg(col->implicitHeight())));
                }
            }
        };
        verifyFileRowFits(480, false, false);
        verifyFileRowFits(569, false, false);
        verifyFileRowFits(570, true, false);
        verifyFileRowFits(719, true, false);
        verifyFileRowFits(720, true, true);

        // Deeply indented tree rows at 1.5x hide date until the indented minimum fits.
        fileRow->setProperty("depth", 8);
        QCoreApplication::processEvents();
        verifyFileRowFits(720, true, false);
        verifyFileRowFits(735, true, true);

        // At textScale == 0.75 (base-size = 9), fixed chrome + tree indentation +
        // 120 px minimum name width still prevent clipping at depth 0 and depth 4.
        write(tmp, "[font]\nbase-size = 9\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 0.75, 2000);
        QCoreApplication::processEvents();
        fileRow->setProperty("depth", 0);
        QCoreApplication::processEvents();
        verifyFileRowFits(285, true, false);
        verifyFileRowFits(360, true, false);
        verifyFileRowFits(363, true, true);
        fileRow->setProperty("depth", 4);
        QCoreApplication::processEvents();
        verifyFileRowFits(285, false, false);
        verifyFileRowFits(339, true, false);
        verifyFileRowFits(360, true, false);
        verifyFileRowFits(434, true, false);
        verifyFileRowFits(435, true, true);

        // Restore 1.5x for ChooserBar checks below.
        write(tmp, "[font]\nbase-size = 18\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 1.5, 2000);
        QCoreApplication::processEvents();

        // ChooserBar expands to match the top bar and holds its field and buttons without clipping.
        QVERIFY2(chooserBar->property("barHeight").toInt() >= 90,
                 qPrintable(QString("chooserBar height=%1").arg(chooserBar->property("barHeight").toInt())));
        QQuickItem *barRect = nullptr;
        for (QQuickItem *child : chooserBar->childItems()) {
            if (child->height() == chooserBar->property("barHeight").toReal() && child->width() == chooserBar->width()) {
                barRect = child;
                break;
            }
        }
        QVERIFY(barRect);
        QQuickItem *saveBtn = findVisibleItem(barRect, [](QQuickItem *it) {
            return it->inherits("QQuickAbstractButton") && it->property("text").toString() == "Save";
        });
        QQuickItem *nameField = findVisibleItem(barRect, [](QQuickItem *it) {
            return it->inherits("QQuickTextField");
        });
        QVERIFY(saveBtn && nameField);
        QQuickItem *saveLabel = textOf(saveBtn);
        QVERIFY(saveLabel && saveBtn->height() >= saveLabel->implicitHeight());
        const QPointF saveTopLeft = saveBtn->mapToItem(barRect, QPointF(0, 0));
        const QPointF fieldTopLeft = nameField->mapToItem(barRect, QPointF(0, 0));
        QVERIFY(saveTopLeft.y() >= -0.5 && saveTopLeft.y() + saveBtn->height() <= barRect->height() + 0.5);
        QVERIFY(fieldTopLeft.y() >= -0.5 && fieldTopLeft.y() + nameField->height() <= barRect->height() + 0.5);

        // 3. Switch live to textScale == 2.0 (base-size = 24): FileRow, PlainButton,
        // PlainField, and ChooserBar stay unclipped at the raised cap.
        write(tmp, "[font]\nbase-size = 24\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 2.0, 2000);
        QCoreApplication::processEvents();

        fileRow->setProperty("depth", 0);
        QCoreApplication::processEvents();
        verifyFileRowFits(760, true, false);
        verifyFileRowFits(960, true, true);
        QVERIFY2(chooserBar->property("barHeight").toInt() >= 120,
                 qPrintable(QString("chooserBar height at 2.0x=%1").arg(chooserBar->property("barHeight").toInt())));
        QVERIFY(saveBtn->height() >= saveLabel->implicitHeight());
        const QPointF saveTopLeft2 = saveBtn->mapToItem(barRect, QPointF(0, 0));
        const QPointF fieldTopLeft2 = nameField->mapToItem(barRect, QPointF(0, 0));
        QVERIFY(saveTopLeft2.y() >= -0.5 && saveTopLeft2.y() + saveBtn->height() <= barRect->height() + 0.5);
        QVERIFY(fieldTopLeft2.y() >= -0.5 && fieldTopLeft2.y() + nameField->height() <= barRect->height() + 0.5);

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
    }

    void textScaleLayoutBannersAndCheckboxes()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto configEnv = envGuard("XDG_CONFIG_HOME", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        const QString shellPath = dir.filePath("omarchy/shell.toml");
        write(shellPath, "[font]\nbase-size = 12\n");
        QVERIFY(QDir(dir.path()).mkpath("folder"));
        write(dir.filePath("folder/sample.txt"), "hello\n");

        Theme theme(dir.filePath("theme"));
        theme.followSystemFont();
        QCOMPARE(theme.textScale(), 1.0);

        Translator translator(dir.filePath("language"), dir.path());
        Backend backend(dir.path());
        backend.navigate(dir.filePath("folder"));
        QTRY_COMPARE(backend.folder()->count(), 1);

        QQmlEngine engine;
        QStringList warnings;
        QObject::connect(&engine, &QQmlEngine::warnings, [&](const QList<QQmlError> &list) {
            for (const QQmlError &w : list) {
                const QString msg = w.toString();
                if (!msg.contains(QStringLiteral("QML Settings:")))
                    warnings << msg;
            }
        });
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));

        // 1. FolderPane banners (message + Dismiss, busy + Cancel, Empty Trash bar)
        QQmlComponent paneComp(&engine);
        paneComp.setData(R"qml(
            import QtQuick
            import QtQuick.Controls

            ApplicationWindow {
                id: win
                width: 960; height: 640; visible: true
                property string viewMode: "list"
                property real zoom: 1
                property var activePane: pane
                property bool helpVisible: false
                property bool chooserTyping: false
                property bool chooserAsking: false
                property bool split: false

                FolderPane {
                    id: pane
                    objectName: "pane"
                    anchors.fill: parent
                    focus: true
                }
            }
        )qml", QUrl("qrc:/FolioUI/TextScalePaneTest.qml"));
        // Provide lightweight mock QObjects on the engine context so FolderPane can test
        // message banner, busy/Cancel banner, and Empty Trash bar deterministically.
        QQmlComponent mocksComp(&engine);
        mocksComp.setData(R"qml(
            import QtQuick
            QtObject {
                property QtObject fileOps: QtObject {
                    property string busy: ""
                    property real progress: -1
                    property bool trashFlag: true
                    property int cutCount: 0
                    property var clash: ({ name: "report.pdf", folder: "Documents", merge: false, others: 5 })
                    signal renamed(string from, string to)
                    signal done(string folder, string name)
                    signal failed(string message)
                    signal asked()
                    signal notice(string notice)
                    signal activateRequested()
                    signal releasing(string root)
                    signal drivesChanged()
                    signal jobFinished()
                    function inTrash() { return trashFlag }
                    function isCut() { return false }
                    function cancel() {}
                    function trashCount() { return 1 }
                    function emptyTrash() {}
                    function canDrop() { return false }
                    function answerClash() {}
                    function dropClash() {}
                }
                property QtObject places: QtObject {
                    property string home: "/"
                    property var devices: []
                    signal releasing(string root)
                    function refresh() {}
                    function renamed() {}
                    function leave() {}
                    function isPinned() { return false }
                }
                property QtObject plugins: QtObject {
                    property var views: ({})
                    function refresh() {}
                }
            }
        )qml", QUrl("qrc:/FolioUI/Mocks.qml"));
        QVERIFY2(mocksComp.isReady(), qPrintable(mocksComp.errorString()));
        std::unique_ptr<QObject> mocks(mocksComp.create());
        QVERIFY(mocks);
        QObject *mockFileOps = mocks->property("fileOps").value<QObject *>();
        QObject *mockPlaces = mocks->property("places").value<QObject *>();
        QObject *mockPlugins = mocks->property("plugins").value<QObject *>();
        QVERIFY(mockFileOps && mockPlaces && mockPlugins);
        engine.rootContext()->setContextProperty("fileOps", mockFileOps);
        engine.rootContext()->setContextProperty("places", mockPlaces);
        engine.rootContext()->setContextProperty("plugins", mockPlugins);

        QVERIFY2(paneComp.isReady(), qPrintable(paneComp.errorString()));
        std::unique_ptr<QObject> paneRoot(paneComp.create());
        QVERIFY2(paneRoot, qPrintable(paneComp.errorString()));
        auto *paneWin = qobject_cast<QQuickWindow *>(paneRoot.get());
        QVERIFY(paneWin);
        QVERIFY(QTest::qWaitForWindowExposed(paneWin));
        auto *pane = paneWin->findChild<QQuickItem *>("pane");
        QVERIFY(pane);

        // Show message banner + Empty Trash bar at textScale == 1.0.
        backend.showMessage("Permission denied while opening folder");
        QCoreApplication::processEvents();

        auto findButton = [&](QQuickItem *rootItem, const QString &text) {
            return findVisibleItem(rootItem, [&](QQuickItem *it) {
                return it->inherits("QQuickAbstractButton") && it->property("text").toString() == text;
            });
        };
        auto textOf = [](QQuickItem *control) -> QQuickItem * {
            auto *content = control->property("contentItem").value<QQuickItem *>();
            return content && content->inherits("QQuickText") ? content : nullptr;
        };

        QQuickItem *dismissBtn = findButton(pane, "Dismiss");
        QQuickItem *emptyTrashBtn = findButton(pane, "Empty Trash");
        QVERIFY(dismissBtn && emptyTrashBtn);
        QQuickItem *statusBanner = dismissBtn->parentItem()->parentItem();
        QQuickItem *trashBanner = emptyTrashBtn->parentItem();
        QVERIFY(statusBanner && trashBanner);
        QCOMPARE(statusBanner->height(), 40.0);
        QCOMPARE(trashBanner->height(), 48.0);
        QQuickItem *progressBar = statusBanner->findChild<QQuickItem *>("progressBar");
        QQuickItem *progressFill = statusBanner->findChild<QQuickItem *>("progressFill");
        QQuickItem *indeterminateFill = statusBanner->findChild<QQuickItem *>("indeterminateFill");
        QVERIFY(progressBar && progressFill && indeterminateFill);
        QVERIFY(!progressBar->isVisible());

        // Switch to busy + Cancel banner at textScale == 1.0: indeterminate bar shows while progress < 0.
        backend.dismissMessage();
        mockFileOps->setProperty("busy", QStringLiteral("Copying 42 files…"));
        backend.showNotice(QStringLiteral("Copying 42 files…"));
        QCoreApplication::processEvents();
        QQuickItem *cancelBtn = findButton(pane, "Cancel");
        QVERIFY(cancelBtn);
        QCOMPARE(cancelBtn->height(), 28.0);
        QVERIFY(progressBar->isVisible());
        QVERIFY(indeterminateFill->isVisible());
        QVERIFY(!progressFill->isVisible());

        // Determinate progress switches from indeterminate sweep to filled width.
        mockFileOps->setProperty("progress", 0.5);
        QCoreApplication::processEvents();
        QVERIFY(progressFill->isVisible());
        QVERIFY(!indeterminateFill->isVisible());
        QTRY_VERIFY(qAbs(progressFill->width() - std::round(progressBar->width() * 0.5)) <= 1.0);

        // Switch live to textScale == 1.5 (base-size = 18).
        const QString tmp = dir.filePath("shell.tmp");
        write(tmp, "[font]\nbase-size = 18\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 1.5, 2000);
        QCoreApplication::processEvents();

        // Busy banner & Cancel button expand cleanly without clipping at 1.5x.
        QQuickItem *cancelLabel = textOf(cancelBtn);
        QVERIFY(cancelLabel);
        QVERIFY2(cancelBtn->height() >= 42.0, qPrintable(QString("cancelBtn height=%1").arg(cancelBtn->height())));
        QVERIFY(cancelBtn->height() >= cancelLabel->implicitHeight());
        QVERIFY2(statusBanner->height() >= 60.0, qPrintable(QString("statusBanner height=%1").arg(statusBanner->height())));
        const QPointF cancelPos = cancelBtn->mapToItem(statusBanner, QPointF(0, 0));
        QVERIFY(cancelPos.y() >= -0.5 && cancelPos.y() + cancelBtn->height() <= progressBar->y() + 0.5);

        // Message banner & Dismiss IconButton (54px at 1.5x) fit inside statusBanner, and progressBar hides.
        backend.showMessage("Permission denied while opening folder");
        QCoreApplication::processEvents();
        QVERIFY(!progressBar->isVisible());
        dismissBtn = findButton(pane, "Dismiss");
        QVERIFY(dismissBtn);
        QQuickItem *bannerText = findVisibleItem(statusBanner, [](QQuickItem *it) {
            return it->inherits("QQuickText") && it->property("text").toString().contains("Permission denied");
        });
        QVERIFY(bannerText);
        QVERIFY(statusBanner->height() >= dismissBtn->height());
        QVERIFY(statusBanner->height() >= bannerText->implicitHeight());
        const QPointF dismissPos = dismissBtn->mapToItem(statusBanner, QPointF(0, 0));
        QVERIFY(dismissPos.y() >= -0.5 && dismissPos.y() + dismissBtn->height() <= statusBanner->height() + 0.5);

        // Empty Trash bar expands to hold the scaled PlainButton without clipping.
        QQuickItem *emptyLabel = textOf(emptyTrashBtn);
        QVERIFY(emptyLabel);
        QVERIFY(emptyTrashBtn->height() >= 54.0);
        QVERIFY(emptyTrashBtn->height() >= emptyLabel->implicitHeight());
        QVERIFY(trashBanner->height() >= 72.0);
        const QPointF emptyPos = emptyTrashBtn->mapToItem(trashBanner, QPointF(0, 0));
        QVERIFY(emptyPos.y() >= -0.5 && emptyPos.y() + emptyTrashBtn->height() <= trashBanner->height() + 0.5);

        // 2. ClashDialog & MountPrompt checkboxes at 1.5x: box scales to contain Glyph, text never overflows card.
        QQmlComponent dialogsComp(&engine);
        dialogsComp.setData(R"qml(
            import QtQuick
            Window {
                width: 960; height: 640; visible: true
                ClashDialog {
                    id: clashDialog
                    objectName: "clashDialog"
                    anchors.fill: parent
                }
            }
        )qml", QUrl("qrc:/FolioUI/TextScaleClashTest.qml"));
        QVERIFY2(dialogsComp.isReady(), qPrintable(dialogsComp.errorString()));
        std::unique_ptr<QObject> dialogRoot(dialogsComp.create());
        QVERIFY2(dialogRoot, qPrintable(dialogsComp.errorString()));
        auto *dialogWin = qobject_cast<QQuickWindow *>(dialogRoot.get());
        QVERIFY(dialogWin);
        QVERIFY(QTest::qWaitForWindowExposed(dialogWin));
        QCoreApplication::processEvents();

        auto *clashDialog = dialogWin->findChild<QQuickItem *>("clashDialog");
        QVERIFY(clashDialog);
        QQuickItem *forAll = findChildProp(clashDialog, "checkable", "true", true);
        QVERIFY(forAll);
        forAll->setProperty("checked", true);
        QCoreApplication::processEvents();

        auto *row = forAll->property("contentItem").value<QQuickItem *>();
        QVERIFY(row);
        QQuickItem *checkBox = nullptr;
        QQuickItem *checkGlyph = nullptr;
        QQuickItem *checkLabel = nullptr;
        for (QQuickItem *child : row->childItems()) {
            if (child->inherits("QQuickText"))
                checkLabel = child;
            else if (child->inherits("QQuickRectangle")) {
                checkBox = child;
                for (QQuickItem *g : child->childItems())
                    checkGlyph = g;
            }
        }
        QVERIFY(checkBox && checkGlyph && checkLabel);
        QCOMPARE(checkBox->width(), 27.0);
        QCOMPARE(checkBox->height(), 27.0);
        QVERIFY2(checkBox->width() >= checkGlyph->implicitWidth() && checkBox->height() >= checkGlyph->implicitHeight(),
                 qPrintable(QString("checkbox %1x%2 clips glyph %3x%4")
                                .arg(checkBox->width()).arg(checkBox->height())
                                .arg(checkGlyph->implicitWidth()).arg(checkGlyph->implicitHeight())));
        QVERIFY(forAll->height() >= checkBox->height());
        QVERIFY(forAll->height() >= checkLabel->implicitHeight());
        // Label stays inside the dialog card horizontally (no right-edge overflow).
        QQuickItem *card = clashDialog->findChild<QQuickItem *>("dialogCard");
        QVERIFY(card);
        const QPointF labelRight = checkLabel->mapToItem(card, QPointF(checkLabel->width(), 0));
        QVERIFY2(labelRight.x() <= card->width() + 0.5,
                 qPrintable(QString("checkbox label overflows dialog card: right=%1 card=%2").arg(labelRight.x()).arg(card->width())));

        // MountPrompt checkbox at 1.5x (same check on rememberBox), plus narrow
        // pane wrapping and short chooser viewport clamping/scrolling.
        QQmlContext mountCtx(engine.rootContext());
        QQmlComponent mockMounterComp(&engine);
        mockMounterComp.setData(R"qml(
            import QtQuick
            QtObject {
                property QtObject mounter: QtObject {
                    property bool asking: true
                    property string prompt: "Enter password for server"
                    property string user: "alice"
                    property string domain: ""
                    property bool needsDomain: false
                    property bool canRemember: true
                    property bool guestAllowed: true
                    property var choices: []
                    function cancel() {}
                    function providePassword() {}
                    function connectAsGuest() {}
                    function choose() {}
                }
            }
        )qml", QUrl("qrc:/FolioUI/MockMounter.qml"));
        std::unique_ptr<QObject> mockMountBackend(mockMounterComp.create());
        QVERIFY(mockMountBackend);
        QObject *mockMounter = mockMountBackend->property("mounter").value<QObject *>();
        QVERIFY(mockMounter);
        mountCtx.setContextProperty("backend", mockMountBackend.get());
        QQmlComponent mountWinComp(&engine);
        mountWinComp.setData(R"qml(
            import QtQuick
            Window {
                width: 960; height: 640; visible: true
                MountPrompt {
                    id: mountPrompt
                    objectName: "mountPrompt"
                    anchors.fill: parent
                }
            }
        )qml", QUrl("qrc:/FolioUI/TextScaleMountWin.qml"));
        QVERIFY2(mountWinComp.isReady(), qPrintable(mountWinComp.errorString()));
        std::unique_ptr<QObject> mountRoot(mountWinComp.create(&mountCtx));
        QVERIFY2(mountRoot, qPrintable(mountWinComp.errorString()));
        auto *mountWin = qobject_cast<QQuickWindow *>(mountRoot.get());
        QVERIFY(mountWin);
        QVERIFY(QTest::qWaitForWindowExposed(mountWin));
        QCoreApplication::processEvents();

        auto *mountPrompt = mountWin->findChild<QQuickItem *>("mountPrompt");
        QVERIFY(mountPrompt);
        QQuickItem *rememberBox = findChildProp(mountPrompt, "checkable", "true", true);
        QVERIFY(rememberBox);
        rememberBox->setProperty("checked", true);
        QCoreApplication::processEvents();
        auto *rememberRow = rememberBox->property("contentItem").value<QQuickItem *>();
        QVERIFY(rememberRow);
        QQuickItem *rememberRect = nullptr;
        QQuickItem *rememberGlyph = nullptr;
        QQuickItem *rememberLabel = nullptr;
        for (QQuickItem *child : rememberRow->childItems()) {
            if (child->inherits("QQuickText"))
                rememberLabel = child;
            else if (child->inherits("QQuickRectangle")) {
                rememberRect = child;
                for (QQuickItem *g : child->childItems())
                    rememberGlyph = g;
            }
        }
        QVERIFY(rememberRect && rememberGlyph && rememberLabel);
        QCOMPARE(rememberRect->width(), 27.0);
        QCOMPARE(rememberRect->height(), 27.0);
        QVERIFY(rememberRect->width() >= rememberGlyph->implicitWidth());
        QVERIFY(rememberRect->height() >= rememberGlyph->implicitHeight());
        QVERIFY(rememberBox->height() >= rememberRect->height());
        QVERIFY(rememberBox->height() >= rememberLabel->implicitHeight());
        QQuickItem *mountCard = mountPrompt->findChild<QQuickItem *>("dialogCard");
        QVERIFY(mountCard);
        const QPointF remRight = rememberLabel->mapToItem(mountCard, QPointF(rememberLabel->width(), 0));
        QVERIFY(remRight.x() <= mountCard->width() + 0.5);

        // Narrow pane (434 px, matching a 720 px window minus 1.5x sidebar):
        // all three MountPrompt buttons wrap cleanly and stay inside the card.
        mountWin->resize(434, 640);
        QTRY_COMPARE(mountPrompt->width(), 434.0);
        QCoreApplication::processEvents();
        for (const QString &btnText : {QStringLiteral("Cancel"), QStringLiteral("Connect as Guest"), QStringLiteral("Connect")}) {
            QQuickItem *btn = findButton(mountPrompt, btnText);
            QVERIFY2(btn, qPrintable("Missing MountPrompt button: " + btnText));
            const QPointF tl = btn->mapToItem(mountCard, QPointF(0, 0));
            const QPointF br = btn->mapToItem(mountCard, QPointF(btn->width(), btn->height()));
            QVERIFY2(tl.x() >= -0.5 && br.x() <= mountCard->width() + 0.5,
                     qPrintable(QString("MountPrompt button '%1' overflows card horizontally: [%2, %3] vs %4")
                                    .arg(btnText).arg(tl.x()).arg(br.x()).arg(mountCard->width())));
        }

        // Short chooser pane (370 px, matching a 460 px window minus 90 px ChooserBar)
        // with domain field enabled: FolioDialog clamps its card height inside the
        // viewport and scrolls its body cleanly without clipping off-screen.
        mockMounter->setProperty("needsDomain", true);
        mountWin->resize(434, 370);
        QTRY_COMPARE(mountPrompt->height(), 370.0);
        QCoreApplication::processEvents();
        QVERIFY2(mountCard->y() >= 0.0 && mountCard->y() + mountCard->height() <= mountPrompt->height() + 0.5,
                 qPrintable(QString("FolioDialog card overflows short viewport: y=%1 h=%2 pane=%3")
                                .arg(mountCard->y()).arg(mountCard->height()).arg(mountPrompt->height())));
        QQuickItem *dialogFlick = findVisibleItem(mountCard, [](QQuickItem *it) {
            return it->inherits("QQuickFlickable");
        });
        QVERIFY(dialogFlick);
        QVERIFY(dialogFlick->clip());
        QVERIFY(dialogFlick->property("contentHeight").toReal() > dialogFlick->height());
        QVERIFY(dialogFlick->property("interactive").toBool());

        // Programmatic focus on a control scrolled below the fold reveals it inside dialogFlick.
        dialogFlick->setProperty("contentY", 0.0);
        QQuickItem *connectBtn = findButton(mountPrompt, QStringLiteral("Connect"));
        QVERIFY(connectBtn);
        connectBtn->forceActiveFocus();
        QTRY_VERIFY2(dialogFlick->property("contentY").toReal() > 0.0,
                     "Programmatic focus on Connect button should scroll FolioDialog Flickable");
        QTRY_VERIFY2([&] {
            const QPointF tl = connectBtn->mapToItem(dialogFlick, QPointF(0, 0));
            return tl.y() >= -0.5 && tl.y() + connectBtn->height() <= dialogFlick->height() + 0.5;
        }(), "Programmatically focused Connect button should be revealed within dialogFlick");

        // Resizing an open dialog shorter while a bottom button already has focus
        // keeps that focused button visible without moving focus.
        mountWin->resize(434, 680);
        QTRY_COMPARE(mountPrompt->height(), 680.0);
        QTRY_COMPARE(dialogFlick->property("contentY").toReal(), 0.0);
        QVERIFY(connectBtn->hasActiveFocus());
        mountWin->resize(434, 340);
        QTRY_COMPARE(mountPrompt->height(), 340.0);
        QVERIFY(connectBtn->hasActiveFocus());
        QTRY_VERIFY2(dialogFlick->property("contentY").toReal() > 0.0,
                     "Shrinking dialog while Connect has focus should scroll it into view");
        QTRY_VERIFY2([&] {
            const QPointF tl = connectBtn->mapToItem(dialogFlick, QPointF(0, 0));
            return tl.y() >= -0.5 && tl.y() + connectBtn->height() <= dialogFlick->height() + 0.5;
        }(), "Focused Connect button should stay visible inside dialogFlick after shrinking window");

        // Narrow split pane (216 px wide at 1.5x): even a wide button like
        // "Connect as Guest" caps its width to the action row and wraps cleanly.
        mountWin->resize(216, 370);
        QTRY_COMPARE(mountPrompt->width(), 216.0);
        QCoreApplication::processEvents();
        QQuickItem *guestBtn = findButton(mountPrompt, QStringLiteral("Connect as Guest"));
        QVERIFY(guestBtn);
        QQuickItem *guestLabel = textOf(guestBtn);
        QVERIFY(guestLabel);
        QTRY_VERIFY2([&] {
            const QPointF tl = guestBtn->mapToItem(mountCard, QPointF(0, 0));
            const QPointF br = guestBtn->mapToItem(mountCard, QPointF(guestBtn->width(), guestBtn->height()));
            return tl.x() >= -0.5 && br.x() <= mountCard->width() + 0.5
                   && guestBtn->height() >= guestLabel->implicitHeight();
        }(), "Connect as Guest button should cap width and wrap cleanly in a 216 px split pane");

        // ConfirmDialog, RenameDialog, BatchRenameDialog and FormatDialog in a
        // narrow 216 px split pane at 1.5x wrap their buttons inside
        // dialogCard, and a reused ConfirmDialog resets scroll position when
        // reopened.
        QQmlComponent narrowDialogsComp(&engine);
        narrowDialogsComp.setData(R"qml(
            import QtQuick
            Window {
                id: win
                width: 216; height: 370; visible: true
                ConfirmDialog { id: confirmDlg; objectName: "confirmDlg"; anchors.fill: parent }
                RenameDialog { id: renameDlg; objectName: "renameDlg"; anchors.fill: parent }
                BatchRenameDialog { id: batchDlg; objectName: "batchDlg"; anchors.fill: parent }
                FormatDialog { id: formatDlg; objectName: "formatDlg"; anchors.fill: parent }
            }
        )qml", QUrl("qrc:/FolioUI/TextScaleNarrowDialogsTest.qml"));
        // Add formatChoices/extensionStart mocks on mockFileOps via a child context.
        QQmlContext narrowCtx(engine.rootContext());
        QQmlComponent narrowFileOpsComp(&engine);
        narrowFileOpsComp.setData(R"qml(
            import QtQuick
            QtObject {
                function extensionStart(name) { return name.lastIndexOf(".") }
                function formatChoices() {
                    return [
                        { type: "exfat", name: "exFAT", detail: "Works everywhere", labelLimit: 11 },
                        { type: "ext4", name: "ext4", detail: "Linux", labelLimit: 16 }
                    ]
                }
                function rename() { return "" }
                function renamePreview() {
                    return { count: 2, problem: "", empty: false,
                             names: [{ from: "a 1.txt", to: "x-1.txt" }, { from: "a 2.txt", to: "x-2.txt" }] }
                }
                function renameAll() { return "" }
                function suggestNewFolderName() { return "Untitled Folder" }
                function createFolder() { return "" }
                function format() {}
            }
        )qml", QUrl("qrc:/FolioUI/NarrowFileOpsMock.qml"));
        std::unique_ptr<QObject> narrowFileOps(narrowFileOpsComp.create());
        QVERIFY(narrowFileOps);
        narrowCtx.setContextProperty("fileOps", narrowFileOps.get());
        QVERIFY2(narrowDialogsComp.isReady(), qPrintable(narrowDialogsComp.errorString()));
        std::unique_ptr<QObject> narrowRoot(narrowDialogsComp.create(&narrowCtx));
        QVERIFY2(narrowRoot, qPrintable(narrowDialogsComp.errorString()));
        auto *narrowWin = qobject_cast<QQuickWindow *>(narrowRoot.get());
        QVERIFY(narrowWin);
        QVERIFY(QTest::qWaitForWindowExposed(narrowWin));

        auto verifyDialogButtonsFit = [&](QQuickItem *dlg, const QStringList &btnNames) {
            QQuickItem *dlgCard = dlg->findChild<QQuickItem *>("dialogCard");
            QVERIFY(dlgCard);
            for (const QString &name : btnNames) {
                QQuickItem *btn = findButton(dlg, name);
                QVERIFY2(btn, qPrintable("Missing button: " + name));
                QQuickItem *lbl = textOf(btn);
                QVERIFY(lbl);
                QTRY_VERIFY2([&] {
                    const QPointF tl = btn->mapToItem(dlgCard, QPointF(0, 0));
                    const QPointF br = btn->mapToItem(dlgCard, QPointF(btn->width(), btn->height()));
                    return tl.x() >= -0.5 && br.x() <= dlgCard->width() + 0.5
                           && btn->height() >= lbl->implicitHeight();
                }(), qPrintable(QString("Button '%1' overflows narrow 216 px dialog card").arg(name)));
            }
        };

        auto *confirmDlg = narrowWin->findChild<QQuickItem *>("confirmDlg");
        auto *renameDlg = narrowWin->findChild<QQuickItem *>("renameDlg");
        auto *batchDlg = narrowWin->findChild<QQuickItem *>("batchDlg");
        auto *formatDlg = narrowWin->findChild<QQuickItem *>("formatDlg");
        QVERIFY(confirmDlg && renameDlg && batchDlg && formatDlg);

        // ConfirmDialog with a long message + scroll reset on reuse.
        const QString longBody = QStringLiteral("Deleting this archive permanently removes every file inside it. ").repeated(6);
        QMetaObject::invokeMethod(confirmDlg, "ask",
                                  Q_ARG(QVariant, QStringLiteral("Delete for good?")),
                                  Q_ARG(QVariant, longBody),
                                  Q_ARG(QVariant, QStringLiteral("Empty Trash")),
                                  Q_ARG(QVariant, QVariant()),
                                  Q_ARG(QVariant, false));
        QCoreApplication::processEvents();
        verifyDialogButtonsFit(confirmDlg, {QStringLiteral("Cancel"), QStringLiteral("Empty Trash")});
        QQuickItem *confirmCard = confirmDlg->findChild<QQuickItem *>("dialogCard");
        QQuickItem *confirmFlick = findVisibleItem(confirmCard, [](QQuickItem *it) {
            return it->inherits("QQuickFlickable");
        });
        QVERIFY(confirmFlick);
        QTRY_VERIFY(confirmFlick->property("contentHeight").toReal() > confirmFlick->height());
        confirmFlick->setProperty("contentY", 60.0);
        QCOMPARE(confirmFlick->property("contentY").toReal(), 60.0);
        QMetaObject::invokeMethod(confirmDlg, "close");
        QCoreApplication::processEvents();
        // Reopen with a short prompt: contentY must reset to 0 after layout settles.
        QMetaObject::invokeMethod(confirmDlg, "ask",
                                  Q_ARG(QVariant, QStringLiteral("Delete?")),
                                  Q_ARG(QVariant, QStringLiteral("Short body.")),
                                  Q_ARG(QVariant, QStringLiteral("Delete")),
                                  Q_ARG(QVariant, QVariant()),
                                  Q_ARG(QVariant, false));
        QTRY_COMPARE(confirmFlick->property("contentY").toReal(), 0.0);
        QMetaObject::invokeMethod(confirmDlg, "close");

        // RenameDialog in 216 px split pane (both rename and new-folder modes).
        const QVariantMap renameTarget{{"path", "/tmp/report.txt"}, {"isDir", false}};
        QMetaObject::invokeMethod(renameDlg, "open", Q_ARG(QVariant, renameTarget));
        QCoreApplication::processEvents();
        verifyDialogButtonsFit(renameDlg, {QStringLiteral("Cancel"), QStringLiteral("Rename")});
        QMetaObject::invokeMethod(renameDlg, "close");

        QMetaObject::invokeMethod(renameDlg, "openNewFolder", Q_ARG(QVariant, QStringLiteral("/tmp")));
        QCoreApplication::processEvents();
        verifyDialogButtonsFit(renameDlg, {QStringLiteral("Cancel"), QStringLiteral("New Folder")});
        QMetaObject::invokeMethod(renameDlg, "close");

        // BatchRenameDialog in 216 px split pane, with the pattern's hint
        // showing: the card scrolls, and Tab from the checkboxes brings the
        // list of names into sight.
        QMetaObject::invokeMethod(batchDlg, "open", Q_ARG(QVariant, QStringList({"/tmp/a 1.txt", "/tmp/a 2.txt"})));
        QQuickItem *regexBox = findButton(batchDlg, QStringLiteral("Regex"));
        QVERIFY(regexBox);
        regexBox->setProperty("checked", true);
        QCoreApplication::processEvents();
        QVERIFY(findVisibleItem(batchDlg, [](QQuickItem *it) {
            return it->inherits("QQuickText") && it->property("text").toString().startsWith("Perl-style pattern (PCRE2).");
        }));
        // Both checkboxes and their labels inside the card, the second
        // under the first rather than cut off.
        QQuickItem *extensionBox = findButton(batchDlg, QStringLiteral("Include extension"));
        QQuickItem *batchCard = batchDlg->findChild<QQuickItem *>("dialogCard");
        QVERIFY(extensionBox && batchCard);
        const auto fits = [&](QQuickItem *box) {
            QQuickItem *label = nullptr;
            for (QQuickItem *child : box->property("contentItem").value<QQuickItem *>()->childItems())
                if (child->inherits("QQuickText"))
                    label = child;
            if (!label)
                return false;
            const QPointF boxLeft = box->mapToItem(batchCard, QPointF(0, 0));
            const QPointF labelRight = label->mapToItem(batchCard, QPointF(label->width(), 0));
            return boxLeft.x() >= -0.5 && boxLeft.x() + box->width() <= batchCard->width() + 0.5
                   && labelRight.x() <= batchCard->width() + 0.5 && box->height() + 0.5 >= label->implicitHeight();
        };
        for (QQuickItem *box : {extensionBox, regexBox})
            QTRY_VERIFY2(fits(box), qPrintable(QString("'%1' overflows the narrow batch rename card")
                                                   .arg(box->property("text").toString())));
        QVERIFY(regexBox->mapToItem(batchCard, QPointF(0, 0)).y()
                >= extensionBox->mapToItem(batchCard, QPointF(0, 0)).y() + extensionBox->height());
        QQuickItem *namesList = findVisibleItem(batchDlg, [](QQuickItem *it) { return it->inherits("QQuickListView"); });
        QVERIFY(namesList);
        QCOMPARE(namesList->property("count").toInt(), 2);
        QQuickItem *batchFlick = findVisibleItem(batchDlg->findChild<QQuickItem *>("dialogCard"), [](QQuickItem *it) {
            return it->inherits("QQuickFlickable") && !it->inherits("QQuickListView");
        });
        QVERIFY(batchFlick);
        QTRY_VERIFY(batchFlick->property("contentHeight").toReal() > batchFlick->height());
        // The row the list has current, as the card shows it: the one the
        // card reveals once the list has the keyboard.
        const auto currentInSight = [&] {
            auto *current = namesList->property("currentItem").value<QQuickItem *>();
            if (!current)
                return false;
            const QPointF tl = current->mapToItem(batchFlick, QPointF(0, 0));
            return tl.y() >= -0.5 && tl.y() + current->height() <= batchFlick->height() + 0.5;
        };
        narrowWin->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(narrowWin));
        regexBox->forceActiveFocus();
        QCoreApplication::processEvents();
        batchFlick->setProperty("contentY", 0.0);
        QVERIFY(namesList->property("currentItem").value<QQuickItem *>());
        QVERIFY(!currentInSight());
        QTest::keyClick(narrowWin, Qt::Key_Tab);
        QTRY_VERIFY(namesList->hasActiveFocus());
        QTRY_VERIFY2(currentInSight(), "Tab should reveal the list's current row inside the scrolled card");
        verifyDialogButtonsFit(batchDlg, {QStringLiteral("Cancel"), QStringLiteral("Rename")});
        QMetaObject::invokeMethod(batchDlg, "close");

        // FormatDialog in 216 px split pane.
        const QVariantMap formatTarget{{"id", "usb0"}, {"label", "MYDRIVE"}, {"title", "USB Flash Drive (64 GB)"}};
        QMetaObject::invokeMethod(formatDlg, "open", Q_ARG(QVariant, formatTarget));
        QCoreApplication::processEvents();
        verifyDialogButtonsFit(formatDlg, {QStringLiteral("Cancel"), QStringLiteral("Format")});
        QMetaObject::invokeMethod(formatDlg, "close");

        // 3. PreviewWindow header bar at 1.5x and 2.0x holds its 2-line title/summary
        // and IconButtons without vertical clipping or horizontal overlap (even at minimumWidth).
        write(dir.filePath("folder/second.txt"), "second");
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        Previewer previewer;
        previewer.start(dir.filePath("folder/sample.txt"), false, "name");
        QTRY_COMPARE(previewer.count(), 2);
        QmlTestHost previewHost(&thumbnails, false);
        previewHost.setContextProperty("translator", &translator);
        previewHost.setContextProperty("theme", &theme);
        previewHost.setContextProperty("previewer", &previewer);
        QVERIFY2(previewHost.loadUrl(QUrl("qrc:/FolioUI/PreviewWindow.qml")), qPrintable(previewHost.lastError));
        QQuickWindow *previewWin = previewHost.window;
        QVERIFY(previewWin);
        QQuickItem *openBtn = previewWin->findChild<QQuickItem *>("openButton");
        QVERIFY(openBtn);
        QQuickItem *headerBar = openBtn->parentItem()->parentItem();
        QVERIFY(headerBar);
        QVERIFY2(headerBar->height() >= 90.0, qPrintable(QString("PreviewWindow header height=%1").arg(headerBar->height())));
        QVERIFY(headerBar->height() >= openBtn->height());
        QQuickItem *headerRow = openBtn->parentItem();
        QVERIFY(headerBar->height() >= headerRow->implicitHeight());

        write(tmp, "[font]\nbase-size = 24\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 2.0, 2000);
        previewWin->resize(previewWin->minimumWidth(), previewWin->minimumHeight());
        QTRY_COMPARE(headerBar->width(), qreal(previewWin->minimumWidth()));
        QCoreApplication::processEvents();
        QVERIFY2(headerBar->height() >= 120.0, qPrintable(QString("PreviewWindow header height at 2.0x=%1").arg(headerBar->height())));
        QVERIFY(headerBar->height() >= openBtn->height());
        QVERIFY(headerBar->height() >= headerRow->implicitHeight());
        QList<QQuickItem *> visibleChildren;
        for (QQuickItem *child : headerRow->childItems())
            if (child->isVisible() && child->width() > 0)
                visibleChildren << child;
        std::sort(visibleChildren.begin(), visibleChildren.end(),
                  [](QQuickItem *a, QQuickItem *b) { return a->x() < b->x(); });
        // Title column stays visible with positive width alongside the 4 action buttons.
        QVERIFY(visibleChildren.size() >= 5);
        QVERIFY(headerRow->childItems().first()->width() > 0);
        for (int i = 0; i < visibleChildren.size(); ++i) {
            const QQuickItem *item = visibleChildren.at(i);
            const QPointF tl = item->mapToItem(headerBar, QPointF(0, 0));
            const QPointF br = item->mapToItem(headerBar, QPointF(item->width(), item->height()));
            QVERIFY2(tl.x() >= -0.5 && br.x() <= headerBar->width() + 0.5,
                     qPrintable(QString("header child %1 overflows width %2").arg(i).arg(headerBar->width())));
            if (i > 0) {
                const QQuickItem *prev = visibleChildren.at(i - 1);
                QVERIFY2(prev->x() + prev->width() <= item->x() + 0.5,
                         qPrintable(QString("header children %1 and %2 overlap").arg(i - 1).arg(i)));
            }
        }

        warnings << previewHost.warnings;
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
    }

    // M9: Dynamic ConfirmDialog, FolioToolTip, and FolioText (including MediaPreview) use
    //     Text.PlainText; ChooserBar reports SaveFiles folder clashes via showMessage (not showNotice).
    void plainTextOnDynamicDialogsTooltipsAndChooserErrorBanner()
    {
        QTemporaryDir home;
        QVERIFY(QDir(home.path()).mkdir("Docs"));
        write(home.filePath("note.txt"), "x");

        // 1. ConfirmDialog, FolioToolTip, FolioText, and MediaPreview all render dynamic text as PlainText.
        {
            Theme theme(home.filePath("theme"));
            Translator translator(home.filePath("language"), home.path());
            QQmlEngine engine;
            engine.rootContext()->setContextProperty("theme", &theme);
            engine.rootContext()->setContextProperty("translator", &translator);

            QQmlComponent component(&engine);
            component.setData(R"(
                import QtQuick
                Window {
                    width: 640; height: 480; visible: true
                    ConfirmDialog {
                        id: confirm
                        objectName: "confirm"
                        anchors.fill: parent
                    }
                    FolioToolTip {
                        id: tip
                        objectName: "tip"
                        text: "<b>tip</b> & more"
                    }
                    FolioText {
                        id: label
                        objectName: "plainLabel"
                        text: "<i>dynamic</i>"
                    }
                }
            )", QUrl::fromLocalFile(sourceFolder() + "/PlainTextDialogsTest.qml"));
            QVERIFY2(component.isReady(), qPrintable(component.errorString()));
            std::unique_ptr<QObject> root(component.create());
            QVERIFY(root);
            auto *window = qobject_cast<QQuickWindow *>(root.get());
            QVERIFY(window);
            QVERIFY(QTest::qWaitForWindowExposed(window));

            auto *confirm = window->findChild<QQuickItem *>("confirm");
            QVERIFY(confirm);
            const QString markupTitle = QStringLiteral("Delete <b>bad</b>.txt?");
            const QString markupBody = QStringLiteral("<b>bad</b>.txt will be deleted permanently.");
            QVERIFY(QMetaObject::invokeMethod(confirm, "ask",
                                              Q_ARG(QVariant, markupTitle),
                                              Q_ARG(QVariant, markupBody),
                                              Q_ARG(QVariant, QStringLiteral("Delete")),
                                              Q_ARG(QVariant, QVariant()),
                                              Q_ARG(QVariant, false)));
            QTRY_VERIFY(confirm->isVisible());

            bool sawTitle = false, sawBody = false;
            for (QQuickItem *child : confirm->findChildren<QQuickItem *>()) {
                if (!child->property("textFormat").isValid())
                    continue;
                const QString text = child->property("text").toString();
                if (text == markupTitle) {
                    QCOMPARE(child->property("textFormat").toInt(), int(Qt::PlainText));
                    sawTitle = true;
                } else if (text == markupBody) {
                    QCOMPARE(child->property("textFormat").toInt(), int(Qt::PlainText));
                    sawBody = true;
                }
            }
            QVERIFY(sawTitle && sawBody);

            QObject *tip = window->findChild<QObject *>("tip");
            QVERIFY(tip);
            auto *tipContent = tip->property("contentItem").value<QQuickItem *>();
            QVERIFY(tipContent);
            QCOMPARE(tipContent->property("textFormat").toInt(), int(Qt::PlainText));

            auto *plainLabel = window->findChild<QQuickItem *>("plainLabel");
            QVERIFY(plainLabel);
            QCOMPARE(plainLabel->property("textFormat").toInt(), int(Qt::PlainText));

            // If QtMultimedia is installed, also verify every text item inside MediaPreview uses PlainText.
            QQmlEngine mediaEngine;
            mediaEngine.rootContext()->setContextProperty("theme", &theme);
            mediaEngine.rootContext()->setContextProperty("translator", &translator);
            mediaEngine.rootContext()->setContextProperty("previewer", QVariantMap{
                {"viewer", "audio"}, {"url", QUrl()}, {"item", QVariantMap{{"name", "<b>song</b>.mp3"}, {"path", ""}}}
            });
            QQmlComponent mediaComp(&mediaEngine, QUrl::fromLocalFile(sourceFolder() + "/MediaPreview.qml"));
            if (mediaComp.isReady()) {
                std::unique_ptr<QObject> mediaRoot(mediaComp.create());
                if (auto *mediaItem = qobject_cast<QQuickItem *>(mediaRoot.get())) {
                    int checked = 0;
                    for (QQuickItem *child : mediaItem->findChildren<QQuickItem *>()) {
                        if (child->property("textFormat").isValid()) {
                            QCOMPARE(child->property("textFormat").toInt(), int(Qt::PlainText));
                            ++checked;
                        }
                    }
                    QVERIFY(checked >= 3);
                }
            }
        }

        // 2. ChooserBar SaveFiles folder clash reports a persistent error via backend.showMessage,
        //    not an ephemeral backend.showNotice.
        {
            Translator translator(home.filePath("language"), home.path());
            Theme theme(home.filePath("theme"));
            Places places(home.path());
            Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
            Plugins plugins("en", {});
            QQmlEngine engine;
            engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
            engine.addImageProvider("plugin-icon", new PluginIconProvider);
            engine.rootContext()->setContextProperty("translator", &translator);
            engine.rootContext()->setContextProperty("theme", &theme);
            engine.rootContext()->setContextProperty("places", &places);
            engine.rootContext()->setContextProperty("plugins", &plugins);
            Windows windows(&engine, &plugins);

            ChooserRequest req;
            req.mode = ChooserRequest::SaveFiles;
            req.title = QStringLiteral("SaveFiles clash check");
            req.folder = home.path();
            req.files = {QStringLiteral("Docs"), QStringLiteral("other.txt")};

            bool replied = false;
            auto *dialog = new ChooserDialog(req, ":1.1", [&](uint, const QVariantMap &) { replied = true; });
            Backend *backend = windows.open(req.folder, {}, dialog);
            QVERIFY(backend);
            dialog->setParent(backend);

            QQuickWindow *window = nullptr;
            for (QWindow *each : QGuiApplication::topLevelWindows())
                if (each->isVisible() && each->title() == req.title)
                    window = qobject_cast<QQuickWindow *>(each);
            QVERIFY(window);
            window->setProperty("settled", true);
            window->requestActivate();
            QVERIFY(QTest::qWaitForWindowFocused(window));

            QQuickItem *chooserBar = findVisibleItem(window->contentItem(), [](QQuickItem *item) {
                return item->metaObject()->indexOfMethod("answer(QVariant)") >= 0;
            });
            QVERIFY(chooserBar);

            QVERIFY(QMetaObject::invokeMethod(chooserBar, "answer", Q_ARG(QVariant, QVariantList{})));
            QCOMPARE(backend->message(), QStringLiteral("A folder here is already called Docs."));
            QVERIFY(backend->notice().isEmpty());
            QVERIFY(!replied);

            window->close();
            QCoreApplication::processEvents();
        }
    }

    void viewButtonsChooserFilterMenuAndCtrlF()
    {
        QTemporaryDir dir, support;
        write(dir.filePath("note.txt"), "hello");
        QImage img(16, 16, QImage::Format_RGB32);
        img.fill(Qt::blue);
        QVERIFY(img.save(dir.filePath("photo.png"), "PNG"));
        write(dir.filePath("data.bin"), QByteArray(16, '\0'));

        Translator translator;
        Theme theme(support.filePath("theme"));
        Places places(dir.path());
        Thumbnails thumbnails(support.filePath("cache"));
        Plugins plugins(QStringLiteral("en"), {});
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        Windows windows(&engine, &plugins);

        const auto openChooser = [&](const ChooserRequest &req) -> QQuickWindow * {
            auto *dialog = new ChooserDialog(req, ":1.1", [](uint, const QVariantMap &) {});
            Backend *backend = windows.open(req.folder, {}, dialog);
            if (!backend)
                return nullptr;
            dialog->setParent(backend);
            QQuickWindow *win = nullptr;
            for (QWindow *each : QGuiApplication::topLevelWindows())
                if (each->isVisible() && each->title() == req.title)
                    win = qobject_cast<QQuickWindow *>(each);
            if (win) {
                win->setProperty("settled", true);
                win->requestActivate();
                if (!QTest::qWaitForWindowExposed(win) || !QTest::qWaitForWindowFocused(win))
                    return nullptr;
            }
            return win;
        };

        // 1. Multi-filter save chooser: help hidden, filter button visible, menu and Ctrl+F work.
        ChooserRequest multi;
        multi.mode = ChooserRequest::Save;
        multi.title = QStringLiteral("Multi Filter Save");
        multi.folder = dir.path();
        multi.name = QStringLiteral("out.png");
        multi.filters = {
            {QStringLiteral("Pictures"), {{1, QStringLiteral("image/*")}}},
            {QStringLiteral("Text"), {{1, QStringLiteral("text/*")}}},
            {QStringLiteral("All files"), {{0, QStringLiteral("*")}}},
        };
        multi.filter = 0;

        QQuickWindow *win = openChooser(multi);
        QVERIFY(win);
        auto *pane = win->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        auto *backend = pane->property("paneBackend").value<Backend *>();
        QVERIFY(backend);
        QTRY_COMPARE(backend->folder()->count(), 1);
        QCOMPARE(backend->folder()->get(0).value("name").toString(), QStringLiteral("photo.png"));

        QQuickItem *sidebar = findVisibleItem(win->contentItem(), [](QQuickItem *item) {
            return item->metaObject()->indexOfMethod("focusSidebar()") >= 0;
        });
        QVERIFY(sidebar);
        QQuickItem *buttons = findViewButtons(sidebar);
        QVERIFY(buttons);
        QQuickItem *helpBtn = findChildProp(buttons, "text", QStringLiteral("Keyboard shortcuts"));
        QQuickItem *filterBtn = findChildProp(buttons, "glyph", QStringLiteral("filter"));
        QVERIFY(helpBtn && filterBtn);
        QVERIFY(!helpBtn->isVisible());
        QVERIFY(filterBtn->isVisible());
        QCOMPARE(filterBtn->property("text").toString(), QStringLiteral("Pictures"));

        QObject *filterMenu = nullptr;
        for (QObject *child : filterBtn->findChildren<QObject *>()) {
            if (child->property("closePolicy").isValid() && child->property("count").isValid()) {
                filterMenu = child;
                break;
            }
        }
        QVERIFY(filterMenu);
        QCOMPARE(filterMenu->property("count").toInt(), 3);
        QVERIFY(!filterMenu->property("visible").toBool());

        // Clicking filterButton opens filterMenu with Pictures checked; selecting Text refilters.
        clickItem(win, filterBtn);
        QTRY_VERIFY(filterMenu->property("visible").toBool());
        QVERIFY(filterBtn->property("active").toBool());
        QQuickItem *picturesItem = menuItemAt(filterMenu, 0);
        QQuickItem *textItem = menuItemAt(filterMenu, 1);
        QVERIFY(picturesItem && textItem);
        QVERIFY(picturesItem->property("checked").toBool());
        QVERIFY(!textItem->property("checked").toBool());

        clickMenuItem(win, filterMenu, 1); // Text
        QTRY_VERIFY(!filterMenu->property("visible").toBool());
        QCOMPARE(filterBtn->property("text").toString(), QStringLiteral("Text"));
        QTRY_VERIFY(backend->folder()->count() == 1
                    && backend->folder()->get(0).value("name").toString() == QStringLiteral("note.txt"));

        // Second click on filterButton toggles filterMenu closed.
        clickItem(win, filterBtn);
        QTRY_VERIFY(filterMenu->property("visible").toBool());
        clickItem(win, filterBtn);
        QTRY_VERIFY(!filterMenu->property("visible").toBool());

        // Ctrl+F opens filterMenu even while editing the path (dismissing path editing first).
        QTest::keyClick(win, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(pane->property("editingPath").toBool());
        QTest::keyClick(win, Qt::Key_F, Qt::ControlModifier);
        QTRY_VERIFY(!pane->property("editingPath").toBool());
        QTRY_VERIFY(filterMenu->property("visible").toBool());
        clickMenuItem(win, filterMenu, 2); // All files
        QTRY_VERIFY(!filterMenu->property("visible").toBool());
        QTRY_COMPARE(backend->folder()->count(), 3);

        // Modal dialog gates Ctrl+F so filterMenu cannot open underneath it.
        QMetaObject::invokeMethod(pane, "openRename", Q_ARG(QVariant, backend->folder()->get(0)));
        QTRY_VERIFY(pane->property("asking").toBool());
        QTest::keyClick(win, Qt::Key_F, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(!filterMenu->property("visible").toBool());
        QTest::keyClick(win, Qt::Key_Escape);
        QTRY_VERIFY(!pane->property("asking").toBool());

        QPointer<QQuickWindow> closingMulti(win);
        win->close();
        QTRY_VERIFY(!closingMulti);

        // 2. Single-filter chooser hides filterButton and disables Ctrl+F.
        ChooserRequest single;
        single.mode = ChooserRequest::Open;
        single.title = QStringLiteral("Single Filter Open");
        single.folder = dir.path();
        single.filters = {{QStringLiteral("Text"), {{1, QStringLiteral("text/*")}}}};
        single.filter = 0;

        QQuickWindow *singleWin = openChooser(single);
        QVERIFY(singleWin);
        QQuickItem *singleSidebar = findVisibleItem(singleWin->contentItem(), [](QQuickItem *item) {
            return item->metaObject()->indexOfMethod("focusSidebar()") >= 0;
        });
        QVERIFY(singleSidebar);
        QQuickItem *singleButtons = findViewButtons(singleSidebar);
        QVERIFY(singleButtons);
        QQuickItem *singleFilterBtn = findChildProp(singleButtons, "glyph", QStringLiteral("filter"));
        QVERIFY(singleFilterBtn);
        QVERIFY(!singleFilterBtn->isVisible());
        QObject *singleFilterMenu = nullptr;
        for (QObject *child : singleFilterBtn->findChildren<QObject *>()) {
            if (child->property("closePolicy").isValid() && child->property("count").isValid()) {
                singleFilterMenu = child;
                break;
            }
        }
        QVERIFY(singleFilterMenu);
        QVERIFY(!singleFilterMenu->property("visible").toBool());
        QTest::keyClick(singleWin, Qt::Key_F, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(!singleFilterMenu->property("visible").toBool());

        QPointer<QQuickWindow> closingSingle(singleWin);
        singleWin->close();
        QTRY_VERIFY(!closingSingle);
    }
};

QTEST_MAIN(ThemeChooserTests)
#include "test_theme_chooser.moc"
