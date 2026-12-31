#include "test_helpers.h"

#include "chooser.h"

#include <QDataStream>
#include <QDBusConnection>
#include <QFileSystemWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QSaveFile>
#include <QSemaphore>
#include <QTemporaryFile>
#include <QtConcurrent/QtConcurrentRun>
#include <QtEndian>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <fcntl.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <memory>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

namespace {
struct DelayedPreferencesOpen {
    QByteArray path;
    std::atomic<bool> entered{false}, returned{false};
    QSemaphore release;
};
std::shared_ptr<DelayedPreferencesOpen> delayedPreferencesOpen;
}

extern "C" int __real_open(const char *path, int flags, ...);
extern "C" int __wrap_open(const char *path, int flags, ...)
{
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list args;
        va_start(args, flags);
        const auto mode = va_arg(args, mode_t);
        va_end(args);
        return __real_open(path, flags, mode);
    }
    const int fd = __real_open(path, flags);
    if (fd >= 0 && flags == (O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW)) {
        const auto delay = std::atomic_load(&delayedPreferencesOpen);
        if (delay && delay->path == path && !delay->entered.exchange(true)) {
            // Hold the original inode even if another save replaces the file.
            delay->release.tryAcquire(1, 5000);
            delay->returned = true;
        }
    }
    return fd;
}

struct GeneralFolderProbe {
    QString path;
};

static QDataStream &operator<<(QDataStream &stream, const GeneralFolderProbe &probe) { return stream << probe.path; }
static QDataStream &operator>>(QDataStream &stream, GeneralFolderProbe &probe) { return stream >> probe.path; }
Q_DECLARE_METATYPE(GeneralFolderProbe)

struct SortPathProbe {
    QString path;
};

static QDataStream &operator<<(QDataStream &stream, const SortPathProbe &probe) { return stream << probe.path; }
static QDataStream &operator>>(QDataStream &stream, SortPathProbe &probe) { return stream >> probe.path; }
Q_DECLARE_METATYPE(SortPathProbe)

class PrivacyNotificationReceiver : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Notifications")
public:
    QList<Notifications::Note> received;

public slots:
    QStringList GetCapabilities() const { return {}; }
    uint Notify(const QString &, uint, const QString &, const QString &summary, const QString &body,
                const QStringList &, const QVariantMap &hints, int) {
        received.append({summary, body, hints.value("urgency").toUInt() == 2});
        return uint(received.size());
    }
};

class PrivacyTests : public FolioTestBase {
    Q_OBJECT

    QString optionsFile() const { return settings.filePath("folio/privacy.json"); }

    QJsonObject options() const { return QJsonDocument::fromJson(contents(optionsFile())).object(); }

    static bool optionalWorkOff(const Privacy &privacy)
    {
        return !privacy.showRecents() && !privacy.recordRecents() && !privacy.loadPlugins() && !privacy.m_wantReuseThumbnails
               && !privacy.m_wantSaveThumbnails && !privacy.rememberFolderSorts() && !privacy.rememberPluginItems();
    }

    static auto privacyRoots(const QString &config, const QString &state)
    {
        const auto oldConfig = qgetenv("XDG_CONFIG_HOME"), oldState = qgetenv("XDG_STATE_HOME");
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(config));
        qputenv("XDG_STATE_HOME", QFile::encodeName(state));
        return qScopeGuard([oldConfig, oldState] {
            qputenv("XDG_CONFIG_HOME", oldConfig);
            qputenv("XDG_STATE_HOME", oldState);
            // Private instances publish to the same worker gates as the
            // singleton; return those gates to the suite's saved policy.
            Privacy::instance().updatePolicies();
        });
    }

    enum RootLayout { Direct, Symlink, LinkOut, Bind, BindMissing, LinkChain, LinkChainThroughFolio, DotInMissingPath, BindParents };

    // Optional rows use a second mount of the same disposable root. A
    // symlink wouldn't exercise the directory-identity check.
    static bool isBindAlias(const QString &original, const QString &alias)
    {
        struct stat a{}, b{};
        return QFileInfo(original).canonicalFilePath() != QFileInfo(alias).canonicalFilePath()
               && ::stat(QFile::encodeName(original).constData(), &a) == 0
               && ::stat(QFile::encodeName(alias).constData(), &b) == 0
               && S_ISDIR(a.st_mode) && S_ISDIR(b.st_mode) && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
    }

    void checkIndependentBindParents()
    {
        QTemporaryDir direct("/fixture/privacy-view-XXXXXX");
        QVERIFY(direct.isValid());
        const QString name = QFileInfo(direct.path()).fileName();
        const QString other = "/fixture/state/" + name;
        const QString firstMount = "/fixture/alias-source", secondMount = "/fixture/state/alias-view";
        QVERIFY(isBindAlias(firstMount, secondMount));
        const QString folder = direct.filePath("config/folio");
        const QString stateFolder = other + "/config/folio/state/folio-privacy-profiles";
        QVERIFY(QDir().mkpath(folder) && QDir().mkpath(stateFolder));
        const auto cleanOther = qScopeGuard([&] { QDir(other).removeRecursively(); });
        const QString link = firstMount + '/' + name;
        QCOMPARE(::symlink(QFile::encodeName("../" + name).constData(), QFile::encodeName(link).constData()), 0);
        const auto cleanLink = qScopeGuard([&] { QFile::remove(link); });
        const QString config = link + "/config";
        const QString state = secondMount + '/' + name + "/config/folio/state";
        QCOMPARE(QFileInfo(config + "/folio").canonicalFilePath(), folder);
        QCOMPARE(QFileInfo(state + "/folio-privacy-profiles").canonicalFilePath(), stateFolder);
        const auto roots = privacyRoots(config, state);

        Privacy privacy(nullptr);
        QVERIFY2(privacy.showRecents() && privacy.pluginPolicyAtLaunch().load,
                 "Independent, writable profile stores should admit the usual defaults");
        QSignalSpy refused(&privacy, &Privacy::failed);
        privacy.setShowRecents(false);
        QVERIFY(refused.isEmpty());
        QVERIFY(!privacy.showRecents() && privacy.saveThumbnails());
        QVERIFY(QFileInfo(folder + "/privacy.json").isFile() && QFileInfo(privacy.m_profileMarker).isFile());
        Privacy reader(nullptr);
        QVERIFY(!reader.showRecents() && reader.saveThumbnails());
    }

    void writeOption(const QString &key, bool value)
    {
        auto values = options();
        values.insert(key, value);
        writeOptions(values);
    }

    void writeOptions(const QJsonObject &values)
    {
        const auto bytes = QJsonDocument(values).toJson(QJsonDocument::Compact);
        QSaveFile file(optionsFile());
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(bytes), bytes.size());
        QVERIFY(file.commit());
    }

    static QByteArray recentBookmark(const QString &path)
    {
        return "<xbel><bookmark href=\"" + QUrl::fromLocalFile(path).toEncoded()
               + "\" visited=\"2026-03-01T10:00:00Z\"/></xbel>";
    }

    static void writeDemoPlugin(const QString &folder)
    {
        writePlugin(folder, "demo", R"({
            "folio":1, "poll":{"command":["./report"]},
            "section":{"title":"Demo", "rows":"opened"}, "view":{"title":"Demo"}
        })", {{"report", R"(#!/bin/sh
printf 'ran\n' >> "$FOLIO_PLUGIN_DIR/polled"
printf '%s\n' '{"items":[{"id":"one","name":"One"},{"id":"two","name":"Two"}]}'
)"}});
    }

    static void seedFolioRecents(const QByteArray &history)
    {
        const QString index = FolderModel::recentFile();
        QVERIFY(QDir().mkpath(QFileInfo(index).absolutePath()));
        write(index, history);
    }

    static qsizetype openedRows(const Plugins &plugins)
    {
        return plugins.sections().value(0).toMap().value("rows").toList().size();
    }

    static void writeIntegration(const QString &root, const QString &id, bool automatic)
    {
        QJsonObject manifest{{"folio", 1}, {"actions", QJsonArray{QJsonObject{
            {"id", "share"}, {"label", root}, {"command", QJsonArray{"./share"}}, {"menu", "share"}}}}};
        if (automatic) {
            manifest.insert("poll", QJsonObject{{"command", QJsonArray{"./poll"}}});
            manifest.insert("details", QJsonObject{{"command", QJsonArray{"./status"}}});
        }
        writePlugin(root, id, QJsonDocument(manifest).toJson(), {
            {"poll", "#!/bin/sh\nprintf '{}\\n'\ntouch polled\n"},
            {"status", "#!/bin/sh\nprintf '[[\"Status\",\"Ready\"]]\\n'\ntouch inspected\n"},
            {"share", "#!/bin/sh\nprintf '{}\\n'\ntouch shared\n"}});
    }

    void applyOptions(const QJsonObject &values)
    {
        writeOptions(values);
        // Fixture setup and teardown need the values just written, not the
        // next changed() signal (which can come from an older refresh).
        auto &privacy = Privacy::instance();
        privacy.refreshOptions();
        QTRY_VERIFY(!privacy.m_refreshingOptions);
        QVERIFY(privacy.m_optionsAvailable);
    }

    static QQuickWindow *newQuickWindow(const QWindowList &before)
    {
        for (auto *window : QGuiApplication::topLevelWindows())
            if (!before.contains(window))
                if (auto *quick = qobject_cast<QQuickWindow *>(window))
                    return quick;
        return nullptr;
    }

    static auto holdGeneralRead(const std::shared_ptr<DelayedPreferencesOpen> &delay)
    {
        // Pause conversion after QSettings hands out the value, not while it
        // holds its lock. The UI can still open windows and save preferences.
        static std::shared_ptr<DelayedPreferencesOpen> pending;
        static const bool registered = QMetaType::registerConverter<GeneralFolderProbe, QString>([](const GeneralFolderProbe &p) {
            const auto delay = std::atomic_load(&pending);
            if (delay && !delay->entered.exchange(true)) {
                delay->release.tryAcquire(1, 3000);
                delay->returned = true;
            }
            return p.path;
        });
        if (!registered)
            QTest::qFail("Could not register the delayed General setting", __FILE__, __LINE__);
        std::atomic_store(&pending, delay);
        return qScopeGuard([delay] {
            std::atomic_store(&pending, std::shared_ptr<DelayedPreferencesOpen>{});
            delay->release.release();
        });
    }

    static QQuickItem *settingsDialog(QQuickWindow *window)
    {
        return window ? window->findChild<QQuickItem *>("settingsDialog") : nullptr;
    }

    static bool tabToSetting(QQuickWindow *window, QQuickItem *control)
    {
        if (!control || !control->isVisible() || !control->isEnabled())
            return false;
        for (int i = 0; i < 16 && window->activeFocusItem() != control; ++i)
            QTest::keyClick(window, Qt::Key_Tab);
        return window->activeFocusItem() == control;
    }

    // Whether anything under `item` shows an automatic thumbnail.
    static bool showsThumbnail(const QQuickItem *item)
    {
        const QUrl source = item->property("source").toUrl();
        if (source.scheme() == "image" && source.host() == "thumb")
            return true;
        for (auto *child : item->childItems())
            if (showsThumbnail(child))
                return true;
        return false;
    }

    static bool selectSettingsPage(QQuickWindow *window, const char *tab, const QString &page)
    {
        auto *dialog = settingsDialog(window);
        if (!dialog || !tabToSetting(window, dialog->findChild<QQuickItem *>(QLatin1String(tab))))
            return false;
        QTest::keyClick(window, Qt::Key_Return);
        return dialog->property("section").toString() == page;
    }

    void checkPrivacyInChooser(const QString &file, const QString &scenario)
    {
        const QString folder = QFileInfo(file).absolutePath();
        const QString xbel = FolderModel::desktopRecentFile(), folioIndex = FolderModel::recentFile();
        const auto history = contents(xbel);
        const auto folioHistory = contents(folioIndex);
        const auto prefs = options();
        QVERIFY(!history.isEmpty() && !folioHistory.isEmpty());
        FolioWindowFixture f(folder, folder, "list", QSize(875, 600), everything(folder).size());
        QVERIFY(f.ready);

        QList<uint> replies;
        QVariantMap answer;
        ChooserRequest request;
        request.title = "Open a file";
        request.folder = folder;
        ChooserDialog dialog(request, ":1.42", [&](uint code, const QVariantMap &results) {
            replies << code;
            answer = results;
        });
        auto *backend = f.windows->open(folder, QFileInfo(file).fileName(), &dialog);
        QVERIFY(backend);
        QPointer<QQuickWindow> window = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
        QVERIFY(window && window != f.window);
        const auto closeChooser = qScopeGuard([&] {
            if (window && window->isVisible())
                window->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        });
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(window));
        QTRY_VERIFY(window->property("settled").toBool());
        QTRY_COMPARE(backend->folder()->selectedPaths(), QStringList{file});
        const auto *pane = window->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        QTRY_COMPARE(pane->property("loadedPath").toString(), folder);

        const auto sidebar = findVisibleItem(window->contentItem(), [](QQuickItem *item) {
            return item->metaObject()->indexOfMethod("focusSidebar()") >= 0;
        });
        auto *buttons = findViewButtons(sidebar);
        QVERIFY(buttons);
        QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(window));
        QVERIFY(selectSettingsPage(window, "privacyTab", "privacy"));
        auto *clear = settingsDialog(window)->findChild<QQuickItem *>("clearRecentsButton");
        QVERIFY(tabToSetting(window, clear));
        QTest::keyClick(window, Qt::Key_Return);
        const auto confirmation = [&] {
            return window ? findVisibleItem(window->contentItem(), [](QQuickItem *item) {
                return item->property("title").toString() == "Clear recent-file history?";
            }) : nullptr;
        };
        QTRY_VERIFY(confirmation());

        if (scenario == "chooser-modal") {
            for (const auto &label : {QStringLiteral("Cancel"), QStringLiteral("Clear and Stop Recording")}) {
                QTRY_VERIFY(window->activeFocusItem() && window->activeFocusItem()->property("text").toString() == label);
                for (auto key : {Qt::Key_Return, Qt::Key_Enter}) {
                    for (auto modifier : {Qt::ShiftModifier, Qt::ControlModifier, Qt::AltModifier, Qt::MetaModifier}) {
                        QTest::keyClick(window, key, modifier | (key == Qt::Key_Enter ? Qt::KeypadModifier : Qt::NoModifier));
                        QVERIFY2(replies.isEmpty(), "The OpenFile request must stay pending under the privacy prompt");
                        QVERIFY2(confirmation(), "Modified Return or Enter must leave the privacy confirmation open");
                    }
                }
                QTest::keyClick(window, Qt::Key_Tab);
            }
            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!confirmation());
            QVERIFY(window && window->isVisible() && replies.isEmpty());
            QVERIFY(settingsDialog(window) && settingsDialog(window)->isVisible());
            QTRY_COMPARE(window->activeFocusItem(), clear);
            QCOMPARE(options(), prefs);
            QCOMPARE(contents(xbel), history);
            QCOMPARE(contents(folioIndex), folioHistory);
            QVERIFY(Privacy::instance().desktopAllowsRecents());
            QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
            QVERIFY(replies.isEmpty() && !confirmation());
            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!settingsDialog(window));
            QVERIFY(window && window->isVisible() && replies.isEmpty());
            // The same shortcut answers after both dialogs close.
            QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
            QTRY_COMPARE(replies, QList<uint>{0});
            QCOMPARE(answer.value("uris").toStringList(), QStringList{QUrl::fromLocalFile(file).toString(QUrl::FullyEncoded)});
            return;
        }

        if (scenario == "chooser-overlap") {
            QList<uint> otherReplies;
            request.title = "Another open request";
            ChooserDialog other(request, ":1.43", [&](uint code, const QVariantMap &) { otherReplies << code; });
            QVERIFY(f.windows->open(folder, QFileInfo(file).fileName(), &other));
            QPointer<QQuickWindow> otherWindow = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
            QVERIFY(otherWindow && otherWindow != window && otherWindow != f.window);
            const auto closeOther = qScopeGuard([&] {
                if (otherWindow && otherWindow->isVisible())
                    otherWindow->close();
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            });
            otherWindow->requestActivate();
            QVERIFY(QTest::qWaitForWindowFocused(otherWindow));
            QTRY_VERIFY(otherWindow->property("settled").toBool());
            QVERIFY(confirmation());
            QVERIFY(QMetaObject::invokeMethod(confirmation(), "accept"));
            QTRY_VERIFY(window->property("privacyMessageVisible").toBool());
            QVERIFY(replies.isEmpty() && otherReplies.isEmpty());
            QVERIFY2(!otherWindow->property("privacyMessageVisible").toBool(),
                     "A pending chooser must not display a different request's privacy result");
            QTest::keyClick(otherWindow, Qt::Key_Escape);
            QTRY_COMPARE(otherReplies, QList<uint>{1});
            QVERIFY(replies.isEmpty());
            QVERIFY(window->property("privacyMessageVisible").toBool());
            QVERIFY(!QFileInfo::exists(xbel));
            QVERIFY(contents(folioIndex).contains("generation="));
            QVERIFY(!contents(folioIndex).contains("<bookmark"));
            QCOMPARE(contents(file), QByteArray("document"));
            return;
        }

        // The dconf integration launcher owns a private bus. Observe the
        // actual Notify call here instead of the ordinary sender fake.
        QDBusConnection bus = QDBusConnection::sessionBus();
        PrivacyNotificationReceiver notifications;
        const QString service = QStringLiteral("org.freedesktop.Notifications");
        const QString object = QStringLiteral("/org/freedesktop/Notifications");
        QVERIFY(bus.registerObject(object, &notifications, QDBusConnection::ExportAllSlots));
        const auto unexport = qScopeGuard([&] { bus.unregisterObject(object); });
        QVERIFY(bus.registerService(service));
        const auto unregister = qScopeGuard([&] { bus.unregisterService(service); });
        Notifications::setSender({});
        const auto restoreSender = qScopeGuard([&] {
            Notifications::setSender([this](const Notifications::Note &note) {
                notes << note;
                return uint(notes.size());
            });
        });

        f.window->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(f.window));
        QCOMPARE(QGuiApplication::focusWindow(), f.window.data());
        const QSignalSpy finished(&Privacy::instance(), &Privacy::recentsFinished);
        QVERIFY(QMetaObject::invokeMethod(confirmation(), "accept"));
        // Same cancellation path as an authenticated caller's Request.Close.
        // No completion event can have run before the caller closes it.
        QVERIFY(dialog.closeFor(":1.42"));
        QCOMPARE(replies, QList<uint>{1});
        QVERIFY(!window || !window->isVisible());
        QCOMPARE(finished.size(), 0);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(!finished.first().at(1).toBool());
        QVERIFY(!finished.first().at(2).value<QWindow *>());
        QCOMPARE(QGuiApplication::focusWindow(), f.window.data());
        QVERIFY(!QFileInfo::exists(xbel));
        QCOMPARE(contents(file), QByteArray("document"));
        QTRY_COMPARE_WITH_TIMEOUT(notifications.received.size(), 1, 1500);
        QCOMPARE(notifications.received.first().summary, QString("Privacy"));
        QVERIFY(contents(folioIndex).contains("generation="));
        QVERIFY(!contents(folioIndex).contains("<bookmark"));
        QCOMPARE(notifications.received.first().body, QString("Folio and shared history cleared. Desktop recording is off."));
        QVERIFY(!notifications.received.first().urgent);
        QVERIFY2(!f.window->property("privacyMessageVisible").toBool(),
                 "A closed chooser's result goes to the desktop, not another open window");
    }

private slots:
    void initTestCase()
    {
        if (qgetenv("GSETTINGS_BACKEND") == "dconf") {
            const auto home = qgetenv("FOLIO_TEST_DCONF_HOME");
            QVERIFY(!home.isEmpty() && home == qgetenv("HOME"));
            if (qEnvironmentVariableIsSet("DCONF_PROFILE"))
                QCOMPARE(qgetenv("DCONF_PROFILE"), home + "/alternate-profile");
            if (qEnvironmentVariableIsSet("GSETTINGS_SCHEMA_DIR"))
                QCOMPARE(qgetenv("GSETTINGS_SCHEMA_DIR"), home + "/shadow/glib-2.0/schemas");
            if (qEnvironmentVariableIsSet("FOLIO_TEST_XDG_SCHEMA_SHADOW"))
                QCOMPARE(qgetenv("XDG_DATA_DIRS"), home + "/shadow:/usr/local/share:/usr/share");
            QCOMPARE(qgetenv("DBUS_SYSTEM_BUS_ADDRESS"), "unix:path=" + home + "/no-system-bus");
            QVERIFY(qgetenv("DBUS_SESSION_BUS_ADDRESS").startsWith("unix:"));
            // Pin GLib's config root before FolioTestBase changes the Qt root.
            QCOMPARE(QByteArray(g_get_user_config_dir()), home + "/config");
        }
        FolioTestBase::initTestCase();
        // A failed read at startup isn't a new profile. Initialize privacy
        // in the suite's config before the slots switch XDG_CONFIG_HOME.
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QString file = home.filePath("file.txt"), xbel = home.filePath("recently-used.xbel");
        write(file, "file");
        write(xbel, recentBookmark(file));
        QDir config(settings.path());
        QVERIFY(config.mkdir("shared-config"));
        const QByteArray stored = R"({"showRecents":false,"loadPlugins":false,"saveThumbnails":false})";
        write(config.filePath("shared-config/privacy.json"), stored);
        QVERIFY(QFile::link(config.filePath("shared-config"), config.filePath("folio")));
        QVERIFY(config.rename("shared-config", "offline-config"));
        QVERIFY(QFileInfo(config.filePath("folio")).isSymLink());
        QVERIFY(!QFileInfo::exists(optionsFile()));
        auto &privacy = Privacy::instance();
        QVERIFY2(!privacy.pluginPolicyAtLaunch().load, "An unavailable preferences directory isn't a new profile");
        QVERIFY(!privacy.showRecents() && !privacy.reuseThumbnails() && !privacy.saveThumbnails());
        QVERIFY(!privacy.rememberFolderSorts() && !privacy.rememberPluginItems());
        QVERIFY(config.rename("offline-config", "shared-config"));
        QTRY_VERIFY(privacy.reuseThumbnails()); // saved rather than fail-closed defaults
        QCOMPARE(contents(optionsFile()), stored);
        QVERIFY(!privacy.loadPlugins() && !privacy.saveThumbnails());
        QVERIFY(QFile::remove(optionsFile()));
        QTRY_VERIFY(!privacy.reuseThumbnails()); // an absent file in a known profile
        QVERIFY(!privacy.loadPlugins() && !privacy.saveThumbnails());

        write(optionsFile(), "{\"showRecents\":true,");
        QTRY_VERIFY(!privacy.loadPlugins());
        QVERIFY(FolderModel::listRecent(xbel, false).isEmpty());
        QVERIFY(!privacy.reuseThumbnails() && !privacy.saveThumbnails());
        writeOption("showRecents", true);
        QTRY_COMPARE(FolderModel::listRecent(xbel, false).size(), 1);
        // The detached-link case above and the ordinary directory cases
        // below exercise different kinds of unavailable profiles.
        QVERIFY(QFile::remove(config.filePath("folio")));
        QVERIFY(config.rename("shared-config", "folio"));
    }

    void savedOptionsStayPrivateWhenDirectoryDisappears()
    {
        auto &privacy = Privacy::instance();
        const QByteArray original = contents(optionsFile());
        const auto restoreOptions = qScopeGuard([&] { write(optionsFile(), original); });
        const QJsonObject saved{{"showRecents", false}, {"loadPlugins", false}, {"rememberActivity", false},
                                {"saveThumbnails", false}, {"reuseThumbnails", true}};
        writeOptions(saved);
        QTRY_VERIFY(!privacy.showRecents() && !privacy.loadPlugins() && privacy.reuseThumbnails());
        const auto bytes = contents(optionsFile());
        const QDir config(settings.path());
        const QString folder = config.filePath("folio"), offline = config.filePath("offline-folio");
        QVERIFY(QFileInfo(folder).isDir() && !QFileInfo(folder).isSymLink());
        QSignalSpy changed(&privacy, &Privacy::changed);
        QVERIFY(QDir().rename(folder, offline));
        const auto reconnect = qScopeGuard([&] { if (QFileInfo::exists(offline)) QDir().rename(offline, folder); });
        QVERIFY(!QFileInfo::exists(folder));
        QTRY_VERIFY(!changed.isEmpty());
        QVERIFY2(!privacy.showRecents() && !privacy.loadPlugins() && !privacy.reuseThumbnails() && !privacy.saveThumbnails()
                 && !privacy.rememberFolderSorts() && !privacy.rememberPluginItems(),
                 "An unavailable ordinary preferences directory must not re-enable optional features");
        QSignalSpy failed(&privacy, &Privacy::failed);
        privacy.setShowRecents(true);
        QCOMPARE(failed.size(), 1);
        QVERIFY2(!QFileInfo::exists(folder), "Saving must not create a replacement profile during an outage");
        QVERIFY(QDir().rename(offline, folder));
        QTRY_VERIFY(privacy.reuseThumbnails());
        QVERIFY(!privacy.showRecents() && !privacy.loadPlugins() && !privacy.saveThumbnails());
        QCOMPARE(contents(optionsFile()), bytes);
    }

    void firstPrivacySaveCanBeRetriedAfterCommitFailure()
    {
        QTemporaryDir profile;
        QVERIFY(profile.isValid());
        const auto roots = privacyRoots(profile.filePath("config"), profile.filePath("state"));
        {
            Privacy fresh(nullptr);
            QVERIFY(fresh.showRecents());
            bool triedCommit = false;
            QVERIFY(!fresh.saveOption("showRecents", false, [&](QSaveFile &file) {
                triedCommit = true;
                file.cancelWriting();
                return file.commit();
            }));
            QVERIFY(triedCommit); // Not an early open, lock or marker failure.
            QVERIFY(fresh.showRecents());
        }
        {
            Privacy restarted(nullptr);
            QSignalSpy refused(&restarted, &Privacy::failed);
            restarted.setShowRecents(false);
            QVERIFY2(refused.isEmpty(), "A failed first commit must not make later saves fail");
            QVERIFY(!restarted.showRecents() && restarted.saveThumbnails());
        }
        Privacy reader(nullptr);
        QVERIFY(!reader.showRecents() && reader.saveThumbnails());
    }

    void savedOptionsRecoverWhenAnExternalLinkTargetReturns()
    {
        QTemporaryDir profile;
        QVERIFY(profile.isValid());
        const QString config = profile.filePath("config"), outside = profile.filePath("outside");
        const QString target = outside + "/prefs", offline = outside + "/offline";
        QVERIFY(QDir().mkpath(config));
        QVERIFY(QDir().mkpath(target));
        const QByteArray saved = R"({"showRecents":false,"loadPlugins":true,"reuseThumbnails":true,"saveThumbnails":false})";
        write(target + "/privacy.json", saved);
        QVERIFY(QFile::link(target, config + "/folio"));
        QVERIFY(QDir().rename(target, offline));
        const auto roots = privacyRoots(config, profile.filePath("state"));

        Privacy privacy(nullptr);
        QVERIFY(!privacy.pluginPolicyAtLaunch().load && !privacy.loadPlugins() && !privacy.m_wantReuseThumbnails);
        QVERIFY(QFileInfo(config + "/folio").isSymLink() && !QFileInfo::exists(config + "/folio/privacy.json"));
        QVERIFY(QDir().rename(offline, target)); // no change under a watched configuration directory
        // Other Privacy instances in this test process share the worker gates.
        // Wait for this instance's read, not a change to the shared gate.
        QTRY_VERIFY_WITH_TIMEOUT(privacy.loadPlugins(), 3500);
        QVERIFY(!privacy.pluginPolicyAtLaunch().load && privacy.pluginChangesPending());
        QVERIFY(!privacy.showRecents() && privacy.m_wantReuseThumbnails && !privacy.m_wantSaveThumbnails);
        QCOMPARE(contents(target + "/privacy.json"), saved);
    }

    void savedOptionsFollowAnExternalAncestorAcrossOutages()
    {
        QTemporaryDir profile;
        QVERIFY(profile.isValid());
        const QString config = profile.filePath("config"), ancestor = profile.filePath("outside/folder");
        const QString target = ancestor + "/deeper/folio", offline = profile.filePath("outside/disconnected");
        QVERIFY(QDir().mkpath(config) && QDir().mkpath(target));
        const QByteArray saved = R"({"showRecents":true,"loadPlugins":false,"reuseThumbnails":true,"saveThumbnails":true})";
        write(target + "/privacy.json", saved);
        QVERIFY(QFile::link(target, config + "/folio"));
        const auto roots = privacyRoots(config, profile.filePath("state"));
        Privacy privacy(nullptr);
        QVERIFY(privacy.showRecents() && privacy.m_wantReuseThumbnails && privacy.m_wantSaveThumbnails);
        QVERIFY(!privacy.pluginPolicyAtLaunch().load && QFileInfo(privacy.m_profileMarker).isFile());
        const auto reconnect = qScopeGuard([&] { if (QFileInfo::exists(offline)) QDir().rename(offline, ancestor); });
        for (int i = 0; i < 2; ++i) {
            QVERIFY(QDir().rename(ancestor, offline));
            QVERIFY(!QFileInfo::exists(config + "/folio/privacy.json"));
            QTRY_VERIFY_WITH_TIMEOUT(!privacy.showRecents() && !privacy.m_wantReuseThumbnails
                                     && !privacy.m_wantSaveThumbnails && !privacy.rememberFolderSorts()
                                     && !privacy.rememberPluginItems(), 3500);
            QVERIFY(QDir().rename(offline, ancestor));
            QTRY_VERIFY_WITH_TIMEOUT(privacy.showRecents() && privacy.m_wantReuseThumbnails
                                     && privacy.m_wantSaveThumbnails && privacy.rememberFolderSorts()
                                     && privacy.rememberPluginItems(), 3500);
            QVERIFY(!privacy.pluginPolicyAtLaunch().load);
            QCOMPARE(contents(target + "/privacy.json"), saved);
        }
    }

    void settingsFileSymlinksAreRefused_data()
    {
        QTest::addColumn<bool>("sharesMarkerDirectory");
        QTest::newRow("external-file") << false;
        QTest::newRow("file-in-marker-directory") << true;
    }

    void settingsFileSymlinksAreRefused()
    {
        QFETCH(bool, sharesMarkerDirectory);
        QTemporaryDir profile;
        QVERIFY(profile.isValid());
        const QString config = profile.filePath("config"), state = profile.filePath("state");
        const QString folder = config + "/folio", prefs = folder + "/privacy.json";
        const QString targetFolder = sharesMarkerDirectory ? state + "/folio-privacy-profiles" : profile.filePath("external");
        QVERIFY(QDir().mkpath(folder) && QDir().mkpath(targetFolder));
        const QString target = targetFolder + "/redirected.json";
        const QByteArray saved = R"({"showRecents":true,"loadPlugins":true,"saveThumbnails":false})";
        write(target, saved);
        QVERIFY(QFile::link(target, prefs));
        const auto roots = privacyRoots(config, state);
        Privacy privacy(nullptr);
        QVERIFY2(optionalWorkOff(privacy) && !privacy.pluginPolicyAtLaunch().load,
                 "A symlink at privacy.json must not admit the target's policy");
        QSignalSpy refused(&privacy, &Privacy::failed);
        privacy.setShowRecents(true);
        QCOMPARE(refused.size(), 1);
        QVERIFY(QFileInfo(prefs).isSymLink());
        QCOMPARE(contents(target), saved);

        // An ordinary replacement at the named leaf restores live options,
        // not the plugin policy of the already-running process.
        QVERIFY(QFile::remove(prefs));
        write(prefs, saved);
        QTRY_VERIFY_WITH_TIMEOUT(privacy.showRecents() && privacy.loadPlugins() && privacy.m_wantReuseThumbnails, 3500);
        QVERIFY(!privacy.m_wantSaveThumbnails && !privacy.pluginPolicyAtLaunch().load && privacy.pluginChangesPending());
        QCOMPARE(contents(target), saved);
    }

    void slowPreferenceRefreshKeepsEventLoopResponsive_data()
    {
        QTest::addColumn<bool>("periodic");
        QTest::addColumn<bool>("waitForPause");
        QTest::newRow("timer") << true << false;
        QTest::newRow("file-watch") << false << false;
        QTest::newRow("timer-deadline") << true << true;
        QTest::newRow("file-watch-deadline") << false << true;
    }

    void slowPreferenceRefreshKeepsEventLoopResponsive()
    {
        QFETCH(bool, periodic);
        QFETCH(bool, waitForPause);
        // The test instance and the suite singleton publish to the same
        // process-wide gates. A sibling test creating a temporary directory
        // can wake the singleton's ancestor watch during the deadline check.
        auto &suite = Privacy::instance();
        const auto muteSuiteWatch = [watcher = suite.m_watcher](bool mute) {
            return QMetaObject::invokeMethod(watcher, [watcher, mute] { watcher->blockSignals(mute); },
                                             Qt::BlockingQueuedConnection);
        };
        QVERIFY(muteSuiteWatch(true));
        const auto resumeSuite = qScopeGuard([&] {
            muteSuiteWatch(false);
            suite.refreshOptions();
        });
        QCoreApplication::sendPostedEvents(&suite, QEvent::MetaCall);
        QTRY_VERIFY(!suite.m_refreshingOptions);
        suite.m_optionsRetry.stop();

        QTemporaryDir profile;
        QVERIFY(profile.isValid());
        const QString config = profile.filePath("config"), prefs = config + "/folio/privacy.json";
        QVERIFY(QDir().mkpath(config + "/folio"));
        const QByteArray original = R"({"showRecents":true,"rememberPluginItems":true})";
        write(prefs, original);
        const auto roots = privacyRoots(config, profile.filePath("state"));
        bool restoredOldValue = false;
        Privacy privacy(nullptr);
        QVERIFY(privacy.showRecents() && privacy.rememberPluginItems());
        privacy.m_optionsRetry.stop();

        // Drain startup's watch registration before replacing the inode.
        auto *watcher = privacy.m_watcher;
        bool watchingPreferences = false;
        QVERIFY(QMetaObject::invokeMethod(watcher, [&] {
            watchingPreferences = watcher->files().contains(prefs);
            if (periodic && waitForPause)
                watcher->blockSignals(true);
        }, Qt::BlockingQueuedConnection));
        QVERIFY(watchingPreferences);

        const auto delay = std::make_shared<DelayedPreferencesOpen>();
        delay->path = QFile::encodeName(prefs);
        std::atomic_store(&delayedPreferencesOpen, delay);
        const auto unblock = qScopeGuard([&] {
            std::atomic_store(&delayedPreferencesOpen, std::shared_ptr<DelayedPreferencesOpen>{});
            delay->release.release();
        });
        if (periodic) {
            privacy.m_optionsRetry.start(1);
        } else {
            QSaveFile peer(prefs);
            QVERIFY(peer.open(QIODevice::WriteOnly));
            QCOMPARE(peer.write(original), original.size());
            QVERIFY(peer.commit());
        }
        QTRY_VERIFY_WITH_TIMEOUT(delay->entered.load(), 2000);
        bool eventServedDuringRead = false;
        QTimer::singleShot(0, &privacy, [delay, &eventServedDuringRead] { eventServedDuringRead = !delay->returned.load(); });
        QTRY_VERIFY2_WITH_TIMEOUT(eventServedDuringRead,
                                 "The UI must process events while the preferences open is stalled", 1000);

        if (waitForPause) {
            const auto revision = Privacy::thumbnailCacheRevision();
            QVERIFY(Privacy::canReuseThumbnails(revision) && Privacy::canSaveThumbnails(revision));
            QTRY_VERIFY2_WITH_TIMEOUT(optionalWorkOff(privacy),
                                     "A stalled refresh must pause optional work before the read returns", 2000);
            QVERIFY(!delay->returned.load());
            QVERIFY(privacy.pluginPolicyAtLaunch().load);
            QVERIFY(!Privacy::recentsAllowed() && !Privacy::mayRecordRecents(Privacy::recentRecordingRevision()));
            const auto paused = Privacy::thumbnailCacheRevision();
            QVERIFY(!Privacy::canReuseThumbnails(paused) && !Privacy::canSaveThumbnails(paused));
            QCOMPARE(contents(prefs), original);

            // The worker already holds the old inode. A peer can change the
            // permissions before it returns, even without a watch notification.
            QSaveFile peer(prefs);
            QVERIFY(peer.open(QIODevice::WriteOnly));
            const QByteArray changed = R"({"saveThumbnails":false})";
            QCOMPARE(peer.write(changed), changed.size());
            QVERIFY(peer.commit());
            connect(&privacy, &Privacy::changed, &privacy, [&] { restoredOldValue |= privacy.saveThumbnails(); });
            delay->release.release();
            QTRY_VERIFY_WITH_TIMEOUT(privacy.reuseThumbnails() && privacy.showRecents() && privacy.recordRecents(), 3500);
            QVERIFY(delay->returned.load());
            QVERIFY(!restoredOldValue && !privacy.saveThumbnails());
            QVERIFY(!Privacy::canReuseThumbnails(revision) && !Privacy::canSaveThumbnails(revision));
            QVERIFY(privacy.rememberFolderSorts() && privacy.rememberPluginItems());
            QCOMPARE(contents(prefs), changed);
            return;
        }

        // The stalled poll holds the old value. It must not undo a save made
        // while local I/O is available, even briefly, when it finally returns.
        QSignalSpy refused(&privacy, &Privacy::failed);
        QVERIFY(privacy.m_optionsDeadline.isActive());
        privacy.setShowRecents(false);
        QVERIFY(refused.isEmpty() && !privacy.showRecents());
        // The save read back the current policy. The old read's deadline
        // must not turn off recording or the thumbnail cache underneath it.
        QTest::qWait(privacy.m_optionsDeadline.interval() + 100);
        QVERIFY(!delay->returned.load());
        QVERIFY(privacy.recordRecents() && privacy.reuseThumbnails() && privacy.saveThumbnails());
        QVERIFY(privacy.rememberPluginItems());
        connect(&privacy, &Privacy::changed, &privacy, [&] { restoredOldValue |= privacy.showRecents(); });
        // The next scheduled check still needs a deadline, even if the old
        // reader holds the worker and cannot deliver the peer's change.
        QSignalSpy checks(&privacy.m_optionsRetry, &QTimer::timeout);
        write(prefs, R"({"showRecents":false,"rememberPluginItems":false,"saveThumbnails":false})");
        QTRY_VERIFY_WITH_TIMEOUT(!checks.isEmpty(), 1700);
        QTRY_VERIFY2_WITH_TIMEOUT(optionalWorkOff(privacy),
                                 "The next check must pause optional work while the old read is still blocked", 1700);
        QVERIFY(!delay->returned.load());
        const auto paused = Privacy::thumbnailCacheRevision();
        QVERIFY(!Privacy::canReuseThumbnails(paused) && !Privacy::canSaveThumbnails(paused));
        delay->release.release();
        QTRY_VERIFY_WITH_TIMEOUT(privacy.recordRecents() && privacy.reuseThumbnails(), 3500);
        QVERIFY(delay->returned.load());
        QVERIFY(!privacy.rememberPluginItems() && !privacy.saveThumbnails());
        QVERIFY(!restoredOldValue && !privacy.showRecents());
    }

    void preferencesRefreshWithoutWatchDelivery_data()
    {
        QTest::addColumn<bool>("detachMount");
        QTest::newRow("suppressed-watch-delivery") << false;
        if (qEnvironmentVariable("FOLIO_TEST_PRIVATE_BIND_DETACH") == "1")
            QTest::newRow("detached-bind-view") << true;
    }

    void preferencesRefreshWithoutWatchDelivery()
    {
        QFETCH(bool, detachMount);
        QTemporaryDir profile;
        QVERIFY(profile.isValid());
        const QString config = detachMount ? "/fixture/detach-view" : profile.filePath("config");
        const QString prefs = config + "/folio/privacy.json";
        const QString backing = detachMount ? "/fixture/detach-source" : profile.filePath("offline");
        const QString control = "/fixture/detach-control";
        if (detachMount)
            QVERIFY(isBindAlias(backing, config) && QFileInfo(control).isDir());
        QVERIFY(QDir().mkpath(config + "/folio"));
        const QByteArray saved = R"({"showRecents":true,"loadPlugins":true,"rememberPluginItems":false})";
        write(prefs, saved);
        const auto roots = privacyRoots(config, profile.filePath("state"));
        {
            Privacy initialize(nullptr);
            QVERIFY(QFileInfo(initialize.m_profileMarker).isFile());
        }
        Privacy privacy(nullptr);
        QVERIFY(privacy.showRecents() && privacy.loadPlugins() && privacy.pluginPolicyAtLaunch().load
                && privacy.m_wantReuseThumbnails && privacy.m_wantSaveThumbnails && privacy.rememberFolderSorts());
        auto *watcher = privacy.m_watcher;
        bool watchingPreferences = false;
        QVERIFY(QMetaObject::invokeMethod(watcher, [&] {
            watchingPreferences = watcher->files().contains(prefs);
            if (!detachMount)
                watcher->blockSignals(true);
        }, Qt::BlockingQueuedConnection));
        QVERIFY(watchingPreferences);
        int watchNotices = 0;
        QObject observer;
        connect(watcher, &QFileSystemWatcher::fileChanged, &observer, [&] { ++watchNotices; });
        connect(watcher, &QFileSystemWatcher::directoryChanged, &observer, [&] { ++watchNotices; });
        if (detachMount) {
            write(control + "/detach", "ready");
            QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(prefs), 1500);
        } else {
            QVERIFY(QDir().rename(config, backing));
        }
        QVERIFY(!QFileInfo::exists(prefs) && QFileInfo(privacy.m_profileMarker).isFile());
        QCOMPARE(contents(backing + "/folio/privacy.json"), saved);
        QTRY_VERIFY2_WITH_TIMEOUT(optionalWorkOff(privacy),
                                 "An offline preferences view must be noticed without a file watch signal", 3500);
        QCOMPARE(watchNotices, 0);
        // The outage does not unload or reconfigure already-running plugins.
        QVERIFY(privacy.pluginPolicyAtLaunch().load);

        if (detachMount)
            write(control + "/reattach", "ready");
        else
            QVERIFY(QDir().rename(backing, config));
        QTRY_VERIFY_WITH_TIMEOUT(privacy.showRecents() && privacy.loadPlugins() && privacy.m_wantSaveThumbnails, 3500);
        QVERIFY(privacy.pluginPolicyAtLaunch().load && privacy.rememberFolderSorts() && !privacy.rememberPluginItems());
        QCOMPARE(contents(prefs), saved);
    }

    void missingPrivacyStoreHonorsInheritedPermissions_data()
    {
        QTest::addColumn<bool>("blockPreferences");
        QTest::newRow("preferences-directory") << true;
        QTest::newRow("marker-directory") << false;
    }

    void missingPrivacyStoreHonorsInheritedPermissions()
    {
        if (::geteuid() == 0)
            QSKIP("Directory write restrictions require the ordinary-user desktop test environment");
        QFETCH(bool, blockPreferences);
        QTemporaryDir profile;
        QVERIFY(profile.isValid());
        const QString config = profile.filePath("config"), state = profile.filePath("state");
        const QString folder = config + "/folio", markerDirectory = state + "/folio-privacy-profiles";
        const QString parent = blockPreferences ? config : state;
        const QString blocked = blockPreferences ? folder : markerDirectory;
        QVERIFY(QDir().mkpath(parent) && QDir().mkpath(blockPreferences ? markerDirectory : folder));
        const auto parentName = QFile::encodeName(parent), blockedName = QFile::encodeName(blocked);
        constexpr auto aclName = "system.posix_acl_default";
        const posix_acl_xattr_header header{qToLittleEndian<quint32>(POSIX_ACL_XATTR_VERSION)};
        const posix_acl_xattr_entry entries[] = {
            {qToLittleEndian<quint16>(ACL_USER_OBJ), qToLittleEndian<quint16>(ACL_READ | ACL_EXECUTE), qToLittleEndian<quint32>(ACL_UNDEFINED_ID)},
            {qToLittleEndian<quint16>(ACL_GROUP_OBJ), 0, qToLittleEndian<quint32>(ACL_UNDEFINED_ID)},
            {qToLittleEndian<quint16>(ACL_OTHER), 0, qToLittleEndian<quint32>(ACL_UNDEFINED_ID)},
        };
        QByteArray acl(reinterpret_cast<const char *>(&header), sizeof header);
        acl.append(reinterpret_cast<const char *>(entries), sizeof entries);
        const int installed = ::setxattr(parentName.constData(), aclName, acl.constData(), acl.size(), 0);
        if (installed != 0 && errno == EOPNOTSUPP)
            QSKIP("The test filesystem does not support inherited POSIX ACLs");
        QCOMPARE(installed, 0);
        {
            QTemporaryFile parentProbe(parent + "/write-probe-XXXXXX");
            QVERIFY(parentProbe.open());
            QTemporaryDir inherited(parent + "/inherited-XXXXXX");
            QVERIFY(inherited.isValid());
            QTemporaryFile childProbe(inherited.filePath("write-probe-XXXXXX"));
            QVERIFY(!childProbe.open());
        }
        QVERIFY(!QFileInfo::exists(blocked));
        const auto roots = privacyRoots(config, state);
        Privacy privacy(nullptr);
        QVERIFY2(optionalWorkOff(privacy) && !privacy.pluginPolicyAtLaunch().load,
                 "Write access to the parent is not write access to the eventual store");
        QSignalSpy refused(&privacy, &Privacy::failed);
        privacy.setShowRecents(true);
        QCOMPARE(refused.size(), 1);
        QVERIFY(!QFileInfo::exists(folder + "/privacy.json") && !QFileInfo::exists(privacy.m_profileMarker));

        QCOMPARE(::removexattr(parentName.constData(), aclName), 0);
        if (QFileInfo::exists(blocked)) {
            QCOMPARE(::chmod(blockedName.constData(), 0700), 0);
            QCOMPARE(::removexattr(blockedName.constData(), aclName), 0);
        }
        QTRY_VERIFY_WITH_TIMEOUT(privacy.showRecents() && privacy.loadPlugins() && privacy.m_wantSaveThumbnails, 3500);
        QVERIFY(!privacy.pluginPolicyAtLaunch().load);
        privacy.setShowRecents(false);
        QCOMPARE(refused.size(), 1);
        Privacy reader(nullptr);
        QVERIFY(!reader.showRecents() && reader.saveThumbnails() && reader.pluginPolicyAtLaunch().load);
    }

    void newProfileNeedsBothWritableStores_data()
    {
        QTest::addColumn<bool>("blockBeforeLaunch");
        QTest::newRow("unwritable-preferences-on-launch") << true;
        QTest::newRow("state-write-access-lost-after-launch") << false;
    }

    void newProfileNeedsBothWritableStores()
    {
        if (::geteuid() == 0)
            QSKIP("Directory write restrictions require the ordinary-user desktop test environment");
        QFETCH(bool, blockBeforeLaunch);
        QTemporaryDir profile;
        QVERIFY(profile.isValid());
        const QString config = profile.filePath("config"), state = profile.filePath("state");
        const QString folder = config + "/folio", markerDirectory = state + "/folio-privacy-profiles";
        QVERIFY(QDir().mkpath(folder) && QDir().mkpath(markerDirectory));
        const QString blocked = blockBeforeLaunch ? folder : markerDirectory;
        const QByteArray path = QFile::encodeName(blocked);
        const auto restorePermissions = qScopeGuard([&] { ::chmod(path.constData(), 0700); });
        if (blockBeforeLaunch) {
            QCOMPARE(::chmod(path.constData(), 0500), 0);
            QTemporaryFile probe(blocked + "/write-probe-XXXXXX");
            QVERIFY(!probe.open());
        }
        const auto roots = privacyRoots(config, state);
        Privacy privacy(nullptr);
        if (!blockBeforeLaunch) {
            QVERIFY(privacy.showRecents() && privacy.pluginPolicyAtLaunch().load);
            QCOMPARE(::chmod(path.constData(), 0500), 0);
            QTemporaryFile probe(blocked + "/write-probe-XXXXXX");
            QVERIFY(!probe.open());
        } else {
            QVERIFY2(!privacy.pluginPolicyAtLaunch().load, "A fresh profile without a writable preference store is not ready");
        }
        QTRY_VERIFY_WITH_TIMEOUT(!privacy.showRecents() && !privacy.loadPlugins() && !privacy.m_wantReuseThumbnails
                                 && !privacy.m_wantSaveThumbnails && !privacy.rememberFolderSorts()
                                 && !privacy.rememberPluginItems(), 3500);
        QVERIFY(!QFileInfo::exists(folder + "/privacy.json") && !QFileInfo::exists(privacy.m_profileMarker));
        QCOMPARE(::chmod(path.constData(), 0700), 0);
        QTRY_VERIFY_WITH_TIMEOUT(privacy.showRecents() && privacy.loadPlugins() && privacy.m_wantSaveThumbnails, 3500);
        QCOMPARE(privacy.pluginPolicyAtLaunch().load, !blockBeforeLaunch);
        QSignalSpy refused(&privacy, &Privacy::failed);
        privacy.setShowRecents(false);
        QVERIFY(refused.isEmpty() && !privacy.showRecents());
        Privacy reader(nullptr);
        QVERIFY(!reader.showRecents() && reader.saveThumbnails());
    }

    void unavailableProfileMarkerKeepsPrivacyPolicyOff_data()
    {
        QTest::addColumn<bool>("coldRead");
        QTest::newRow("readable-preferences") << false;
        QTest::newRow("preferences-offline-at-cold-start") << true;
    }

    void unavailableProfileMarkerKeepsPrivacyPolicyOff()
    {
        if (::geteuid() == 0)
            QSKIP("Directory write restrictions require the ordinary-user desktop test environment");
        QFETCH(bool, coldRead);
        QTemporaryDir profile;
        QVERIFY(profile.isValid());
        const QString config = profile.filePath("config"), state = profile.filePath("state");
        const QString folder = config + "/folio", offline = config + "/offline-folio";
        const QString markerDirectory = state + "/folio-privacy-profiles";
        QVERIFY(QDir().mkpath(folder) && QDir().mkpath(markerDirectory));
        const QString options = folder + "/privacy.json";
        const QByteArray stored = R"({"showRecents":false,"loadPlugins":false,"reuseThumbnails":true,"saveThumbnails":false})";
        write(options, stored);
        const QByteArray markerDirectoryName = QFile::encodeName(markerDirectory);
        QCOMPARE(::chmod(markerDirectoryName.constData(), 0500), 0);
        const auto restorePermissions = qScopeGuard([&] { ::chmod(markerDirectoryName.constData(), 0700); });
        QTemporaryFile probe(markerDirectory + "/write-probe-XXXXXX");
        QVERIFY(!probe.open());
        const auto roots = privacyRoots(config, state);

        Privacy existing(nullptr);
        QCOMPARE(contents(options), stored);
        const QString marker = existing.m_profileMarker;
        QVERIFY(!QFileInfo::exists(marker));
        if (coldRead) {
            QVERIFY(QDir().rename(folder, offline));
            Privacy fresh(nullptr);
            QVERIFY2(!fresh.pluginPolicyAtLaunch().load && !fresh.showRecents() && !fresh.m_wantReuseThumbnails
                     && !fresh.m_wantSaveThumbnails && !fresh.rememberFolderSorts() && !fresh.rememberPluginItems(),
                     "A cold launch must not use new-profile defaults when the state directory cannot record evidence");
            QSignalSpy refused(&fresh, &Privacy::failed);
            fresh.setShowRecents(true);
            QCOMPARE(refused.size(), 1);
            QVERIFY(!QFileInfo::exists(folder));
            QVERIFY(QDir().rename(offline, folder));
        } else {
            QVERIFY2(!existing.m_wantReuseThumbnails && !existing.rememberFolderSorts(),
                     "Do not enable optional use of storage for preferences without an independent marker");
        }

        QCOMPARE(::chmod(markerDirectoryName.constData(), 0700), 0);
        QTRY_VERIFY_WITH_TIMEOUT(existing.m_wantReuseThumbnails, 3500);
        QVERIFY(QFileInfo(marker).isFile() && QFileInfo(marker).size() == 0);
        QVERIFY(!existing.pluginPolicyAtLaunch().load && !existing.showRecents() && !existing.m_wantSaveThumbnails);
        QCOMPARE(contents(options), stored);
    }

    void savedOptionsStayPrivateWithSharedXdgRoots_data()
    {
        QTest::addColumn<int>("layout");
        QTest::newRow("same-root") << int(Direct);
        QTest::newRow("symlink-to-root") << int(Symlink);
        QTest::newRow("independent-link-chain") << int(LinkChain);
        if (qEnvironmentVariable("FOLIO_TEST_PRIVATE_BIND_ALIAS") == "1")
            QTest::newRow("bind-to-root") << int(Bind);
        if (qEnvironmentVariable("FOLIO_TEST_PRIVATE_BIND_PARENTS") == "1")
            QTest::newRow("distinct-bind-parents") << int(BindParents);
    }

    void savedOptionsStayPrivateWithSharedXdgRoots()
    {
        QFETCH(int, layout);
        if (layout == BindParents) {
            checkIndependentBindParents();
            return;
        }
        QTemporaryDir profile(layout == Bind ? "/fixture/alias-source/privacy-XXXXXX" : QDir::tempPath() + "/privacy-XXXXXX");
        QVERIFY(profile.isValid());
        const QString config = profile.filePath("xdg");
        const QString state = layout == Bind ? "/fixture/alias-view/" + QFileInfo(profile.path()).fileName() + "/xdg"
                            : layout == Symlink || layout == LinkChain ? profile.filePath("state-link") : config;
        QVERIFY(QDir().mkpath(config));
        if (layout == Symlink)
            QVERIFY(QFile::link(config, state));
        if (layout == LinkChain) {
            const QString alias = profile.filePath("config-alias");
            QVERIFY(QFile::link(config, alias));
            QVERIFY(QFile::link(alias, state));
        }
        if (layout == Bind)
            QVERIFY(isBindAlias(config, state));
        const auto roots = privacyRoots(config, state);
        QDir dir(config);
        const QString path = dir.filePath("folio/privacy.json");
        {
            Privacy fresh(nullptr);
            QVERIFY(fresh.showRecents() && fresh.pluginPolicyAtLaunch().load && fresh.saveThumbnails());
            fresh.setShowRecents(false);
            fresh.setPluginOption("loadPlugins", false);
            fresh.setSaveThumbnails(false);
            QVERIFY(!fresh.showRecents() && !fresh.loadPlugins() && !fresh.saveThumbnails());
        }
        const QByteArray saved = contents(path);
        QVERIFY(!saved.isEmpty());
        QVERIFY(dir.rename("folio", "offline-folio"));
        {
            Privacy unavailable(nullptr);
            QVERIFY2(!unavailable.pluginPolicyAtLaunch().load && !unavailable.showRecents() && !unavailable.reuseThumbnails()
                     && !unavailable.saveThumbnails() && !unavailable.rememberFolderSorts() && !unavailable.rememberPluginItems(),
                     "Losing the Folio directory must not restore any new-profile defaults");
            QSignalSpy refused(&unavailable, &Privacy::failed);
            unavailable.setShowRecents(true);
            QCOMPARE(refused.size(), 1);
            QVERIFY(!QFileInfo::exists(dir.filePath("folio")));
        }
        QVERIFY(dir.rename("offline-folio", "folio"));
        Privacy recovered(nullptr);
        QVERIFY(!recovered.pluginPolicyAtLaunch().load && !recovered.showRecents() && !recovered.saveThumbnails());
        QVERIFY(recovered.reuseThumbnails());
        QCOMPARE(contents(path), saved);
    }

    void overlappingXdgStateFailsClosed_data()
    {
        QTest::addColumn<int>("layout");
        QTest::newRow("state-inside-folio") << int(Direct);
        QTest::newRow("symlink-into-folio") << int(Symlink);
        QTest::newRow("symlink-out-of-folio") << int(LinkOut);
        QTest::newRow("symlink-chain-through-folio") << int(LinkChainThroughFolio);
        QTest::newRow("dot-in-missing-path") << int(DotInMissingPath);
        if (qEnvironmentVariable("FOLIO_TEST_PRIVATE_BIND_ALIAS") == "1") {
            QTest::newRow("bind-into-folio") << int(Bind);
            QTest::newRow("bind-into-missing-folio") << int(BindMissing);
        }
    }

    void overlappingXdgStateFailsClosed()
    {
        QFETCH(int, layout);
        const bool mounted = layout == Bind || layout == BindMissing;
        const bool missingWithDot = layout == DotInMissingPath;
        QTemporaryDir profile(mounted ? "/fixture/alias-source/privacy-XXXXXX" : QDir::tempPath() + "/privacy-XXXXXX");
        QVERIFY(profile.isValid());
        const QString config = profile.filePath(missingWithDot ? "future/config" : "config"), nested = config + "/folio/state";
        const QString aliasConfig = "/fixture/alias-view/" + QFileInfo(profile.path()).fileName() + "/config";
        const bool linksOut = layout == LinkOut || layout == LinkChainThroughFolio;
        const QString state = mounted ? aliasConfig + "/folio/state"
                            : layout == Symlink || layout == LinkChainThroughFolio ? profile.filePath("state-link")
                            : missingWithDot ? profile.path() + "/future/./config/folio/state" : nested;
        if (!missingWithDot)
            QVERIFY(QDir().mkpath(layout == BindMissing ? config : linksOut ? config + "/folio" : nested));
        if (layout == Symlink)
            QVERIFY(QFile::link(nested, state));
        if (linksOut) {
            QVERIFY(QDir().mkpath(profile.filePath("outside-state")));
            QVERIFY(QFile::link(profile.filePath("outside-state"), nested));
            if (layout == LinkChainThroughFolio)
                QVERIFY(QFile::link(nested, state));
        }
        if (mounted)
            QVERIFY(isBindAlias(config, aliasConfig));
        const auto roots = privacyRoots(config, state);
        Privacy privacy(nullptr);
        QVERIFY2(!privacy.pluginPolicyAtLaunch().load && !privacy.showRecents() && !privacy.saveThumbnails(),
                 "An overlapping state root must not supply new-profile defaults");
        QSignalSpy refused(&privacy, &Privacy::failed);
        privacy.setShowRecents(true);
        QCOMPARE(refused.size(), 1);
        QVERIFY(!QFileInfo::exists(config + "/folio/privacy.json"));
        if (layout == BindMissing || missingWithDot)
            QVERIFY(!QFileInfo::exists(config + "/folio"));
    }

    void turningOffRecentsClearsOpenViewsAndDoesNotReadHistory()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString file = home.filePath("document.txt");
        write(file, "document");
        const QByteArray history = recentBookmark(file);
        const QString xbel = FolderModel::recentFile();
        seedFolioRecents(history);

        Places places(home.path());
        const auto showingRecents = [&] {
            const auto views = places.views();
            return std::any_of(views.begin(), views.end(), [](const QVariant &row) {
                return row.toMap().value("path") == FolderModel::recentPath();
            });
        };
        FolderModel first, second;
        QVERIFY(showingRecents());
        first.setPath(FolderModel::recentPath());
        second.setPath(FolderModel::recentPath());
        QTRY_COMPARE(first.count(), 1);
        QTRY_COMPARE(second.count(), 1);
        first.selectOnly(0);

        writeOption("showRecents", false);
        QTRY_VERIFY_WITH_TIMEOUT(!showingRecents(), 1000);
        QCOMPARE(first.count(), 0);
        QCOMPARE(second.count(), 0);
        QVERIFY(first.selectedPaths().isEmpty());
        QVERIFY(!first.loading());
        const auto views = places.views();
        QCOMPARE(views.size(), 1);
        QCOMPARE(views.first().toMap().value("icon").toString(), QString("trash"));

        // Prove the reader doesn't open XBEL, not just that it drops the rows.
        const int observer = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        QVERIFY(observer >= 0);
        const auto closeObserver = qScopeGuard([&] { ::close(observer); });
        QVERIFY(inotify_add_watch(observer, QFile::encodeName(xbel).constData(), IN_OPEN) >= 0);
        QVERIFY(FolderModel::listRecent(xbel, false).isEmpty());
        FolderModel fresh;
        fresh.setPath(FolderModel::recentPath());
        fresh.setQuery("document");
        fresh.setQuery({});
        fresh.reload();
        QVERIFY(FolderModel::listingPool().waitForDone(1000));
        QCoreApplication::processEvents();
        QCOMPARE(fresh.count(), 0);
        char events[1024];
        QCOMPARE(::read(observer, events, sizeof(events)), ssize_t(-1));
        QCOMPARE(errno, EAGAIN);
        QCOMPARE(contents(xbel), history);

        writeOption("showRecents", true);
        QTRY_VERIFY(showingRecents());
        QTRY_COMPARE(first.count(), 1);
        QTRY_COMPARE(second.count(), 1);
        QTRY_COMPARE(fresh.count(), 1);
        QVERIFY(::read(observer, events, sizeof(events)) > 0);
    }

    void recentsOptOutRemovesWatches_data()
    {
        QTest::addColumn<bool>("directory");
        QTest::newRow("regular-index") << false;
        QTest::newRow("directory-at-index-path") << true;
    }

    void recentsOptOutRemovesWatches()
    {
        QFETCH(bool, directory);
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString xbel = FolderModel::recentFile();
        const QString file = home.filePath("file.txt");
        write(file, "file");
        QVERIFY(QDir().mkpath(QFileInfo(xbel).absolutePath()));
        if (directory)
            QVERIFY(QDir().mkdir(xbel));
        else
            write(xbel, recentBookmark(file));

        auto &privacy = Privacy::instance();
        const auto restore = qScopeGuard([&] { privacy.setShowRecents(true); });
        QVERIFY(Privacy::recentsAllowed());
        FolderModel model;
        model.setPath(FolderModel::recentPath());
        QTRY_VERIFY(!model.loading());
        if (!directory)
            QCOMPARE(model.m_watcher.files(), QStringList{xbel});

        privacy.setShowRecents(false);
        QVERIFY(!Privacy::recentsAllowed());
        QVERIFY(model.m_watcher.files().isEmpty());
        QVERIFY(model.m_watcher.directories().isEmpty());
        QCOMPARE(model.count(), 0);
        privacy.setShowRecents(true);
        if (directory)
            QVERIFY(!model.m_watcher.directories().contains(xbel));
        else
            QCOMPARE(model.m_watcher.files(), QStringList{xbel});
    }

    void desktopFallbackTracksReplacementsUntilRecordingIsDisabled_data()
    {
        QTest::addColumn<bool>("removeFirst");
        QTest::newRow("atomic-replacement") << false;
        QTest::newRow("delete-and-recreate") << true;
    }

    void desktopFallbackTracksReplacementsUntilRecordingIsDisabled()
    {
        QFETCH(bool, removeFirst);
        if (::geteuid() == 0)
            QSKIP("Requires a user that cannot write through directory permissions");
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const auto original = options();
        const auto restore = qScopeGuard([&] { applyOptions(original); });
        auto defaults = original;
        defaults.insert("showRecents", true);
        defaults.remove("recordRecents");
        applyOptions(defaults);

        const QString first = home.filePath("first.txt"), second = home.filePath("second.txt");
        write(first, "first");
        write(second, "second");
        const QString shared = FolderModel::desktopRecentFile(), owned = FolderModel::recentFile();
        const QString dir = QFileInfo(owned).absolutePath();
        QVERIFY(QDir().mkpath(dir));
        const auto writable = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
        const auto restorePermissions = qScopeGuard([&] { QFile::setPermissions(dir, writable); });
        QVERIFY(QFile::setPermissions(dir, writable & ~QFileDevice::WriteOwner));
        write(shared, recentBookmark(first));

        FolderModel model;
        model.setPath(FolderModel::recentPath());
        const auto listed = [&] { return model.index(0, 0).data(FolderModel::PathRole).toString(); };
        QTRY_COMPARE(listed(), first);
        QVERIFY(!QFileInfo::exists(owned));
        // Desktop writers may replace the XBEL, or leave it absent for a
        // while. In both cases follow the new file without refreshing.
        for (const QString &path : {second, first}) {
            if (removeFirst) {
                QVERIFY(QFile::remove(shared));
                QTRY_COMPARE_WITH_TIMEOUT(model.count(), 0, 1500);
                QVERIFY(!QFileInfo::exists(shared));
            }
            QSaveFile update(shared);
            const auto history = recentBookmark(path);
            QVERIFY(update.open(QIODevice::WriteOnly));
            QCOMPARE(update.write(history), history.size());
            QVERIFY(update.commit());
            QTRY_COMPARE_WITH_TIMEOUT(listed(), path, 1500);
            QVERIFY(!QFileInfo::exists(owned));
        }

        Privacy::instance().setRecordRecents(false);
        QVERIFY(Privacy::recentsAllowed());
        QTRY_COMPARE(model.count(), 0);
        QVERIFY(!model.m_watcher.files().contains(shared));
        QVERIFY(!model.m_watcher.directories().contains(home.path()));
        QVERIFY(!QFileInfo::exists(owned));
        QCOMPARE(contents(shared), recentBookmark(first));
    }

    void folioHistoryNeverAliasesDesktop_data()
    {
        QTest::addColumn<QString>("operation");
        QTest::newRow("read") << QString("read");
        QTest::newRow("record") << QString("record");
        QTest::newRow("clear") << QString("clear");
    }

    void folioHistoryNeverAliasesDesktop()
    {
        QFETCH(QString, operation);
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString shared = FolderModel::desktopRecentFile(), owned = FolderModel::recentFile();
        QCOMPARE(QFileInfo(shared).absolutePath(), home.path());
        QVERIFY(QFile::link(home.path(), home.filePath("folio")));
        const auto unlinkAlias = qScopeGuard([&] { QFile::remove(home.filePath("folio")); });
        const QString document = home.filePath("document.txt"), next = home.filePath("next.txt");
        write(document, "document");
        write(next, "next");
        const auto history = recentBookmark(document);
        write(shared, history);
        QCOMPARE(QFileInfo(owned).canonicalFilePath(), QFileInfo(shared).canonicalFilePath());
        QVERIFY(Privacy::recentsAllowed());
        QVERIFY(Privacy::mayRecordRecents(Privacy::recentRecordingRevision()));
        if (operation == "read")
            QVERIFY(FolderModel::listRecent(owned, false).isEmpty());
        else if (operation == "record")
            QVERIFY(!FolderModel::recordRecent(next));
        else
            QVERIFY(!FolderModel::clearRecent());
        QCOMPARE(contents(shared), history);
        QCOMPARE(contents(document), QByteArray("document"));
        QCOMPARE(contents(next), QByteArray("next"));
    }

    void startupFolderOnlyAppliesToAPathlessFilesLaunch()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath("Start here"));
        const QString start = dir.filePath("Start here"), file = dir.filePath("example.txt");
        write(file, "example");
        QString selected;
        QCOMPARE(Windows::startPath({}, &selected), QDir::homePath());

        QSettings settings;
        settings.setValue("startFolder", start);
        settings.sync();
        QCOMPARE(Windows::startPath({}, &selected), start);
        QVERIFY(selected.isEmpty());
        QCOMPARE(Windows::startPath(dir.path(), &selected), dir.path());
        QCOMPARE(Windows::startPath(QUrl::fromLocalFile(file).toString(), &selected), dir.path());
        QCOMPARE(selected, QString("example.txt"));
        QCOMPARE(Windows::startPath(dir.filePath("missing"), &selected), QDir::homePath());

        QVERIFY(QDir().rmdir(start));
        QCOMPARE(Windows::startPath({}, &selected), QDir::homePath());
        QCOMPARE(settings.value("startFolder").toString(), start);
    }

    void settingsStartupFolderCanBeSavedAndReset()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString child = dir.filePath("Start here");
        QVERIFY(QDir().mkdir(child));
        FolioWindowFixture f(dir.path(), dir.path(), "list", QSize(875, 600), 1);
        QVERIFY(f.ready);
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(f.window));
        auto *dialog = settingsDialog(f.window);
        auto *field = dialog->findChild<QQuickItem *>("startFolder");
        QVERIFY(tabToSetting(f.window, field));
        QVERIFY(field->setProperty("text", child));
        QTest::keyClick(f.window, Qt::Key_Return);
        QCOMPARE(Windows::startPath({}, nullptr), child);
        QCOMPARE(f.backend->path(), dir.path());

        QVERIFY(field->setProperty("text", dir.filePath("missing")));
        QTest::keyClick(f.window, Qt::Key_Return);
        QVERIFY(!dialog->property("errorMessage").toString().isEmpty());
        QCOMPARE(Windows::startPath({}, nullptr), child);

        QVERIFY(tabToSetting(f.window, dialog->findChild<QQuickItem *>("useCurrentStartFolder")));
        QTest::keyClick(f.window, Qt::Key_Return);
        QCOMPARE(Windows::startPath({}, nullptr), dir.path());
        QCOMPARE(field->property("text").toString(), dir.path());
        QVERIFY(dialog->property("errorMessage").toString().isEmpty());

        QVERIFY(tabToSetting(f.window, dialog->findChild<QQuickItem *>("resetStartFolder")));
        QTest::keyClick(f.window, Qt::Key_Return);
        QCOMPARE(Windows::startPath({}, nullptr), QDir::homePath());
        QVERIFY(field->property("text").toString().isEmpty());
    }

    void settingsNewWindowViewLeavesOpenWindowsAndTheChooserAlone()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        write(dir.filePath("photo.txt"), "photo");
        FolioWindowFixture f(dir.path(), dir.path(), "list", QSize(875, 600), 1);
        QVERIFY(f.ready);
        // The window saves its last-used view after a short delay. Let that
        // land first, or the new window below could save its own default.
        QTRY_COMPARE(QSettings().value("viewMode").toString(), QString("list"));
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(f.window));
        auto *dialog = settingsDialog(f.window);
        auto *view = dialog->findChild<QQuickItem *>("newWindowView");
        QVERIFY(tabToSetting(f.window, view));
        QTest::keyClick(f.window, Qt::Key_Return);
        auto *menu = dialog->findChild<QObject *>("newWindowViewMenu");
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *grid = menuItemAt(menu, 3);
        QVERIFY(grid);
        QCOMPARE(grid->property("text").toString(), QString("Grid"));
        clickItem(f.window, grid);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QCOMPARE(QSettings().value("newWindowView").toString(), QString("grid"));
        QCOMPARE(f.pane->property("viewMode").toString(), QString("list"));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!settingsDialog(f.window));

        const auto beforeFiles = QGuiApplication::topLevelWindows();
        QTest::keyClick(f.window, Qt::Key_N, Qt::ControlModifier);
        QTRY_VERIFY(f.windows->latest() != f.backend);
        QCOMPARE(f.windows->latest()->path(), dir.path());
        auto *files = newQuickWindow(beforeFiles);
        QVERIFY(files);
        QCOMPARE(files->property("viewMode").toString(), QString("grid"));
        QCOMPARE(files->property("activePane").value<QQuickItem *>()->property("viewMode").toString(), QString("grid"));
        // Opening the pinned Files view must not replace the legacy last-used
        // view shared with the file chooser.
        QTRY_COMPARE(QSettings().value("viewMode").toString(), QString("list"));
        ChooserRequest request;
        request.title = "Open a file";
        request.folder = dir.path();
        QList<uint> replies;
        ChooserDialog chooser(request, ":1.1", [&](uint code, const QVariantMap &) { replies << code; });
        const auto beforeChooser = QGuiApplication::topLevelWindows();
        auto *backend = f.windows->open(request.folder, {}, &chooser);
        QVERIFY(backend);
        auto *window = newQuickWindow(beforeChooser);
        QVERIFY(window);
        QCOMPARE(backend->path(), request.folder);
        QCOMPARE(window->property("viewMode").toString(), QString("list"));
        QVERIFY(replies.isEmpty());
        window->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    void settingsCanReplaceAutomaticThumbnailsWithIcons_data()
    {
        QTest::addColumn<QString>("view");
        QTest::newRow("columns") << QString("columns");
        QTest::newRow("list") << QString("list");
        QTest::newRow("grid") << QString("grid");
    }

    void settingsCanReplaceAutomaticThumbnailsWithIcons()
    {
        QFETCH(QString, view);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QImage photo(48, 32, QImage::Format_RGB32);
        photo.fill(Qt::red);
        QVERIFY(photo.save(dir.filePath("a.png")));
        QVERIFY(photo.save(dir.filePath("b.png")));
        write(dir.filePath("notes.md"), "A text page");
        FolioWindowFixture f(dir.path(), dir.path(), view, QSize(1280, 800), 3);
        QVERIFY(f.ready);
        QTRY_VERIFY(showsThumbnail(f.pane));
        const auto before = contents(optionsFile());
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(f.window));
        auto *toggle = settingsDialog(f.window)->findChild<QQuickItem *>("fileThumbnails");
        QVERIFY(tabToSetting(f.window, toggle));
        QVERIFY(toggle->property("checked").toBool());
        QTest::keyClick(f.window, Qt::Key_Space);
        QTRY_VERIFY(!toggle->property("checked").toBool());
        QTRY_VERIFY(!showsThumbnail(f.pane));
        QVERIFY(QSettings().contains("fileThumbnails"));
        QVERIFY(!QSettings().value("fileThumbnails").toBool());
        QCOMPARE(contents(optionsFile()), before);

        QTest::keyClick(f.window, Qt::Key_Space);
        QTRY_VERIFY(toggle->property("checked").toBool());
        QTRY_VERIFY(showsThumbnail(f.pane));
        QCOMPARE(contents(optionsFile()), before);
    }

    void slowGeneralRefreshKeepsEventLoopResponsive_data()
    {
        QTest::addColumn<bool>("automatic");
        QTest::newRow("settings") << false;
        QTest::newRow("file-watch") << true;
    }

    void slowGeneralRefreshKeepsEventLoopResponsive()
    {
        QFETCH(bool, automatic);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        FolioWindowFixture f(dir.path(), dir.path(), "list", QSize(875, 600), 0);
        QVERIFY(f.ready);
        auto &general = GeneralSettings::instance();
        QSettings settings;
        settings.setValue("startFolder", dir.path());
        settings.setValue("newWindowView", QString("last"));
        settings.sync();
        general.reload();
        QTRY_COMPARE(general.startFolder(), dir.path());
        QTRY_COMPARE(general.newWindowView(), QString("last"));

        const auto delay = std::make_shared<DelayedPreferencesOpen>();
        const auto unblock = holdGeneralRead(delay);
        settings.setValue("startFolder", QVariant::fromValue(GeneralFolderProbe{dir.filePath("old")}));
        settings.sync();
        QCOMPARE(settings.status(), QSettings::NoError);
        if (!automatic)
            QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(delay->entered.load());
        if (!automatic)
            QTRY_VERIFY(settingsDialog(f.window));
        bool tick = false;
        QObject context;
        QTimer::singleShot(0, &context, [&tick] { tick = true; });
        QTRY_VERIFY(tick);
        QVERIFY2(!delay->returned.load(), "The UI stopped processing events until the General read finished");

        QVERIFY(general.setStartFolder({}).isEmpty());
        QSignalSpy changes(&general, &GeneralSettings::startFolderChanged);
        settings.setValue("newWindowView", QString("grid"));
        settings.sync();
        general.reload();
        general.reload();
        delay->release.release();
        QTRY_COMPARE(general.newWindowView(), QString("grid"));
        QVERIFY(delay->returned.load());
        QVERIFY(general.startFolder().isEmpty());
        QCOMPARE(changes.size(), 0);
    }

    void lateNewWindowView_data()
    {
        QTest::addColumn<QString>("saved");
        QTest::addColumn<Qt::Key>("key");
        QTest::addColumn<bool>("local");
        QTest::addColumn<QString>("expected");
        QTest::newRow("fixed") << QString("grid") << Qt::Key_unknown << false << QString("grid");
        QTest::newRow("changed") << QString("grid") << Qt::Key_1 << false << QString("columns");
        QTest::newRow("reselected") << QString("grid") << Qt::Key_2 << false << QString("list");
        QTest::newRow("unchanged") << QString("last") << Qt::Key_unknown << false << QString("list");
        QTest::newRow("saved-locally") << QString("grid") << Qt::Key_unknown << true << QString("list");
    }

    void lateNewWindowView()
    {
        QFETCH(QString, saved);
        QFETCH(Qt::Key, key);
        QFETCH(bool, local);
        QFETCH(QString, expected);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto &general = GeneralSettings::instance();
        QVERIFY(general.setNewWindowView("last").isEmpty());
        QSettings settings;
        settings.setValue("viewMode", QString("list"));
        settings.setValue("startFolder", dir.filePath("before"));
        settings.sync();
        FolioWindowFixture f(dir.path(), dir.path(), "list", QSize(875, 600), 0);
        QVERIFY(f.ready);
        QTRY_COMPARE(general.startFolder(), dir.filePath("before"));

        const auto delay = std::make_shared<DelayedPreferencesOpen>();
        const auto unblock = holdGeneralRead(delay);
        settings.setValue("startFolder", QVariant::fromValue(GeneralFolderProbe{dir.path()}));
        if (!local)
            settings.setValue("newWindowView", saved);
        settings.sync();
        QCOMPARE(settings.status(), QSettings::NoError);
        const auto before = QGuiApplication::topLevelWindows();
        QVERIFY(f.windows->open(dir.path()));
        auto *window = newQuickWindow(before);
        QVERIFY(window);
        QTRY_VERIFY(delay->entered.load());
        QTRY_VERIFY(window->property("settled").toBool());
        auto *pane = window->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        QCOMPARE(pane->property("viewMode").toString(), QString("list"));
        if (local)
            QVERIFY(general.setNewWindowView(saved).isEmpty());
        if (key != Qt::Key_unknown) {
            window->requestActivate();
            QVERIFY(QTest::qWaitForWindowFocused(window));
            QTest::keyClick(window, key, Qt::ControlModifier);
            QCOMPARE(pane->property("viewMode").toString(), expected);
        }
        QVERIFY(!delay->returned.load());
        delay->release.release();
        QTRY_COMPARE(general.startFolder(), dir.path());
        QCOMPARE(general.newWindowView(), saved);
        QCOMPARE(window->property("viewMode").toString(), expected);
        QCOMPARE(pane->property("viewMode").toString(), expected);

        // Even a first read that matched the cache ends the startup choice.
        settings.setValue("newWindowView", saved == "grid" ? "last" : "grid");
        settings.sync();
        general.reload();
        QTRY_VERIFY(general.newWindowView() != saved);
        QCOMPARE(window->property("viewMode").toString(), expected);
        QCOMPARE(pane->property("viewMode").toString(), expected);
        QCOMPARE(f.pane->property("viewMode").toString(), QString("list"));
    }

    void generalRefreshLeavesAnUnsubmittedFolderAlone()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        FolioWindowFixture f(dir.path(), dir.path(), "list", QSize(875, 600), 0);
        QVERIFY(f.ready);
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(f.window));
        auto *field = settingsDialog(f.window)->findChild<QQuickItem *>("startFolder");
        QVERIFY(tabToSetting(f.window, field));
        QTest::keyClick(f.window, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(f.window, Qt::Key_X);
        QCOMPARE(field->property("text").toString(), QString("x"));
        QSettings settings;
        settings.setValue("startFolder", dir.path());
        settings.sync();
        auto &general = GeneralSettings::instance();
        general.reload();
        QTRY_COMPARE(general.startFolder(), dir.path());
        QCOMPARE(field->property("text").toString(), QString("x"));
    }

    void newWindowsAndSettingsPickUpSavedGeneralChoices()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        FolioWindowFixture f(dir.path(), dir.path(), "list", QSize(875, 600), 0);
        QVERIFY(f.ready);
        QSettings settings;
        settings.setValue("newWindowView", QString("grid"));
        settings.sync();

        const auto before = QGuiApplication::topLevelWindows();
        QVERIFY(f.windows->open(dir.path()));
        auto *newWindow = newQuickWindow(before);
        QVERIFY(newWindow);
        QTRY_COMPARE(newWindow->property("viewMode").toString(), QString("grid"));
        QCOMPARE(f.pane->property("viewMode").toString(), QString("list"));
        newWindow->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

        settings.setValue("fileThumbnails", false);
        settings.setValue("startFolder", dir.path());
        settings.sync();
        f.window->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(f.window));
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(f.window));
        auto *dialog = settingsDialog(f.window);
        auto *folder = dialog->findChild<QQuickItem *>("startFolder");
        auto *thumbnails = dialog->findChild<QQuickItem *>("fileThumbnails");
        QVERIFY(folder && thumbnails);
        QTRY_COMPARE(folder->property("text").toString(), dir.path());
        QTRY_VERIFY(!thumbnails->property("checked").toBool());
    }

    void openWindowsFollowGeneralChoicesSavedElsewhere()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QImage photo(48, 32, QImage::Format_RGB32);
        photo.fill(Qt::red);
        QVERIFY(photo.save(dir.filePath("a.png")));
        FolioWindowFixture f(dir.path(), dir.path(), "grid", QSize(1280, 800), 1);
        QVERIFY(f.ready);
        QTRY_VERIFY(showsThumbnail(f.pane));

        // Files in another process, or the file chooser, saves a choice
        // while this window stays open.
        QSettings settings;
        settings.setValue("fileThumbnails", false);
        settings.sync();
        QTRY_VERIFY(!showsThumbnail(f.pane));
        settings.setValue("fileThumbnails", true);
        settings.sync();
        QTRY_VERIFY(showsThumbnail(f.pane));
    }

    void generalSavesMatchingTheCacheOverrideAPendingRefresh()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto &general = GeneralSettings::instance();
        QVERIFY(general.setStartFolder({}).isEmpty());
        QVERIFY(general.setNewWindowView("last").isEmpty());
        QVERIFY(general.setFileThumbnails(true).isEmpty());

        // A peer changed all three choices. Reaffirm the displayed values
        // before the event loop can deliver the new snapshot.
        QSettings settings;
        settings.setValue("startFolder", dir.path());
        settings.setValue("newWindowView", QString("grid"));
        settings.setValue("fileThumbnails", false);
        settings.sync();
        QCOMPARE(settings.status(), QSettings::NoError);
        general.reload();
        QSignalSpy folders(&general, &GeneralSettings::startFolderChanged);
        QSignalSpy views(&general, &GeneralSettings::newWindowViewChanged);
        QSignalSpy thumbnails(&general, &GeneralSettings::fileThumbnailsChanged);
        QVERIFY(general.setStartFolder({}).isEmpty());
        QVERIFY(general.setNewWindowView("last").isEmpty());
        QVERIFY(general.setFileThumbnails(true).isEmpty());
        settings.sync();
        QVERIFY(settings.value("startFolder").toString().isEmpty());
        QCOMPARE(settings.value("newWindowView").toString(), QString("last"));
        QVERIFY(settings.value("fileThumbnails").toBool());
        QVERIFY(folders.isEmpty() && views.isEmpty() && thumbnails.isEmpty());
    }

    void generalChoicesReachAProcessStartedLater()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto &general = GeneralSettings::instance();
        const auto restore = qScopeGuard([&general] {
            general.setStartFolder({});
            general.setNewWindowView("last");
            general.setFileThumbnails(true);
        });
        QVERIFY(general.setStartFolder(dir.path()).isEmpty());
        QVERIFY(general.setNewWindowView("grid").isEmpty());
        QVERIFY(general.setFileThumbnails(false).isEmpty());

        // Reset the cached choices before restoring the file. Otherwise the
        // assertions could pass before the asynchronous reload even starts.
        const QString conf = QSettings().fileName();
        const QByteArray saved = contents(conf);
        QVERIFY(!saved.isEmpty());
        QVERIFY(general.setStartFolder({}).isEmpty());
        QVERIFY(general.setNewWindowView("last").isEmpty());
        QVERIFY(general.setFileThumbnails(true).isEmpty());

        // Force QSettings to parse the saved bytes as a new process would.
        QSaveFile rewrite(conf);
        QVERIFY(rewrite.open(QIODevice::WriteOnly));
        QCOMPARE(rewrite.write(saved), saved.size());
        QVERIFY(rewrite.commit());
        QFile file(conf);
        QVERIFY(file.open(QIODevice::ReadWrite));
        QVERIFY(file.setFileTime(QDateTime::currentDateTimeUtc().addSecs(5), QFileDevice::FileModificationTime));
        file.close();

        QString selected;
        QVERIFY2(Windows::startPath({}, &selected) == dir.path(), saved.constData());
        general.reload();
        QTRY_COMPARE(general.startFolder(), dir.path());
        QTRY_COMPARE(general.newWindowView(), QString("grid"));
        QTRY_VERIFY(!general.fileThumbnails());
    }

    void settingsGeneralUsesTheActivePane()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        write(home.filePath("visible.txt"), "visible");
        write(home.filePath(".hidden.txt"), "hidden");
        FolioWindowFixture f(home.path(), home.path(), "grid", QSize(875, 600), 1, 2);
        QVERIFY(f.ready && f.rightBackend);
        QCOMPARE(f.window->property("activePane").value<QQuickItem *>(), f.rightPane);
        QVERIFY(f.leftPane->setProperty("zoom", 1.25));
        QVERIFY(f.rightPane->setProperty("zoom", 1.5));
        const auto before = contents(optionsFile());

        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(f.window));
        auto *dialog = settingsDialog(f.window);
        QCOMPARE(dialog->property("section").toString(), QString("general"));
        QVERIFY(!dialog->findChild<QQuickItem *>("foldersFirst"));
        QVERIFY(tabToSetting(f.window, dialog->findChild<QQuickItem *>("showHiddenFiles")));
        QTest::keyClick(f.window, Qt::Key_Space);
        QTRY_COMPARE(f.rightBackend->folder()->count(), 2);
        QCOMPARE(f.leftBackend->folder()->count(), 1);
        QVERIFY(f.rightBackend->folder()->showHidden() && !f.leftBackend->folder()->showHidden());

        QVERIFY(tabToSetting(f.window, dialog->findChild<QQuickItem *>("resetGridZoom")));
        QTest::keyClick(f.window, Qt::Key_Return);
        QCOMPARE(f.rightPane->property("zoom").toReal(), qreal(1));
        QCOMPARE(f.leftPane->property("zoom").toReal(), qreal(1.25));
        QCOMPARE(contents(optionsFile()), before);
        QVERIFY(tabToSetting(f.window, dialog->findChild<QQuickItem *>("settingsDone")));
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_VERIFY(!settingsDialog(f.window));
        QTRY_VERIFY(f.rightPane->hasActiveFocus());
    }

    void sidebarSettingsTogglesRecents()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString file = home.filePath("document.txt");
        write(file, "document");
        seedFolioRecents(recentBookmark(file));
        FolioWindowFixture f(home.path(), home.path(), "list", QSize(875, 600), 2);
        QVERIFY(f.ready);
        QQuickItem *buttons = findViewButtons(f.sidebar);
        QVERIFY(buttons);
        QQuickItem *button = buttons->findChild<QQuickItem *>("settingsButton");
        QVERIFY(button);
        QCOMPARE(button->property("glyph").toString(), QString("settings"));
        QCOMPARE(button->property("text").toString(), QString("Settings"));

        f.backend->navigate(FolderModel::recentPath());
        QTRY_COMPARE(f.backend->folder()->count(), 1);
        clickItem(f.window, button);
        QTRY_VERIFY(settingsDialog(f.window));
        auto *dialog = settingsDialog(f.window);
        QCOMPARE(dialog->property("section").toString(), QString("general"));
        auto *privacyTab = dialog->findChild<QQuickItem *>("privacyTab");
        QVERIFY(privacyTab);
        clickItem(f.window, privacyTab);
        QTRY_COMPARE(dialog->property("section").toString(), QString("privacy"));
        auto *entry = dialog->findChild<QQuickItem *>("showRecents");
        QVERIFY(entry);
        QCOMPARE(entry->property("text").toString(), QString("Show recent files"));
        QVERIFY(entry->property("checked").toBool());
        const auto restoreShow = qScopeGuard([] { Privacy::instance().setShowRecents(true); });
        clickItem(f.window, entry);
        QTRY_COMPARE(f.backend->folder()->count(), 0);
        QVERIFY(!options().value("showRecents").toBool(true));
        QVERIFY(Privacy::instance().recordRecents());

        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!settingsDialog(f.window));
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(f.window));
        QCOMPARE(settingsDialog(f.window)->property("section").toString(), QString("general"));
        QVERIFY(selectSettingsPage(f.window, "privacyTab", "privacy"));
        entry = settingsDialog(f.window)->findChild<QQuickItem *>("showRecents");
        QVERIFY(tabToSetting(f.window, entry));
        QVERIFY(!entry->property("checked").toBool());
        QTest::keyClick(f.window, Qt::Key_Space);
        QTRY_COMPARE(f.backend->folder()->count(), 1);
        QVERIFY(options().value("showRecents").toBool());

        const auto history = contents(FolderModel::recentFile());
        const auto restoreRecord = qScopeGuard([] { Privacy::instance().setRecordRecents(true); });
        auto *record = settingsDialog(f.window)->findChild<QQuickItem *>("recordRecents");
        QVERIFY(tabToSetting(f.window, record));
        QCOMPARE(record->property("text").toString(), QString("Record opened files in Folio"));
        QVERIFY(record->property("checked").toBool());
        QTest::keyClick(f.window, Qt::Key_Space);
        QTRY_VERIFY(!Privacy::instance().recordRecents());
        QVERIFY(options().value("showRecents").toBool());
        QCOMPARE(f.backend->folder()->count(), 1);
        QVERIFY(!FolderModel::recordRecent(file));
        QCOMPARE(contents(FolderModel::recentFile()), history);
    }

    void sidebarDismissesRecentsUntilRestoredFromPrivacy()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString file = home.filePath("document.txt"), xbel = FolderModel::recentFile();
        write(file, "document");
        const auto history = recentBookmark(file);
        seedFolioRecents(history);
        const auto restore = qScopeGuard([] { Privacy::instance().setShowRecents(true); });
        FolioWindowFixture f(home.path(), home.path(), "list", QSize(875, 600), 2);
        QVERIFY(f.ready);
        const auto recentRow = [&] {
            return findVisibleItem(f.sidebar, [](QQuickItem *item) {
                return item->property("glyph").toString() == "recent";
            });
        };
        auto *row = recentRow();
        QVERIFY(row);
        auto *dismiss = findChildProp(row, "glyph", "close");
        QVERIFY(dismiss);
        QTest::mouseMove(f.window, row->mapToScene(row->boundingRect().center()).toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(dismiss->isVisible(), 750);
        QCOMPARE(dismiss->property("text").toString(), QString("Hide Recents"));
        clickItem(f.window, dismiss);
        QTRY_VERIFY(!recentRow());
        QCOMPARE(f.backend->path(), home.path());
        QCOMPARE(contents(xbel), history);

        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(f.window));
        QVERIFY(selectSettingsPage(f.window, "privacyTab", "privacy"));
        auto *show = settingsDialog(f.window)->findChild<QQuickItem *>("showRecents");
        QVERIFY(tabToSetting(f.window, show));
        QVERIFY(!show->property("checked").toBool());
        QTest::keyClick(f.window, Qt::Key_Space);
        QTRY_VERIFY(recentRow());
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!settingsDialog(f.window));

        f.backend->navigate(FolderModel::recentPath());
        QTRY_COMPARE(f.backend->folder()->count(), 1);
        QVERIFY(QMetaObject::invokeMethod(f.sidebar, "focusSidebar"));
        QTest::keyClick(f.window, Qt::Key_Delete);
        QTRY_VERIFY(!recentRow());
        QCOMPARE(f.backend->folder()->count(), 0);
        QCOMPARE(contents(xbel), history);
    }

    void clearRecentsAndStopRecording_data()
    {
        QTest::addColumn<QString>("indexKind");
        QTest::addColumn<bool>("recording");
        if (qgetenv("GSETTINGS_BACKEND") == "memory") {
            QTest::newRow("memory-recording-on") << QString("file") << true;
            QTest::newRow("memory-recording-off") << QString("file") << false;
            return;
        }
        if (qEnvironmentVariableIsSet("DCONF_PROFILE")) {
            QTest::newRow("alternate-profile-recording-on") << QString("file") << true;
            QTest::newRow("alternate-profile-recording-off") << QString("file") << false;
            return;
        }
        if (qEnvironmentVariableIsSet("GSETTINGS_SCHEMA_DIR")) {
            QTest::newRow("schema-override-recording-on") << QString("file") << true;
            QTest::newRow("schema-override-recording-off") << QString("file") << false;
            return;
        }
        if (qEnvironmentVariableIsSet("FOLIO_TEST_XDG_SCHEMA_SHADOW")) {
            QTest::newRow("schema-in-earlier-xdg-data-dir") << QString("file") << true;
            return;
        }
        QTest::newRow("regular-index") << QString("file") << true;
        QTest::newRow("already-stopped") << QString("file") << false;
        QTest::newRow("already-empty") << QString("absent") << true;
        QTest::newRow("unavailable-index-directory") << QString("unavailable") << true;
        QTest::newRow("refuse-symlink") << QString("symlink") << true;
        QTest::newRow("refuse-directory") << QString("directory") << true;
        QTest::newRow("refuse-hardlink") << QString("hardlink") << true;
        QTest::newRow("failed-privacy-save") << QString("locked") << true;
        QTest::newRow("recording-resumed-before-delivery") << QString("resume") << true;
        QTest::newRow("failed-delete-in-window") << QString("read-only") << true;
        QTest::newRow("failed-delete-in-split") << QString("split") << true;
        QTest::newRow("failed-delete-after-window-closes") << QString("closed") << true;
        QTest::newRow("chooser-keeps-request-pending-during-confirmation") << QString("chooser-modal") << true;
        QTest::newRow("closed-chooser-notifies-with-other-window-focused") << QString("chooser-close") << true;
        QTest::newRow("pending-chooser-keeps-its-own-escape") << QString("chooser-overlap") << true;
    }

    void clearRecentsAndStopRecording()
    {
        QFETCH(QString, indexKind);
        QFETCH(bool, recording);
        // Never invoke the destructive action unless both the recording
        // policy and the history location belong to the fixture.
        const bool memory = qgetenv("GSETTINGS_BACKEND") == "memory";
        const bool schemaOverride = !memory && qEnvironmentVariableIsSet("GSETTINGS_SCHEMA_DIR");
        const bool xdgShadow = !memory && qEnvironmentVariableIsSet("FOLIO_TEST_XDG_SCHEMA_SHADOW");
        if (!memory) {
            QCOMPARE(qgetenv("GSETTINGS_BACKEND"), QByteArray("dconf"));
            QCOMPARE(initialXdgConfigHome, qgetenv("FOLIO_TEST_DCONF_HOME") + "/config");
        }
        auto *source = g_settings_schema_source_get_default();
        auto *schema = source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.privacy", TRUE) : nullptr;
        if (!memory)
            QVERIFY2(schema && g_settings_schema_has_key(schema, "remember-recent-files"),
                     "The dconf integration test requires the desktop privacy schema");
        if (!schema)
            QSKIP("The optional GNOME desktop privacy schema isn't installed");
        const auto releaseSchema = qScopeGuard([&] { g_settings_schema_unref(schema); });
        if (!g_settings_schema_has_key(schema, "remember-recent-files"))
            QSKIP("The desktop privacy schema doesn't have remember-recent-files");
        if (schemaOverride || xdgShadow)
            QCOMPARE(QByteArray(g_settings_schema_get_path(schema)), QByteArray("/org/folio/test/privacy/"));
        auto *desktop = g_settings_new_full(schema, nullptr, nullptr);
        const auto restorePolicy = qScopeGuard([&] {
            g_settings_reset(desktop, "remember-recent-files");
            g_object_unref(desktop);
            Privacy::instance().setShowRecents(true);
            Privacy::instance().setRecordRecents(true);
        });
        QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", recording));
        QTRY_COMPARE(Privacy::instance().desktopAllowsRecents(), recording);
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const bool unavailable = indexKind == "unavailable";
        const QString dataPath = unavailable ? home.filePath("available/recent-data") : home.path();
        QVERIFY(QDir().mkpath(dataPath));
        const auto data = dataHomeAt(dataPath);
        const QString xbel = FolderModel::desktopRecentFile(), folioIndex = FolderModel::recentFile();
        const QString file = home.filePath("document.txt");
        QVERIFY(xbel.startsWith(home.path() + '/'));
        QVERIFY(folioIndex.startsWith(home.path() + '/') && folioIndex != xbel);
        write(file, "document");
        const auto history = recentBookmark(file);
        seedFolioRecents(history);
        const bool locked = indexKind == "locked";
        const bool resumed = indexKind == "resume";
        const bool closed = indexKind == "closed";
        const bool split = indexKind == "split";
        const bool narrow = split || indexKind == "read-only";
        const bool readOnly = closed || narrow;
        const bool chooser = indexKind.startsWith("chooser-");
        if (indexKind == "file" || locked || resumed || readOnly || chooser || unavailable)
            write(xbel, history);
        else if (indexKind == "symlink")
            QVERIFY(QFile::link(file, xbel));
        else if (indexKind == "directory")
            QVERIFY(QDir().mkdir(xbel));
        else if (indexKind == "hardlink")
            QCOMPARE(::link(QFile::encodeName(file).constData(), QFile::encodeName(xbel).constData()), 0);

        if (chooser) {
            checkPrivacyInChooser(file, indexKind);
            return;
        }
        if (narrow) {
            QVERIFY(QDir(slotConfig->path()).mkpath("omarchy"));
            write(slotConfig->filePath("omarchy/shell.toml"), "[font]\nbase-size = 24\n");
        }
        FolioWindowFixture f(home.path(), home.path(), "list", narrow ? QSize(720, 460) : QSize(875, 600),
                             everything(home.path()).size(), split ? 1 : 0);
        QVERIFY(f.ready);
        if (narrow) {
            f.theme.followSystemFont();
            QCOMPARE(f.theme.textScale(), 2.0);
            QCOMPARE(f.window->size(), QSize(720, 460));
        }
        const auto confirm = [&] {
            return findVisibleItem(f.window->contentItem(), [](QQuickItem *item) {
                return item->property("title").toString() == "Clear recent-file history?";
            });
        };
        const auto before = options();
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(f.window));
        QVERIFY(selectSettingsPage(f.window, "privacyTab", "privacy"));
        auto *entry = settingsDialog(f.window)->findChild<QQuickItem *>("clearRecentsButton");
        QVERIFY(entry);
        QCOMPARE(entry->property("text").toString(), QString("Clear Recents and stop recording…"));
        if (memory || qEnvironmentVariableIsSet("DCONF_PROFILE") || schemaOverride) {
            QVERIFY2(!entry->isEnabled(), "An isolated settings store cannot stop shared desktop recording");
            QSignalSpy finished(&Privacy::instance(), &Privacy::recentsFinished);
            Privacy::instance().clearRecentsAndStopRecording(f.window);
            QCOMPARE(finished.size(), 1);
            QVERIFY(finished.first().at(1).toBool());
            QCOMPARE(finished.first().first().toString(), QString("History not cleared. Desktop recording is unavailable or locked."));
            QCOMPARE(options(), before);
            QCOMPARE(bool(g_settings_get_boolean(desktop, "remember-recent-files")), recording);
            QCOMPARE(contents(xbel), history);
            QCOMPARE(contents(folioIndex), history);
            QCOMPARE(contents(file), QByteArray("document"));
            return;
        }
        QVERIFY2(entry->isEnabled(), "Clear Recents and stop recording must be available on dconf");
        QVERIFY(tabToSetting(f.window, entry));
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_VERIFY(confirm());
        QVERIFY(confirm()->property("erasing").toBool());
        if (narrow) {
            auto *dialog = confirm();
            auto *card = dialog->findChild<QQuickItem *>("dialogCard");
            QVERIFY(card);
            auto *message = findVisibleItem(card, [&](QQuickItem *item) {
                return item->property("text") == dialog->property("message");
            });
            auto *confirmButton = findChildProp(dialog, "text", "Clear and Stop Recording");
            QVERIFY(message && confirmButton);
            const auto fits = [&](QQuickItem *item) {
                return card->boundingRect().contains(item->mapRectToItem(card, item->boundingRect()));
            };
            QTRY_VERIFY2_WITH_TIMEOUT(fits(message) && fits(confirmButton),
                                      "The deletion warning and its action must both fit at minimum size", 1500);
        }
        if (indexKind == "file" && recording && !xdgShadow) {
            QTest::keyClick(f.window, Qt::Key_Return, Qt::ShiftModifier);
            QVERIFY2(confirm(), "Shift+Return must not dismiss the Files privacy confirmation");
            QTest::keyClick(f.window, Qt::Key_Enter, Qt::KeypadModifier);
        } else {
            QTest::keyClick(f.window, Qt::Key_Return);
        }
        QTRY_VERIFY(!confirm());
        QTRY_COMPARE(f.window->activeFocusItem(), entry);
        QCOMPARE(options(), before);
        QCOMPARE(contents(folioIndex), history);
        QCOMPARE(bool(g_settings_get_boolean(desktop, "remember-recent-files")), recording);
        if (indexKind == "file" || locked || resumed || readOnly)
            QCOMPARE(contents(xbel), history);

        QLockFile lock(optionsFile() + ".lock");
        if (locked)
            QVERIFY(lock.tryLock(0));
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_VERIFY(confirm());
        auto *button = findChildProp(confirm(), "text", "Clear and Stop Recording");
        QVERIFY(button && button->property("destructive").toBool());
        QSignalSpy finished(&Privacy::instance(), &Privacy::recentsFinished);
        const auto expectResult = [&](const QString &message, bool error) {
            QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 1500);
            QCOMPARE(finished.first().at(0).toString(), message);
            QCOMPARE(finished.first().at(1).toBool(), error);
            QCOMPARE(finished.first().at(2).value<QWindow *>(), closed ? nullptr : f.window.data());
        };
        const QString dataVolume = home.filePath("available"), disconnected = home.filePath("disconnected");
        const auto restoreData = qScopeGuard([&] {
            if (unavailable && QFileInfo::exists(disconnected))
                QDir().rename(disconnected, dataVolume);
        });
        if (unavailable) {
            QCOMPARE(contents(xbel), history);
            QVERIFY(QDir().rename(dataVolume, disconnected));
            QVERIFY(!QFileInfo::exists(dataPath));
        }
        const auto mode = QFile::permissions(home.path());
        const auto restoreMode = qScopeGuard([&] { if (readOnly) QFile::setPermissions(home.path(), mode); });
        if (readOnly) {
            QVERIFY(QFile::setPermissions(home.path(), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
            QTemporaryFile probe(home.filePath("write-probe-XXXXXX"));
            if (probe.open())
                QSKIP("This user can write to the read-only fixture");
        }
        if (resumed || closed) {
            // Use the dialog's real acceptance path, and finish the worker
            // without dispatching its GUI completion event yet.
            QVERIFY(QMetaObject::invokeMethod(confirm(), "accept"));
            if (closed)
                QVERIFY(f.window->close());
            QVERIFY(QThreadPool::globalInstance()->waitForDone(3000));
            if (resumed) {
                QVERIFY(!QFileInfo::exists(xbel));
                QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", TRUE));
                g_settings_sync();
            }
        } else if (narrow) {
            QVERIFY(QMetaObject::invokeMethod(confirm(), "accept"));
        } else {
            clickItem(f.window, button);
        }
        if (!closed)
            QTRY_VERIFY(!settingsDialog(f.window));
        if (unavailable) {
            expectResult("Couldn't safely clear the shared recent-file history. No settings changed.", true);
            QVERIFY(g_settings_get_boolean(desktop, "remember-recent-files"));
            QCOMPARE(options(), before);
            QVERIFY(QDir().rename(disconnected, dataVolume));
            QCOMPARE(contents(xbel), history);
        } else if (resumed) {
            expectResult("Folio and shared history cleared. Desktop recording resumed.", true);
            QVERIFY(g_settings_get_boolean(desktop, "remember-recent-files"));
        } else if (readOnly) {
            const QString warning = "Folio history cleared. Couldn't clear shared history. Desktop recording is off.";
            expectResult(warning, true);
            QVERIFY(!g_settings_get_boolean(desktop, "remember-recent-files"));
            QCOMPARE(contents(xbel), history);
            if (closed) {
                QTRY_COMPARE_WITH_TIMEOUT(notes.size(), 1, 1500);
                QCOMPARE(notes.first().body, warning);
                QVERIFY(notes.first().urgent);
            } else {
                QQuickItem *label = nullptr;
                QTRY_VERIFY(label = findVisibleItem(f.window->contentItem(), [&](QQuickItem *item) {
                    return item->inherits("QQuickText") && item->property("text").toString() == warning;
                }));
                const QRectF viewport(0, 0, f.window->width(), f.window->height());
                // The text can be visible before the row lays out its wrapped lines.
                QTRY_VERIFY2(label->isVisible() && !label->property("truncated").toBool()
                                 && label->property("contentHeight").toReal() <= label->height()
                                 && viewport.contains(label->mapRectToScene(label->boundingRect())),
                             "The entire outcome must fit in the window without hover");
                QTest::keyClick(f.window, Qt::Key_Escape);
                QTRY_VERIFY(!label->isVisible());
            }
        } else if (indexKind == "file" || indexKind == "absent") {
            expectResult("Folio and shared history cleared. Desktop recording is off.", false);
            QTRY_VERIFY(!Privacy::instance().desktopAllowsRecents());
            QCOMPARE(bool(g_settings_get_boolean(desktop, "remember-recent-files")), xdgShadow);
            QTRY_VERIFY(!QFileInfo::exists(xbel));
            auto expected = before;
            expected.insert("showRecents", false);
            expected.insert("recordRecents", false);
            QCOMPARE(options(), expected);
            QVERIFY(!Privacy::recentsAllowed());
        } else {
            expectResult(locked ? "Couldn't save the privacy settings."
                                : "Couldn't safely clear the shared recent-file history. No settings changed.", true);
            QVERIFY(QFileInfo::exists(xbel));
            QCOMPARE(QFileInfo(xbel).isSymLink(), indexKind == "symlink");
            QCOMPARE(QFileInfo(xbel).isDir(), indexKind == "directory");
            QCOMPARE(bool(g_settings_get_boolean(desktop, "remember-recent-files")), recording);
            QCOMPARE(options(), before);
            if (locked)
                QCOMPARE(contents(xbel), history);
        }
        if (resumed || readOnly || indexKind == "file" || indexKind == "absent") {
            QVERIFY(contents(folioIndex).contains("generation="));
            QVERIFY(!contents(folioIndex).contains("<bookmark"));
            QVERIFY(!Privacy::instance().recordRecents());
            QVERIFY(!FolderModel::recordRecent(file));
        } else {
            QCOMPARE(contents(folioIndex), history);
        }
        QCOMPARE(contents(file), QByteArray("document"));
    }

    void failedPrivacySaveDoesNotFlipTheCheckbox()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QString configDir = QFileInfo(optionsFile()).absolutePath();
        const auto before = contents(optionsFile());
        const auto mode = QFile::permissions(configDir);
        QVERIFY(QFile::setPermissions(configDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto restoreMode = qScopeGuard([&] { QFile::setPermissions(configDir, mode); });
        QTemporaryFile probe(configDir + "/write-probe-XXXXXX");
        if (probe.open())
            QSKIP("This user can write to the read-only fixture");

        FolioWindowFixture f(home.path(), home.path(), "list", QSize(875, 600), 0);
        QVERIFY(f.ready);
        QList<uint> replies;
        ChooserRequest request;
        request.title = "Open a test file";
        request.folder = home.path();
        ChooserDialog dialog(request, ":1.42", [&](uint code, const QVariantMap &) { replies << code; });
        QVERIFY(f.windows->open(home.path(), {}, &dialog));
        QPointer<QQuickWindow> otherWindow = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
        QVERIFY(otherWindow && otherWindow != f.window);
        const auto closeChooser = qScopeGuard([&] {
            if (otherWindow && otherWindow->isVisible())
                otherWindow->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        });
        QTRY_VERIFY(otherWindow->property("settled").toBool());
        f.window->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(f.window));
        auto *buttons = findViewButtons(f.sidebar);
        QVERIFY(buttons);
        auto *button = buttons->findChild<QQuickItem *>("settingsButton");
        QVERIFY(button);
        QSignalSpy failed(&Privacy::instance(), &Privacy::failed);
        clickItem(f.window, button);
        QTRY_VERIFY(settingsDialog(f.window));
        QVERIFY(selectSettingsPage(f.window, "privacyTab", "privacy"));
        auto *sheet = settingsDialog(f.window);
        auto *entry = sheet->findChild<QQuickItem *>("showRecents");
        QVERIFY(entry);
        QVERIFY(entry->property("checked").toBool());
        clickItem(f.window, entry);
        QTRY_COMPARE(failed.size(), 1);
        QVERIFY(!sheet->property("errorMessage").toString().isEmpty());
        QCOMPARE(sheet->property("errorMessage"), failed.first().first());
        QVERIFY2(!f.window->property("privacyMessageVisible").toBool(),
                 "A write refusal shown in Settings must not leave a second banner behind it");
        QVERIFY2(!otherWindow->property("privacyMessageVisible").toBool(),
                 "Another window's save failure must not change the chooser's Escape behavior");
        QCOMPARE(failed.first().size(), 2);
        QCOMPARE(failed.first().at(1).value<QWindow *>(), static_cast<QWindow *>(f.window.data()));
        QVERIFY(Privacy::instance().showRecents());
        QVERIFY(entry->property("checked").toBool());
        QCOMPARE(contents(optionsFile()), before);
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!settingsDialog(f.window));
        otherWindow->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(otherWindow));
        QTest::keyClick(otherWindow, Qt::Key_Escape);
        QTRY_COMPARE(replies, QList<uint>{1});
    }

    void privacyWriterCannotOutgrowItsReader()
    {
        auto &privacy = Privacy::instance();
        const QByteArray original = contents(optionsFile());
        const auto restore = qScopeGuard([&] { write(optionsFile(), original); });
        QJsonObject opts{{"saveThumbnails", true}, {"rememberActivity", false}, {"extra", QString()}};
        const auto compact = [&] { return QJsonDocument(opts).toJson(QJsonDocument::Compact); };
        opts.insert("extra", QString(8191 - compact().size(), u'x'));
        write(optionsFile(), compact());
        QTRY_VERIFY(!privacy.rememberFolderSorts() && !privacy.rememberPluginItems());
        QVERIFY(privacy.showRecents() && privacy.saveThumbnails() && privacy.loadPlugins());

        QSignalSpy errors(&privacy, &Privacy::failed);
        privacy.setSaveThumbnails(false); // One extra byte fits exactly.
        QCOMPARE(errors.size(), 0);
        const QByteArray atLimit = contents(optionsFile());
        QCOMPARE(atLimit.size(), 8192);
        QVERIFY(privacy.showRecents() && privacy.reuseThumbnails() && !privacy.saveThumbnails());

        privacy.setShowRecents(false); // Inserting a key no longer fits.
        QCOMPARE(errors.size(), 1);
        QCOMPARE(contents(optionsFile()), atLimit);
        QVERIFY(privacy.showRecents() && !privacy.saveThumbnails() && privacy.loadPlugins());
        QVERIFY(!privacy.rememberFolderSorts() && !privacy.rememberPluginItems());
    }

    void desktopPolicyCanHideRecentsWithoutChangingTheFolioPreference()
    {
        auto *source = g_settings_schema_source_get_default();
        auto *schema = source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.privacy", TRUE) : nullptr;
        if (!schema)
            QSKIP("The optional GNOME desktop privacy schema isn't installed");
        const auto releaseSchema = qScopeGuard([&] { g_settings_schema_unref(schema); });
        if (!g_settings_schema_has_key(schema, "remember-recent-files"))
            QSKIP("The desktop privacy schema doesn't have remember-recent-files");
        QCOMPARE(qgetenv("GSETTINGS_BACKEND"), QByteArray("memory"));
        auto *desktop = g_settings_new_full(schema, nullptr, nullptr);
        const auto restoreDesktop = qScopeGuard([&] {
            g_settings_reset(desktop, "remember-recent-files");
            g_object_unref(desktop);
        });

        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString file = home.filePath("document.txt");
        write(file, "document");
        seedFolioRecents(recentBookmark(file));
        FolderModel model;
        model.setPath(FolderModel::recentPath());
        QTRY_COMPARE(model.count(), 1);

        // Leave a completed result queued for delivery when the policy changes.
        model.reload();
        QVERIFY(FolderModel::listingPool().waitForDone(1000));
        QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", FALSE));
        QTRY_COMPARE_WITH_TIMEOUT(model.count(), 0, 1000);
        QVERIFY(FolderModel::listRecent(FolderModel::recentFile(), false).isEmpty());
        QVERIFY(options().value("showRecents").toBool());
        QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", TRUE));
        QTRY_COMPARE(model.count(), 1);

        writeOption("showRecents", false);
        QTRY_COMPARE(model.count(), 0);
        QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", FALSE));
        QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", TRUE));
        QVERIFY(FolderModel::listRecent(FolderModel::recentFile(), false).isEmpty());
        writeOption("showRecents", true);
        QTRY_COMPARE(model.count(), 1);
    }

    void recentsDoNotExposeEntriesOtherAppsMarkedPrivate()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QString visible = home.filePath("public.txt"), hidden = home.filePath("private.txt");
        write(visible, "public");
        write(hidden, "private");
        const QString xbel = home.filePath("recently-used.xbel");
        auto *bookmarks = g_bookmark_file_new();
        const auto freeBookmarks = qScopeGuard([&] { g_bookmark_file_free(bookmarks); });
        for (const QString &file : {visible, hidden}) {
            const QByteArray uri = QUrl::fromLocalFile(file).toEncoded();
            g_bookmark_file_add_application(bookmarks, uri.constData(), "Other App", "other-app %u");
            g_bookmark_file_set_is_private(bookmarks, uri.constData(), file == hidden);
        }
        QVERIFY(g_bookmark_file_to_file(bookmarks, QFile::encodeName(xbel).constData(), nullptr));
        const QByteArray original = contents(xbel);
        QVERIFY(original.contains(":private"));
        const auto entries = FolderModel::listRecent(xbel, true);
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.first().path, visible);
        QCOMPARE(contents(xbel), original);
    }

    void lateExtractionClashWaitsForSettings()
    {
        QTemporaryDir home, donor;
        QVERIFY(home.isValid() && donor.isValid());
        const QString file = home.filePath("clash.txt"), archive = home.filePath("test.tar");
        write(file, "existing");
        write(donor.filePath("clash.txt"), "from archive");
        QProcess tar;
        tar.setWorkingDirectory(donor.path());
        tar.start("bsdtar", {"-cf", archive, "clash.txt"});
        QVERIFY2(tar.waitForFinished(), qPrintable(tar.errorString()));
        QCOMPARE(tar.exitStatus(), QProcess::NormalExit);
        QCOMPARE(tar.exitCode(), 0);

        FolioWindowFixture f(home.path(), home.path(), "list", QSize(875, 600), 2);
        QVERIFY(f.ready);
        auto *ops = f.pane->property("paneFileOps").value<FileOps *>();
        QVERIFY(ops);
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settingsDialog(f.window));
        QVERIFY(selectSettingsPage(f.window, "pluginsTab", "plugins"));
        auto *master = settingsDialog(f.window)->findChild<QQuickItem *>("loadPlugins");
        QVERIFY(tabToSetting(f.window, master));

        ops->extract({archive});
        QTRY_COMPARE(ops->clash().value("name").toString(), QString("clash.txt"));
        QCOMPARE(f.window->activeFocusItem(), master);
        QTest::keyClick(f.window, Qt::Key_Return);
        QCOMPARE(ops->clash().value("name").toString(), QString("clash.txt"));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!settingsDialog(f.window));
        QCOMPARE(ops->clash().value("name").toString(), QString("clash.txt"));
        QTRY_VERIFY(f.window->activeFocusItem()
                    && f.window->activeFocusItem()->property("text").toString() == "Keep Both");
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(ops->clash().isEmpty() && ops->busy().isEmpty());
        QCOMPARE(contents(file), QByteArray("existing"));
        QCOMPARE(QDir(home.path()).entryList(QDir::Files), (QStringList{"clash.txt", "test.tar"}));
    }

    void chooserSettingsFitsAtFullTextScale_data()
    {
        QTest::addColumn<bool>("save");
        QTest::newRow("open") << false;
        QTest::newRow("save") << true;
    }

    void chooserSettingsFitsAtFullTextScale()
    {
        QFETCH(bool, save);
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QString file = home.filePath("file.txt");
        write(file, "file");
        const auto original = options();
        const auto restore = qScopeGuard([&] { applyOptions(original); });
        QVERIFY(QDir(slotConfig->path()).mkpath("omarchy"));
        const QString config = slotConfig->filePath("omarchy/shell.toml");
        write(config, "[font]\nbase-size = 24\n");
        FolioWindowFixture f(home.path(), home.path(), "list", QSize(875, 600), 1);
        QVERIFY(f.ready);
        f.theme.followSystemFont();
        QCOMPARE(f.theme.textScale(), 2.0);

        ChooserRequest request;
        request.title = "Open a file";
        request.folder = home.path();
        request.mode = save ? ChooserRequest::Save : ChooserRequest::Open;
        if (save)
            request.name = "draft.txt";
        request.filters = {{"All files", {{0, "*"}}}, {"Text files", {{0, "*.txt"}}}};
        request.filter = 0;
        QList<uint> replies;
        ChooserDialog dialog(request, ":1.1", [&](uint code, const QVariantMap &) { replies << code; });
        Backend *backend = f.windows->open(request.folder, {}, &dialog);
        QVERIFY(backend);
        auto *window = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
        QVERIFY(window && window != f.window);
        const auto closeChooser = qScopeGuard([&] {
            window->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        });
        window->resize(720, 460);
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(window));
        QTRY_VERIFY(window->property("settled").toBool());
        QTRY_COMPARE(window->size(), QSize(720, 460));
        const auto sidebar = findVisibleItem(window->contentItem(), [](QQuickItem *item) {
            return item->metaObject()->indexOfMethod("focusSidebar()") >= 0;
        });
        QVERIFY(sidebar);
        QTRY_VERIFY(backend->folder()->indexOfPath(file) >= 0);
        backend->folder()->selectOnly(backend->folder()->indexOfPath(file));
        QTRY_COMPARE(backend->folder()->selectedPaths(), QStringList{file});
        auto *buttons = findViewButtons(sidebar);
        QVERIFY(buttons);
        auto *button = buttons->findChild<QQuickItem *>("settingsButton");
        auto *filter = findChildProp(buttons, "glyph", "filter");
        QVERIFY(button && filter && filter->isVisible());
        QVERIFY(sidebar->boundingRect().contains(button->mapRectToItem(sidebar, button->boundingRect())));
        QQuickItem *nameField = nullptr;
        if (save) {
            QTRY_VERIFY(window->activeFocusItem()
                        && window->activeFocusItem()->property("placeholderText").toString() == "Name");
            nameField = window->activeFocusItem();
            QTest::keyClick(window, Qt::Key_End);
            QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
        } else {
            clickItem(window, button);
        }
        QTRY_VERIFY(settingsDialog(window));
        auto *dialogItem = settingsDialog(window);
        QCOMPARE(dialogItem->property("section").toString(), QString("general"));
        QVERIFY(!dialogItem->findChild<QQuickItem *>("foldersFirst"));
        auto *card = dialogItem->findChild<QQuickItem *>("dialogCard");
        QVERIFY(card);
        const QRectF viewport(0, 0, window->width(), window->height());
        QTRY_VERIFY(viewport.contains(card->mapRectToScene(card->boundingRect())));

        QVERIFY(selectSettingsPage(window, "privacyTab", "privacy"));
        for (const auto *name : {"showRecents", "recordRecents", "reuseThumbnails", "saveThumbnails",
                                 "rememberFolderSorts", "rememberPluginItems"}) {
            auto *row = dialogItem->findChild<QQuickItem *>(QLatin1String(name));
            QVERIFY(tabToSetting(window, row));
            QVERIFY(row->property("checked").toBool());
            QTRY_VERIFY(card->boundingRect().contains(row->mapRectToItem(card, row->boundingRect())));
        }
        QVERIFY(selectSettingsPage(window, "pluginsTab", "plugins"));
        auto *master = dialogItem->findChild<QQuickItem *>("loadPlugins");
        auto *dropbox = dialogItem->findChild<QQuickItem *>("dropboxPlugin");
        auto *localsend = dialogItem->findChild<QQuickItem *>("localSendPlugin");
        QVERIFY(tabToSetting(window, master) && dropbox && localsend);
        QVERIFY(dropbox->property("checked").toBool() && localsend->property("checked").toBool());
        QTest::keyClick(window, Qt::Key_Tab);
        QTRY_VERIFY(dropbox->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(replies.isEmpty());
        QVERIFY(dropbox->property("checked").toBool());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_COMPARE(options().value("dropboxPlugin"), QJsonValue(false));
        QVERIFY(!dropbox->property("checked").toBool() && localsend->property("checked").toBool());
        const auto *scrollBar = findVisibleItem(card, [](QQuickItem *item) {
            return item->inherits("QQuickScrollBar");
        });
        QVERIFY(scrollBar && scrollBar->property("size").toDouble() < 1);
        const auto *thumb = scrollBar->property("contentItem").value<QQuickItem *>();
        QVERIFY(thumb && thumb->isVisible());
        auto *last = dialogItem->findChild<QQuickItem *>("pluginFileDetails");
        QVERIFY(tabToSetting(window, last));
        QTRY_VERIFY(card->boundingRect().contains(last->mapRectToItem(card, last->boundingRect())));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!settingsDialog(window));
        QVERIFY(replies.isEmpty());
        QVERIFY(window->isVisible());
        if (save) {
            QTRY_COMPARE(window->activeFocusItem(), nameField);
            QTest::keyClick(window, Qt::Key_X);
            QCOMPARE(nameField->property("text").toString(), QString("draft.txtx"));
            QVERIFY(replies.isEmpty());
        }
    }

    void reuseAndSavePreviewCacheAreIndependent_data()
    {
        QTest::addColumn<bool>("reuse");
        QTest::newRow("reuse-without-saving") << true;
        QTest::newRow("save-without-reusing") << false;
    }

    void reuseAndSavePreviewCacheAreIndependent()
    {
        QFETCH(bool, reuse);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto saved = options();
        const auto restore = qScopeGuard([&] { applyOptions(saved); });
        const QString old = dir.filePath("old.png"), fresh = dir.filePath("new.png");
        const QString cache = dir.filePath("cache/thumbnails");
        Thumbnails previews(cache, {dir.filePath("no-thumbnailers")});
        QImage image(512, 512, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(old));
        QVERIFY(image.save(fresh));
        QVERIFY(!previews.load(old, "image/png", 128).isNull());
        previews.keep(image, old, 256, QFileInfo(old).lastModified());
        QVERIFY(!previews.cached(old).isNull());
        QVERIFY(!previews.sharpCached(old, 256).isNull());

        // A legacy off value cannot prevent an explicit opt-in to just one operation.
        auto values = saved;
        values.insert("cacheThumbnails", false);
        values.insert(reuse ? "reuseThumbnails" : "saveThumbnails", true);
        const auto revision = Privacy::thumbnailCacheRevision();
        writeOptions(values);
        QTRY_VERIFY(Privacy::thumbnailCacheRevision() != revision);
        QCOMPARE(!previews.cached(old).isNull(), reuse);
        QCOMPARE(!previews.sharpCached(old, 256).isNull(), reuse);
        QVERIFY(!previews.load(fresh, "image/png", 128).isNull());
        previews.keep(image, fresh, 256, QFileInfo(fresh).lastModified());
        previews.rememberFailure(fresh, QFileInfo(fresh).lastModified());
        const QString key = Thumbnails::cacheKey(fresh);
        QCOMPARE(QFile::exists(cache + "/normal/" + key), !reuse);
        QCOMPARE(QFile::exists(dir.filePath("cache/folio/sharp/256/" + key.chopped(4) + ".jpg")), !reuse);
        QCOMPARE(QFile::exists(cache + "/fail/folio/" + key), !reuse);
    }

    void turningOffDiskCachesKeepsPreviewsWithoutUsingOldThumbnails()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath("picture.png");
        const QString privateFile = dir.filePath("private.png");
        QImage image(512, 512, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(file));
        QVERIFY(image.save(privateFile));
        const QString cache = dir.filePath("cache/thumbnails");
        Thumbnails thumbnails(cache, {dir.filePath("no-thumbnailers")});
        const QString normal = cache + "/normal/" + Thumbnails::cacheKey(file);
        const QString stem = Thumbnails::cacheKey(file).chopped(4);
        const QString sharp = dir.filePath("cache/folio/sharp/256/" + stem + ".jpg");
        QVERIFY(!thumbnails.load(file, "image/png", 128).isNull());
        thumbnails.keep(image, file, 256, QFileInfo(file).lastModified());
        const QByteArray oldNormal = contents(normal), oldSharp = contents(sharp);
        QVERIFY(!oldNormal.isEmpty());
        QVERIFY(!oldSharp.isEmpty());
        // An independent instance has not decoded any of the sharper pixels.
        Thumbnails second(cache, {dir.filePath("no-thumbnailers")});
        QVERIFY(!second.cached(file).isNull());

        writeOption("cacheThumbnails", false);
        const auto restoreCache = qScopeGuard([&] { writeOption("cacheThumbnails", true); });
        QTRY_VERIFY_WITH_TIMEOUT(second.cached(file).isNull(), 1000);
        QVERIFY(second.sharpCached(file, 256).isNull());
        QImage cached;
        QCOMPARE(second.loadCached(file, 128, &cached), Thumbnails::CacheLookup::Miss);
        QVERIFY(cached.isNull());
        QVERIFY(!second.load(privateFile, "image/png", 128).isNull());
        second.keep(image, privateFile, 256, QFileInfo(privateFile).lastModified());
        second.rememberFailure(privateFile, QFileInfo(privateFile).lastModified());
        const QString privateKey = Thumbnails::cacheKey(privateFile);
        QVERIFY(!QFile::exists(cache + "/normal/" + privateKey));
        QVERIFY(!QFile::exists(dir.filePath("cache/folio/sharp/256/" + privateKey.chopped(4) + ".jpg")));
        QVERIFY(!QFile::exists(cache + "/fail/folio/" + privateKey));
        QCOMPARE(contents(normal), oldNormal);
        QCOMPARE(contents(sharp), oldSharp);

        writeOption("cacheThumbnails", true);
        QTRY_VERIFY(!second.cached(file).isNull());
        QVERIFY(!second.sharpCached(file, 256).isNull());
    }

    void sharpFallbackCannotPersistARequestFromBeforeThePrivacyChange()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath("clip.mp4"), frame = dir.filePath("frame.png");
        write(clip, "not decoded by Qt's image reader");
        QImage sample(16, 16, QImage::Format_RGB32);
        sample.fill(Qt::green);
        QVERIFY(sample.save(frame));
        write(dir.filePath("demo.thumbnailer"), "[Thumbnailer Entry]\nExec=/bin/cp \"" + frame.toUtf8()
              + "\" %o\nMimeType=video/mp4;\n");
        const QString cache = dir.filePath("thumbnails");
        Thumbnails thumbnails(cache, {dir.path()});
        auto &privacy = Privacy::instance();
        int checks = 0;
        bool fresh = false;
        QDateTime modified;
        const auto image = thumbnails.sharp(clip, "video/mp4", 256, &fresh, &modified, [&] {
            if (++checks == 2) {
                // Change the policy before sharp's fallback hands the same
                // request to the normal thumbnail path.
                privacy.setSaveThumbnails(false);
                privacy.setSaveThumbnails(true);
            }
            return false;
        });
        QVERIFY(!image.isNull());
        QVERIFY(checks > 2);
        const QString target = cache + "/xx-large/" + Thumbnails::cacheKey(clip);
        QVERIFY(!QFile::exists(target));
        QVERIFY(!thumbnails.load(clip, "video/mp4", 1024).isNull());
        QVERIFY(QFile::exists(target));
    }

    void queuedCacheResultsCannotSurviveOptOut_data()
    {
        QTest::addColumn<QString>("prefix");
        QTest::newRow("tile") << QString("128/1/image%2Fpng/");
        QTest::newRow("standalone") << QString("cached/128/128/1/");
        QTest::newRow("sharp") << QString("sharp/256/1/image%2Fpng/");
    }

    void queuedCacheResultsCannotSurviveOptOut()
    {
        QFETCH(QString, prefix);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath("picture.png");
        QImage image(256, 256, QImage::Format_ARGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(file));
        auto &privacy = Privacy::instance();
        QVERIFY(privacy.reuseThumbnails() && privacy.saveThumbnails());
        const auto restore = qScopeGuard([&] { privacy.setReuseThumbnails(true); });
        Thumbnails thumbnails(dir.filePath("cache/thumbnails"), {dir.filePath("none")});
        image.fill(Qt::blue);
        const auto modified = QFileInfo(file).lastModified();
        thumbnails.remember(image.scaled(128, 128), file, 128, modified, Privacy::thumbnailCacheRevision());
        thumbnails.keep(image, file, 256, modified);

        // The provider drains its threads before the responses are deleted.
        std::unique_ptr<QQuickImageResponse> control, queued, next;
        ThumbnailProvider provider(&thumbnails);
        const auto id = prefix + QString::fromLatin1(QUrl::toPercentEncoding(file));
        const auto pixels = [](QQuickImageResponse *response) {
            const std::unique_ptr<QQuickTextureFactory> factory(response->textureFactory());
            return factory ? factory->image() : QImage();
        };
        control.reset(provider.requestImageResponse(id, {}));
        QSignalSpy controlDone(control.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(controlDone.size(), 1);
        const auto hit = pixels(control.get());
        QVERIFY(!hit.isNull());
        QCOMPARE(hit.pixelColor(0, 0), QColor(Qt::blue));

        queued.reset(provider.requestImageResponse(id, {}));
        QSignalSpy done(queued.get(), &QQuickImageResponse::finished);
        QVERIFY(provider.m_cachePool.waitForDone(2000));
        QCOMPARE(done.size(), 0); // the worker is done, delivery is still queued
        privacy.setReuseThumbnails(false);
        QVERIFY(!privacy.reuseThumbnails() && privacy.saveThumbnails() && !privacy.finishingCache());
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(pixels(queued.get()).isNull());

        next.reset(provider.requestImageResponse(id, {}));
        QSignalSpy nextDone(next.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(nextDone.size(), 1);
        const auto uncached = pixels(next.get());
        if (prefix.startsWith("cached/")) {
            QVERIFY(uncached.isNull()); // the full source image is a separate request
        } else {
            QVERIFY(!uncached.isNull());
            QCOMPARE(uncached.pixelColor(0, 0), QColor(Qt::red));
        }
    }

    void detailsRetiresTheVisibleCachedPreviewOnOptOut()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString first = dir.filePath("a.png"), second = dir.filePath("b.png");
        QImage original(320, 240, QImage::Format_RGB32);
        original.fill(Qt::red);
        QVERIFY(original.save(first) && original.save(second));

        auto &privacy = Privacy::instance();
        QVERIFY(privacy.reuseThumbnails() && privacy.saveThumbnails());
        const auto restore = qScopeGuard([&] { privacy.setReuseThumbnails(true); });
        FolioWindowFixture f(dir.path(), dir.path(), "list", QSize(1100, 650), 2);
        QVERIFY(f.ready);
        QImage saved(64, 48, QImage::Format_ARGB32);
        saved.fill(Qt::blue);
        for (int pixels : {512, 1024, 1536, 2048})
            f.thumbnails.keep(saved, first, pixels, QFileInfo(first).lastModified());
        QVERIFY(f.window->setProperty("viewMode", QString("columns")));
        f.backend->showItem(first);

        const auto visibleSharp = [&]() -> QQuickItem * {
            auto *details = f.pane->property("details").value<QQuickItem *>();
            return findVisibleItem(details, [](QQuickItem *item) {
                return item->inherits("QQuickImage")
                    && item->property("source").toUrl().path().startsWith("/sharp/");
            });
        };
        const auto source = [](QQuickItem *item) { return item->property("source").toUrl(); };
        QTRY_VERIFY(visibleSharp() && source(visibleSharp()).path().endsWith("a.png"));
        auto *cached = visibleSharp();
        // Distinct dimensions prove this is the synthetic disk copy, not a
        // decode of the 320x240 original tracked by the same source URL.
        QCOMPARE(cached->implicitWidth(), qreal(saved.width()));
        const auto retired = source(cached);

        privacy.setReuseThumbnails(false);
        QVERIFY(!privacy.reuseThumbnails() && privacy.saveThumbnails());
        QVERIFY2(!cached->isVisible(), "The details pane is still holding the cached frame after opt-out");
        f.backend->showItem(second);
        QVERIFY(!visibleSharp() || source(visibleSharp()) != retired);
        QTRY_VERIFY(visibleSharp() && source(visibleSharp()).path().endsWith("b.png"));
        f.backend->showItem(first);
        QVERIFY(!visibleSharp() || source(visibleSharp()) != retired);
        QTRY_VERIFY(visibleSharp() && source(visibleSharp()).path().endsWith("a.png"));
        QCOMPARE(visibleSharp()->implicitWidth(), qreal(original.width()));
    }

    void optOutRestartsAThumbnailSuppressedByAFailureMarker()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath("picture.png");
        QImage image(16, 16, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(file));
        auto &privacy = Privacy::instance();
        QVERIFY(privacy.reuseThumbnails() && privacy.saveThumbnails());
        const auto restore = qScopeGuard([&] {
            privacy.setReuseThumbnails(true);
            privacy.setSaveThumbnails(true);
        });
        const QString cache = dir.filePath("thumbnails");
        Thumbnails thumbnails(cache, {dir.filePath("none")});
        thumbnails.rememberFailure(file, QFileInfo(file).lastModified());
        const QString marker = cache + "/fail/folio/" + Thumbnails::cacheKey(file);
        const QByteArray original = contents(marker);
        QVERIFY(!original.isEmpty());

        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent probe(&engine);
        probe.setData("import QtQuick\nimport \"Format.js\" as Format\n"
                      "Image { required property string path; asynchronous: true\n"
                      "  readonly property bool shown: status === Image.Ready\n"
                      "  readonly property bool denied: status === Image.Error\n"
                      "  source: Format.thumb(path, \"image/png\", 128) }",
                      QUrl("qrc:/FolioUI/PrivacyThumbnailProbe.qml"));
        const std::unique_ptr<QObject> item(probe.createWithInitialProperties({{"path", file}}));
        QVERIFY2(item, qPrintable(probe.errorString()));
        QTRY_VERIFY(item->property("denied").toBool());
        privacy.setSaveThumbnails(false);
        privacy.setReuseThumbnails(false);
        QTRY_VERIFY_WITH_TIMEOUT(item->property("shown").toBool(), 1500);
        QCOMPARE(contents(marker), original);
        QVERIFY(!QFile::exists(cache + "/normal/" + Thumbnails::cacheKey(file)));
    }

    void privacyStopsNewDiskWorkWhileEarlierWorkFinishes_data()
    {
        QTest::addColumn<int>("operation");
        QTest::newRow("recent-index") << 0;
        QTest::newRow("reuse-preview") << 1;
        QTest::newRow("save-preview") << 2;
    }

    void privacyStopsNewDiskWorkWhileEarlierWorkFinishes()
    {
        QFETCH(int, operation);
        const bool recents = operation == 0;
        auto &privacy = Privacy::instance();
        const auto revision = recents ? Privacy::recentsRevision : Privacy::thumbnailCacheRevision;
        const auto access = recents ? Privacy::accessRecents
                                    : operation == 1 ? Privacy::readCachedThumbnail : Privacy::writeCachedThumbnail;
        const auto finishing = recents ? &Privacy::finishingRecents : &Privacy::finishingCache;
        const auto setAllowed = recents ? &Privacy::setShowRecents
                                       : operation == 1 ? &Privacy::setReuseThumbnails : &Privacy::setSaveThumbnails;
        const auto restore = qScopeGuard([&] { (privacy.*setAllowed)(true, nullptr); });
        const quint64 before = revision();

        QSemaphore entered, release;
        auto worker = QtConcurrent::run([&] {
            return access(before, [&] {
                entered.release();
                return release.tryAcquire(1, 5000);
            });
        });
        const auto join = qScopeGuard([&] { release.release(); worker.waitForFinished(); });
        QVERIFY(entered.tryAcquire(1, 1000));

        (privacy.*setAllowed)(false, nullptr);
        // The UI returns promptly, but doesn't report a completed opt-out
        // while an admitted open or commit can still finish on the worker.
        QVERIFY((privacy.*finishing)());
        QVERIFY(!worker.isFinished());
        QVERIFY(!access(before, [] { return true; }));
        QVERIFY(!access(revision(), [] { return true; }));

        release.release();
        QTRY_VERIFY(!((privacy.*finishing)()));
        QVERIFY(worker.result());
        QVERIFY(!access(revision(), [] { return true; }));
        (privacy.*setAllowed)(true, nullptr);
        QVERIFY(!access(before, [] { return true; }));
        QVERIFY(access(revision(), [] { return true; }));
    }

    void privacyCanStopRememberingSortsAndPluginItemsIndependently_data()
    {
        QTest::addColumn<bool>("sorts");
        QTest::newRow("sorts-only") << true;
        QTest::newRow("plugin-items-only") << false;
    }

    void privacyCanStopRememberingSortsAndPluginItemsIndependently()
    {
        QFETCH(bool, sorts);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto original = options();
        const auto restore = qScopeGuard([&] { applyOptions(original); });
        const QString conf = slotConfig->filePath("folio.conf");
        writeDemoPlugin(dir.filePath("plugins"));
        Plugins plugins("en", {dir.filePath("plugins")}, conf);
        QTRY_VERIFY(plugins.hasView("plugin:demo"));
        Backend backend(dir.path());
        backend.navigate(dir.path());
        backend.chooseSort("size");
        plugins.remember("plugin:demo/one");
        QCOMPARE(Backend::sortFor(dir.path()), QString("size"));
        QCOMPARE(plugins.opened("demo"), QStringList{"one"});

        auto settings = original;
        settings.insert("rememberActivity", false);
        settings.insert(sorts ? "rememberFolderSorts" : "rememberPluginItems", true);
        writeOptions(settings);
        if (sorts)
            QTRY_VERIFY(plugins.opened("demo").isEmpty());
        else
            QTRY_COMPARE(Backend::sortFor(dir.path()), QString("name"));
        QCOMPARE(Backend::sortFor(dir.path()), sorts ? QString("size") : QString("name"));
        QCOMPARE(plugins.opened("demo"), sorts ? QStringList{} : QStringList{"one"});
        backend.chooseSort("modified");
        plugins.remember("plugin:demo/two");
        QCOMPARE(Backend::sortFor(dir.path()), sorts ? QString("modified") : QString("name"));
        QCOMPARE(plugins.opened("demo"), sorts ? QStringList{} : (QStringList{"two", "one"}));
        QVERIFY(plugins.hasView("plugin:demo"));
    }

    void globalFolderOrderDoesNotVisitPrivateSortHistory_data()
    {
        QTest::addColumn<bool>("writeGlobal");
        QTest::newRow("read-global") << false;
        QTest::newRow("write-global") << true;
    }

    void globalFolderOrderDoesNotVisitPrivateSortHistory()
    {
        QFETCH(bool, writeGlobal);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString conf = slotConfig->filePath("folio.conf");
        auto &privacy = Privacy::instance();
        QVERIFY(privacy.rememberFolderSorts());
        const auto original = options();
        const auto restore = qScopeGuard([&] {
            if (options() != original)
                applyOptions(original);
        });
        privacy.setRememberFolderSorts(false);
        QVERIFY(!privacy.rememberFolderSorts());

        // Count application use of a saved path separately from Qt keeping
        // the shared settings container intact when rewriting a global key.
        static int visited = 0;
        static const bool registered = QMetaType::registerConverter<SortPathProbe, QString>([](const SortPathProbe &p) {
            ++visited;
            return p.path;
        });
        QVERIFY(registered);
        auto backend = writeGlobal ? std::make_unique<Backend>(dir.path()) : nullptr;
        {
            QSettings stored(conf, QSettings::IniFormat);
            stored.setValue("foldersFirst", !writeGlobal);
            stored.beginWriteArray("sorts", 1);
            stored.setArrayIndex(0);
            stored.setValue("path", QVariant::fromValue(SortPathProbe{dir.path()}));
            stored.setValue("sort", "size");
            stored.endArray();
            stored.sync();
            QCOMPARE(stored.status(), QSettings::NoError);
        }
        visited = 0;
        if (writeGlobal) {
            QVERIFY(!backend->folder()->foldersFirst());
            backend->setFoldersFirst(true);
        } else {
            backend = std::make_unique<Backend>(dir.path());
        }
        QVERIFY(backend->folder()->foldersFirst());
        QVERIFY(QSettings(conf, QSettings::IniFormat).value("foldersFirst").toBool());
        backend->navigate(dir.path());
        backend->chooseSort("modified");
        QCOMPARE(backend->folder()->sortMode(), QString("modified"));
        QCOMPARE(Backend::sortFor(dir.path()), QString("name"));
        QCOMPARE(visited, 0);

        privacy.setRememberFolderSorts(true);
        QCOMPARE(Backend::sortFor(dir.path()), QString("size"));
        QVERIFY(visited > 0);
    }

    void privateSortChoicesAndPluginItemsAreNotRemembered()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString first = dir.filePath("first"), second = dir.filePath("second");
        QVERIFY(QDir().mkpath(first));
        QVERIFY(QDir().mkpath(second));
        const QString conf = slotConfig->filePath("folio.conf");
        writeDemoPlugin(dir.filePath("plugins"));
        Plugins plugins("en", {dir.filePath("plugins")}, conf);
        QTRY_VERIFY(plugins.hasView("plugin:demo"));
        plugins.remember("plugin:demo/one");
        QCOMPARE(openedRows(plugins), 1);

        Backend backend(dir.path());
        backend.navigate(first);
        backend.chooseSort("size");
        QCOMPARE(Backend::sortFor(first), QString("size"));
        QSettings(conf, QSettings::IniFormat).sync();
        const QByteArray saved = contents(conf);
        QVERIFY(!saved.isEmpty());

        writeOption("rememberActivity", false);
        const auto restoreActivity = qScopeGuard([&] { writeOption("rememberActivity", true); });
        QTRY_COMPARE_WITH_TIMEOUT(Backend::sortFor(first), QString("name"), 1000);
        QCOMPARE(openedRows(plugins), 0);
        QVERIFY(plugins.hasView("plugin:demo"));
        backend.navigate(second);
        backend.chooseSort("modified");
        QCOMPARE(backend.folder()->sortMode(), QString("modified"));
        plugins.remember("plugin:demo/two");
        plugins.forget("demo", "one");
        QSettings(conf, QSettings::IniFormat).sync();
        QCOMPARE(contents(conf), saved);
        QCOMPARE(openedRows(plugins), 0);

        writeOption("rememberActivity", true);
        QTRY_COMPARE(Backend::sortFor(first), QString("size"));
        QCOMPARE(Backend::sortFor(second), QString("name"));
        QCOMPARE(openedRows(plugins), 1);
        QCOMPARE(plugins.opened("demo"), QStringList{"one"});
    }

    void disabledIntegrationIsSkippedOnTheNextLaunch_data()
    {
        QTest::addColumn<QString>("id");
        QTest::addColumn<QString>("key");
        QTest::newRow("dropbox") << QString("dropbox") << QString("dropboxPlugin");
        QTest::newRow("localsend") << QString("localsend") << QString("localSendPlugin");
        QTest::newRow("tailscale") << QString("tailscale") << QString("tailscalePlugin");
        QTest::newRow("transcode") << QString("transcode") << QString("transcodePlugin");
    }

    void disabledIntegrationIsSkippedOnTheNextLaunch()
    {
        QFETCH(QString, id);
        QFETCH(QString, key);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto original = options();
        const auto restore = qScopeGuard([&] { applyOptions(original); });
        const QString conf = slotConfig->filePath("folio.conf"), before = dir.filePath("before"), after = dir.filePath("after");
        const QString file = dir.filePath("file.txt");
        write(file, "file");
        writeIntegration(before, id, true);
        writeIntegration(after, id, true);
        writeIntegration(after, "unaffected", false);
        Plugins oldSession("en", {before}, conf);
        QTRY_COMPARE(oldSession.actionsFor({file}).size(), 1);

        auto changed = original;
        changed.insert(key, false);
        applyOptions(changed);
        QCOMPARE(oldSession.actionsFor({file}).size(), 1);
        Plugins next("en", {after}, conf);
        next.refresh();
        QTRY_VERIFY(next.actionsFor({file}).size() >= 1);
        QTest::qWait(200); // an enabled fixture would publish its poll and actions by now
        QCOMPARE(next.actionsFor({file}).size(), 1);
        QCOMPARE(next.actionsFor({file}).first().toMap().value("plugin").toString(), QString("unaffected"));
        QVERIFY(!QFile::exists(dir.filePath("after/" + id + "/polled")));
        QVERIFY(!next.describe(file, "text/plain", QFileInfo(file).lastModified(), [] { return true; }, [] {}));
    }

    void disablingCustomPluginsRestoresThePackagedPlugin()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto original = options();
        const auto restore = qScopeGuard([&] { applyOptions(original); });
        const QString packaged = dir.filePath("packaged"), custom = dir.filePath("custom");
        const QString conf = slotConfig->filePath("folio.conf"), file = dir.filePath("file.txt");
        write(file, "file");
        writeIntegration(packaged, "dropbox", false);
        writeIntegration(custom, "dropbox", false);
        writeIntegration(custom, "extra", false);
        const auto label = [&](const Plugins &plugins) {
            return plugins.actionsFor({file}).value(0).toMap().value("label").toString();
        };
        Plugins enabled("en", {packaged, custom}, conf);
        QTRY_COMPARE(enabled.actionsFor({file}).size(), 2);
        QCOMPARE(label(enabled), custom);

        auto changed = original;
        changed.insert("customPlugins", false);
        applyOptions(changed);
        Plugins disabled("en", {packaged, custom}, conf);
        QTRY_VERIFY(!disabled.actionsFor({file}).isEmpty());
        QCOMPARE(disabled.actionsFor({file}).size(), 1);
        QCOMPARE(label(disabled), packaged);
    }

    void backgroundPollsAndSelectedFileChecksAreIndependent_data()
    {
        QTest::addColumn<bool>("polls");
        QTest::newRow("no-polls") << false;
        QTest::newRow("no-file-checks") << true;
    }

    void backgroundPollsAndSelectedFileChecksAreIndependent()
    {
        QFETCH(bool, polls);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto original = options();
        const auto restore = qScopeGuard([&] { applyOptions(original); });
        const QString file = dir.filePath("file.txt");
        write(file, "file");
        writeIntegration(dir.path(), "dropbox", true);
        writeIntegration(dir.path(), "localsend", false);
        auto changed = original;
        changed.insert("pollPlugins", polls);
        changed.insert("pluginFileDetails", !polls);
        applyOptions(changed);
        Plugins plugins("en", {dir.path()}, slotConfig->filePath("folio.conf"));
        QTRY_VERIFY(!plugins.actionsFor({file}).isEmpty());
        if (polls)
            QTRY_COMPARE(plugins.actionsFor({file}).size(), 2);
        else
            QTest::qWait(200);
        QCOMPARE(plugins.actionsFor({file}).size(), polls ? 2 : 1);
        QCOMPARE(QFile::exists(dir.filePath("dropbox/polled")), polls);
        const auto modified = QFileInfo(file).lastModified();
        QCOMPARE(plugins.describe(file, "text/plain", modified, [] { return true; }, [] {}), !polls);
        if (!polls)
            QTRY_VERIFY(QFile::exists(dir.filePath("dropbox/inspected")));
        plugins.perform("localsend", "share", {file}, {}, [](const Plugins::Result &) {});
        QTRY_VERIFY(QFile::exists(dir.filePath("localsend/shared")));
        if (!polls) {
            bool finished = false;
            plugins.perform("dropbox", "share", {file}, {}, [&](const Plugins::Result &) { finished = true; });
            QTRY_VERIFY(finished);
            QVERIFY(!QFile::exists(dir.filePath("dropbox/shared")));
        }
    }

    void disabledPluginLoadingDoesNotPollEvenOnRefresh()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString marker = dir.filePath("demo/polled");
        const QString conf = slotConfig->filePath("folio.conf");
        writeDemoPlugin(dir.path());
        writeOption("loadPlugins", false);
        const auto restorePlugins = qScopeGuard([&] { writeOption("loadPlugins", true); });
        auto &privacy = Privacy::instance();
        QTRY_VERIFY(!privacy.loadPlugins());
        const auto atLaunch = privacy.pluginPolicy();
        // Re-enabling while the chooser service has no windows doesn't
        // change what its lazily created session is allowed to load.
        writeOption("loadPlugins", true);
        QTRY_VERIFY(privacy.loadPlugins());
        {
            Plugins disabled("en", {dir.path()}, conf, nullptr, atLaunch);
            disabled.refresh();
            disabled.setLanguage("de");
            QTest::qWait(300); // Give a manifest and its trivial poll time to run.
            QVERIFY(!QFile::exists(marker));
            QVERIFY(disabled.views().isEmpty());
            QVERIFY(disabled.sections().isEmpty());
        }
        Plugins enabled("en", {dir.path()}, conf);
        QTRY_VERIFY(enabled.hasView("plugin:demo"));
        QTRY_VERIFY(QFile::exists(marker));
    }
};

QTEST_MAIN(PrivacyTests)
#include "test_privacy.moc"
