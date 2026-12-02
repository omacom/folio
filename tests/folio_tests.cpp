#include <QClipboard>
#include <QDBusConnection>
#include <QDBusMetaType>
#include <QDBusServer>
#include <QDBusVariant>
#include <QDir>
#include <QEventLoopLocker>
#include <QMimeData>
#include <QMimeDatabase>
#include <QPageSize>
#include <QPainter>
#include <QPdfWriter>
#include <QPointer>
#include <memory>
#include <functional>
#include <thread>
#include <algorithm>
#include <cmath>
#include <QFile>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QImage>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QQmlComponent>
#include <QThread>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlPropertyMap>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSemaphore>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUrl>
#include <QtConcurrent>
#include <QtTest>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "backend.h"
#include "chooser.h"
#include "disks.h"
#include "dragpicture.h"
#include "filemanager1.h"
#include "fileops.h"
#include "foldermodel.h"
#include "foreignparent.h"
#include "kineticscroll.h"
#include "mounter.h"
#include "places.h"
#include "plugins.h"
#include "notifications.h"
#include "previewer.h"
#include "theme.h"
#include "thumbnails.h"
#include "translator.h"
#include "windows.h"
#include <algorithm>
#include <random>

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

// Puts XDG_DATA_HOME, where the trash and recent files live, in `path` for
// as long as the returned guard does.
[[nodiscard]] static auto dataHomeAt(const QString &path)
{
    const QByteArray old = qgetenv("XDG_DATA_HOME");
    qputenv("XDG_DATA_HOME", QFile::encodeName(path));
    return qScopeGuard([old] {
        if (old.isNull())
            qunsetenv("XDG_DATA_HOME");
        else
            qputenv("XDG_DATA_HOME", old);
    });
}

// A temporary folder on another drive than QTemporaryDir's, for what has to
// cross drives: beside the tests, when they're on another drive. Null when
// they aren't.
static std::unique_ptr<QTemporaryDir> elsewhere()
{
    auto dir = std::make_unique<QTemporaryDir>(QDir::current().filePath("drive-XXXXXX"));
    if (!dir->isValid() || FileOps::sameDrive(dir->path(), QDir::tempPath()))
        return {};
    return dir;
}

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

// `tailscale status --json`, trimmed to what the Tailscale plugin reads, for
// a made-up tailnet: three desktops online, one offline, and a phone.
static QByteArray tailnet()
{
    return R"({"Peer":{
        "a":{"HostName":"studio","DNSName":"studio.example.ts.net.","OS":"linux","Online":true},
        "b":{"HostName":"nas","DNSName":"nas.example.ts.net.","OS":"linux","Online":false},
        "c":{"HostName":"Conference-Room","DNSName":"conference-room.example.ts.net.","OS":"macOS","Online":true},
        "d":{"HostName":"phone","DNSName":"phone.example.ts.net.","OS":"android","Online":true},
        "e":{"HostName":"build","DNSName":"build.example.ts.net.","OS":"windows","Online":true}}})";
}

// udisks stood in for: the disks it lists, and each call made to it, in
// order. Opening a disk opens `device`, a file standing in for it; `refuse`
// makes a call fail with that sentence, as udisks would when polkit says no.
class FakeDisks : public Disks {
public:
    QList<Disk> disks;
    QStringList calls;
    QHash<QString, QString> refuse;
    QString device;
    // A descriptor to hand out instead of opening `device`.
    int fd = -1;
    // Runs as each call is made (with its method), to change the world
    // under it: a stick swapped while polkit asks, say.
    std::function<void(const QString &)> during;

    QList<Disk> list() override { return disks; }
    QString unmount(const QString &filesystem) override { return made("unmount " + filesystem, "unmount"); }
    QString lock(const QString &encrypted) override { return made("lock " + encrypted, "lock"); }
    QString wipe(const QString &partition) override { return made("wipe " + partition, "wipe"); }
    QString makeTable(const Disk &disk) override { return made("makeTable " + disk.block, "makeTable"); }
    QString addPartition(const Disk &disk, const QString &type, const QString &label, QString *partition) override {
        *partition = disk.block + "1";
        return made("addPartition " + disk.block + " " + type + " " + label, "addPartition");
    }
    // Every filesystem but those named in `missing` can be made.
    QStringList missing;
    bool canFormat(const QString &type) override { return !missing.contains(type); }
    QString mount(const QString &filesystem) override { return made("mount " + filesystem, "mount"); }
    QString open(const Disk &disk, int *descriptor) override {
        if (const QString error = made("open " + disk.block, "open"); !error.isEmpty())
            return error;
        *descriptor = fd >= 0 ? fd : ::open(QFile::encodeName(device).constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        return {};
    }
    QString eject(const Disk &disk) override { return made("eject " + disk.block, "eject"); }

private:
    QString made(const QString &call, const QString &method) {
        calls << call;
        if (during)
            during(method);
        return refuse.value(method);
    }
};

// A 32 GB SanDisk stick with one filesystem mounted, as udisks lists one.
static Disk sanDisk()
{
    Disk disk;
    disk.block = "/org/freedesktop/UDisks2/block_devices/sdb";
    disk.drive = "/org/freedesktop/UDisks2/drives/SanDisk_Ultra";
    disk.device = "/dev/sdb";
    disk.identity = disk.block + " SanDisk-Ultra-4C530001";
    disk.vendor = "SanDisk";
    disk.model = "Ultra";
    disk.label = "STICK";
    disk.size = 31'914'983'424;
    disk.bus = "usb";
    disk.removable = disk.canPowerOff = disk.ejectable = true;
    disk.mounts = {"/run/media/me/STICK"};
    disk.filesystems = {"/org/freedesktop/UDisks2/block_devices/sdb1"};
    disk.partitions = disk.filesystems;
    return disk;
}

// Another stick, in the same place the SanDisk one was.
static Disk otherStick()
{
    Disk disk = sanDisk();
    disk.identity = disk.block + " Kingston-DataTraveler-0019E06B";
    disk.vendor = "Kingston";
    disk.model = "DataTraveler";
    return disk;
}

// Puts a fake in udisks' place for the test, and for the tests after it.
static std::shared_ptr<FakeDisks> fakeDisks(const QList<Disk> &disks = {sanDisk()})
{
    auto fake = std::make_shared<FakeDisks>();
    fake->disks = disks;
    Disks::replace(fake);
    return fake;
}

// `bytes` of made-up content at `path`.
static QByteArray writeImageFile(const QString &path, qint64 bytes)
{
    QByteArray data(bytes, Qt::Uninitialized);
    for (qint64 i = 0; i < bytes; ++i)
        data[i] = char((i * 31 + i / 4096) & 0xff);
    QFile file(path);
    if (file.open(QIODevice::WriteOnly))
        file.write(data);
    return data;
}

// Folio's sources, beside the tests.
static QString sourceFolder()
{
    return QFileInfo(QFINDTESTDATA("../src/Format.js")).absolutePath();
}

// A source file with its comments left out (their examples aren't calls)
// and its strings kept whole, so neither hides the other.
static QString withoutComments(const QString &text, bool cpp)
{
    QString out;
    for (qsizetype i = 0; i < text.size();) {
        const QChar c = text.at(i);
        if (text.mid(i, 2) == "//") {
            const qsizetype end = text.indexOf('\n', i);
            i = end < 0 ? text.size() : end;
        } else if (text.mid(i, 2) == "/*") {
            const qsizetype end = text.indexOf("*/", i + 2);
            i = end < 0 ? text.size() : end + 2;
        } else if (cpp && c == '"' && i > 0 && text.at(i - 1) == 'R') {
            // A raw string (a pattern) holds quotes of its own; it's no
            // translation, so it's left out whole.
            const qsizetype open = text.indexOf('(', i);
            const QString close = ')' + text.mid(i + 1, open - i - 1) + '"';
            out += "\"\"";
            i = text.indexOf(close, open) + close.size();
        } else if (c == '"' || c == '\'' || c == '`') {
            qsizetype end = i + 1;
            while (end < text.size() && text.at(end) != c)
                end += text.at(end) == '\\' ? 2 : 1;
            out += text.mid(i, end + 1 - i);
            i = end + 1;
        } else {
            out += c;
            ++i;
        }
    }
    return out;
}

// A literal's text as the language reads it.
static QString unescaped(const QString &literal)
{
    QString out;
    for (qsizetype i = 0; i < literal.size(); ++i) {
        QChar c = literal.at(i);
        if (c == '\\' && i + 1 < literal.size()) {
            c = literal.at(++i);
            c = c == 'n' ? QChar('\n') : c == 't' ? QChar('\t') : c;
        }
        out += c;
    }
    return out;
}

// Every text Folio's sources hand to qsTr(), tr() or QT_TR_NOOP(), and
// whether any call also passes it a count (its third argument). C++'s
// adjacent literals are one text. A call whose text isn't a literal can't
// be in a catalog, and is reported in `problems`.
static QMap<QString, bool> translatables(const QString &folder, QStringList *problems)
{
    static const QRegularExpression call(R"(\b(qsTr|tr|QT_TR_NOOP)\s*\()");
    static const QRegularExpression literal(R"(^\s*(["'])((?:\\.|(?!\1).)*)\1)",
                                            QRegularExpression::DotMatchesEverythingOption);
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const bool cpp = info.suffix() == "cpp" || info.suffix() == "h";
        const QString code = withoutComments(QString::fromUtf8(file.readAll()), cpp);
        for (auto calls = call.globalMatch(code); calls.hasNext();) {
            const auto match = calls.next();
            qsizetype at = match.capturedEnd();
            QString text;
            bool isLiteral = false;
            for (auto part = literal.match(code.mid(at)); part.hasMatch(); part = literal.match(code.mid(at))) {
                text += unescaped(part.captured(2));
                at += part.capturedEnd();
                isLiteral = true;
                if (!cpp)
                    break;
            }
            if (!isLiteral) {
                *problems << info.fileName() + ": not a literal: " + code.mid(match.capturedStart(), 60);
                continue;
            }
            // The arguments after the text, up to the call's closing parenthesis.
            int depth = 0, commas = 0;
            for (; at < code.size(); ++at) {
                const QChar c = code.at(at);
                if (c == '"' || c == '\'') {
                    for (++at; at < code.size() && code.at(at) != c; at += code.at(at) == '\\' ? 2 : 1) { }
                } else if (c == '(' || c == '[' || c == '{') {
                    ++depth;
                } else if (c == ')' || c == ']' || c == '}') {
                    if (depth-- == 0)
                        break;
                } else if (c == ',' && depth == 0) {
                    ++commas;
                }
            }
            found[text] = found.value(text) || commas >= 2;
        }
    }
    return found;
}

static QJsonObject readCatalog(const QString &path, QStringList *problems)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *problems << path + ": can't be read";
        return {};
    }
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
    if (!document.isObject())
        *problems << path + ": not a JSON object: " + error.errorString();
    return document.object();
}

// The placeholders in a text, in order: %1 to %9, and the count (%n, %Ln).
static QStringList placeholders(const QString &text)
{
    static const QRegularExpression placeholder("%L?[1-9n]");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// What's wrong with the translations in `folder`, measured against its
// en.json: an unknown language, empty or broken translations, and plural
// forms that don't fit the language's rule. A string a catalog lacks, or
// one en.json no longer has, is work for the translation sync
// (scripts/i18n-sync.py), not a problem: the app shows the English
// meanwhile, so a change to the English never waits on 49 languages.
static QStringList catalogProblems(const QString &folder)
{
    static const QStringList codes{"ar", "bg", "bn", "ca", "cs", "da", "de", "el", "es-MX", "et", "fa", "fi", "fil",
                                   "fr", "ga", "he", "hi", "hr", "hu", "id", "is", "it", "ja", "ko", "lt", "lv", "ms",
                                   "nl", "no", "pl", "pt", "pt-BR", "ro", "ru", "si", "sk", "sl", "sr", "sv", "sw",
                                   "ta", "th", "tr", "uk", "ur", "uz", "vi", "zh-CN", "zh-TW"};
    QStringList problems;
    const QJsonObject english = readCatalog(folder + "/en.json", &problems);
    for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
        const QString code = file.completeBaseName();
        if (code == "en")
            continue;
        if (!codes.contains(code)) {
            problems << file.fileName() + ": not one of Omarchy's language codes";
            continue;
        }
        const QJsonObject catalog = readCatalog(file.filePath(), &problems);

        // The categories the language's rule reaches, and "other" always.
        QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
        for (long long n = 0; n <= 1000; ++n)
            categories << Translator::pluralCategory(code, n);

        for (auto it = english.begin(); it != english.end(); ++it) {
            const QJsonValue translated = catalog.value(it.key());
            const QString where = code + ": " + it.key() + ": ";
            if (translated.isUndefined())
                continue;
            if (it.value().isString()) {
                if (!translated.isString() || translated.toString().isEmpty())
                    problems << where + "needs a translation";
                else if (placeholders(translated.toString()) != placeholders(it.key()))
                    problems << where + "has other placeholders than the English";
                continue;
            }
            const QJsonObject forms = translated.toObject();
            const QStringList given = forms.keys();
            if (!translated.isObject() || QSet<QString>(given.begin(), given.end()) != categories) {
                QStringList wanted(categories.begin(), categories.end());
                wanted.sort();
                problems << where + "needs exactly the plural forms " + wanted.join(", ");
                continue;
            }
            // Every form says every placeholder; one that isn't "other" may
            // say the number in words instead of the count.
            const QStringList all = placeholders(it.value().toObject().value("other").toString());
            const QSet<QString> needed(all.begin(), all.end());
            QSet<QString> fixed = needed;
            fixed.remove("%n");
            fixed.remove("%Ln");
            for (auto form = forms.begin(); form != forms.end(); ++form) {
                const QStringList has = placeholders(form.value().toString());
                const QSet<QString> present(has.begin(), has.end());
                if (form.value().toString().isEmpty())
                    problems << where + form.key() + " needs a translation";
                else if (!(form.key() == "other" ? present == needed : present.contains(fixed) && needed.contains(present)))
                    problems << where + form.key() + " has other placeholders than the English";
            }
        }
    }
    return problems;
}

// Writes a plugin into `folder`: its manifest and, by name, its files,
// the ones starting with #! executable.
static void writePlugin(const QString &folder, const QString &id, const QByteArray &manifest,
                        const QHash<QString, QByteArray> &files = {})
{
    QDir(folder).mkpath(id);
    const QString dir = folder + "/" + id;
    QHash<QString, QByteArray> all = files;
    all.insert("manifest.json", manifest);
    for (auto it = all.begin(); it != all.end(); ++it) {
        QDir().mkpath(QFileInfo(dir + "/" + it.key()).absolutePath());
        QFile file(dir + "/" + it.key());
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(it.value());
        file.close();
        if (it.value().startsWith("#!"))
            file.setPermissions(file.permissions() | QFileDevice::ExeOwner);
    }
}

// The names of a list of maps, for comparing.
static QStringList namesOf(const QVariantList &list)
{
    QStringList names;
    for (const QVariant &v : list)
        names << v.toMap().value("name").toString();
    return names;
}

// A folder of programs for PATH: these scripts, beside the few real tools the
// bundled plugins use, so a test never runs the real tailscale or Dropbox.
static QString binWith(const QString &folder, const QHash<QString, QByteArray> &scripts)
{
    QDir().mkpath(folder);
    for (const char *tool : {"jq", "tr", "sed", "tail", "basename", "cat"})
        QFile::link(QStandardPaths::findExecutable(tool), folder + "/" + tool);
    for (auto it = scripts.begin(); it != scripts.end(); ++it) {
        QFile file(folder + "/" + it.key());
        if (file.open(QIODevice::WriteOnly))
            file.write(it.value());
        file.close();
        file.setPermissions(file.permissions() | QFileDevice::ExeOwner);
    }
    return folder;
}

// Runs the event loop as Folio's runs once its last window has closed: it
// ends as soon as nothing holds the application, or fails after ten seconds.
static int lastWindowClosed()
{
    QTimer::singleShot(0, qApp, [] { QEventLoopLocker lastWindow; });
    QTimer failsafe;
    failsafe.setSingleShot(true);
    QObject::connect(&failsafe, &QTimer::timeout, qApp, [] { QCoreApplication::exit(1); });
    failsafe.start(10000);
    return QCoreApplication::exec();
}

// Puts PATH at `path` for as long as the returned guard does.
[[nodiscard]] static auto pathAt(const QString &path)
{
    const QByteArray old = qgetenv("PATH");
    qputenv("PATH", QFile::encodeName(path));
    return qScopeGuard([old] { qputenv("PATH", old); });
}

// Whether a process has ended. Killed, it can stay a zombie until whoever
// adopted it reaps it, which in a container's bare PID 1 is never.
static bool ended(pid_t pid)
{
    QFile stat(QStringLiteral("/proc/%1/stat").arg(pid));
    if (::kill(pid, 0) != 0 || !stat.open(QIODevice::ReadOnly))
        return true;
    const QByteArray line = stat.readAll();
    if (line.isEmpty())
        return true;
    const QByteArray state = line.mid(line.lastIndexOf(')') + 2, 1);
    return state == "Z" || state == "X" || state == "x";
}

// The plugins that come with Folio, as their checkout has them.
static QString bundled()
{
    return QStringLiteral(FOLIO_PLUGINS);
}

// One of them, read with PATH as it is.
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

class FolioTests : public QObject {
    Q_OBJECT
    // Where the tests' folders keep their orders and baseline config, away from the real ones.
    QTemporaryDir settings;
    // Per-slot XDG_CONFIG_HOME / QSettings directory so slots never read real
    // ~/.config/omarchy or leak QSettings between slots.
    std::unique_ptr<QTemporaryDir> slotConfig;
    // Process-global state captured once in initTestCase() and restored in cleanupTestCase().
    QByteArray initialXdgConfigHome;
    QString initialConfigDir;
    QLocale initialLocale;
    Qt::LayoutDirection initialLayoutDirection = Qt::LeftToRight;
    QFont initialFont;
    QString initialOrgName;
    QString initialOrgDomain;
    QString initialCwd;
    QString lastSlotSettingsPath;
    // The notifications burning would have shown, newest last.
    QList<Notifications::Note> notes;

    static void setUserSettingsDir(const QString &path)
    {
        QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, path);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, path);
    }

private slots:
    void initTestCase()
    {
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        qmlRegisterType<DragPicture>("Folio", 1, 0, "DragPicture");
        qmlRegisterType<KineticScroll>("Folio", 1, 0, "KineticScroll");
        // Capture host state once and isolate XDG_CONFIG_HOME before any test
        // can construct Theme, Translator, or QSettings.
        initialXdgConfigHome = qgetenv("XDG_CONFIG_HOME");
        initialConfigDir = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
        initialLocale = QLocale();
        initialLayoutDirection = QGuiApplication::layoutDirection();
        initialFont = QGuiApplication::font();
        initialOrgName = QCoreApplication::organizationName();
        initialOrgDomain = QCoreApplication::organizationDomain();
        initialCwd = QDir::currentPath();
        QVERIFY(settings.isValid());
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(settings.path()));
        setUserSettingsDir(settings.path());
        QCoreApplication::setOrganizationName(QStringLiteral("folio-tests"));
        QCoreApplication::setOrganizationDomain(QStringLiteral("folio-tests.local"));
        // No test ever reaches the real udisks, which would change real disks.
        fakeDisks({});
        Backend::setSettingsFile(settings.filePath("folio.conf"));
        // Nor the desktop's notifications: what would be shown is kept.
        Notifications::setSender([this](const Notifications::Note &note) {
            notes << note;
            return uint(notes.size());
        });
    }

    void init()
    {
        notes.clear();
        slotConfig = std::make_unique<QTemporaryDir>();
        QVERIFY(slotConfig->isValid());
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(slotConfig->path()));
        setUserSettingsDir(slotConfig->path());
        QCoreApplication::setOrganizationName(QStringLiteral("folio-tests"));
        QCoreApplication::setOrganizationDomain(QStringLiteral("folio-tests.local"));
        Backend::setSettingsFile(slotConfig->filePath("folio.conf"));
        const QString settingsPath = QSettings().fileName();
        QVERIFY2(settingsPath.startsWith(slotConfig->path() + '/'), qPrintable(settingsPath));
        QVERIFY(settingsPath != lastSlotSettingsPath);
        lastSlotSettingsPath = settingsPath;
        QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
        QGuiApplication::setLayoutDirection(Qt::LeftToRight);
        QGuiApplication::setFont(initialFont);
        QDir::setCurrent(initialCwd);
    }

    void cleanup()
    {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
        QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
        QGuiApplication::setLayoutDirection(Qt::LeftToRight);
        QGuiApplication::setFont(initialFont);
        QCoreApplication::setOrganizationName(QStringLiteral("folio-tests"));
        QCoreApplication::setOrganizationDomain(QStringLiteral("folio-tests.local"));
        QDir::setCurrent(initialCwd);
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(settings.path()));
        setUserSettingsDir(settings.path());
        Backend::setSettingsFile(settings.filePath("folio.conf"));
        slotConfig.reset();
    }

    void cleanupTestCase()
    {
        if (initialXdgConfigHome.isNull())
            qunsetenv("XDG_CONFIG_HOME");
        else
            qputenv("XDG_CONFIG_HOME", initialXdgConfigHome);
        setUserSettingsDir(initialConfigDir);
        QLocale::setDefault(initialLocale);
        QGuiApplication::setLayoutDirection(initialLayoutDirection);
        QGuiApplication::setFont(initialFont);
        QCoreApplication::setOrganizationName(initialOrgName);
        QCoreApplication::setOrganizationDomain(initialOrgDomain);
        QDir::setCurrent(initialCwd);
    }

    void dragPicturesKeepTheLatestImage()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import Folio 1.0
            Window {
                width: 160; height: 64; visible: true
                DragPicture { id: picture; objectName: "picture" }
                Rectangle { objectName: "red"; width: 24; height: 24; color: "red" }
                Rectangle { objectName: "green"; x: 32; width: 24; height: 24; color: "lime" }
                Image { objectName: "preview"; x: 96; width: 24; height: 24; source: picture.url }
                Image { objectName: "later"; x: 128; width: 24; height: 24 }
            }
        )", QUrl("file:///DragPictureTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *picture = root->findChild<DragPicture *>("picture");
        auto *red = root->findChild<QQuickItem *>("red");
        auto *green = root->findChild<QQuickItem *>("green");
        auto *preview = root->findChild<QQuickItem *>("preview");
        auto *later = root->findChild<QQuickItem *>("later");
        QVERIFY(picture && red && green && preview && later);
        QSignalSpy ready(picture, &DragPicture::ready);
        const auto shown = [&](QQuickItem *image) {
            // grabWindow returns physical pixels, including at high DPI.
            const auto frame = window->grabWindow();
            const QPointF at = image->mapToScene(QPointF(12, 12)) * window->devicePixelRatio();
            return frame.isNull() ? QColor() : frame.pixelColor(at.toPoint());
        };
        QVERIFY(picture->capture(red));
        QTRY_COMPARE(ready.count(), 1);
        const QUrl first = picture->url();
        QVERIFY(!first.isEmpty());
        QTRY_COMPARE(shown(preview), QColor(Qt::red));
        // The URL must stay usable after QML's garbage collection, until
        // another capture replaces it, rather than referring to freed data.
        // Release the first consumer's pixels before collecting, then load
        // the saved URL in an initially empty Image.
        QVERIFY(preview->setProperty("source", QUrl()));
        engine.collectGarbage();
        QVERIFY(later->setProperty("source", first));
        QTRY_COMPARE(shown(later), QColor(Qt::red));
        QVERIFY(later->setProperty("source", QUrl()));
        ready.clear();
        QVERIFY(picture->capture(red));
        QVERIFY(picture->capture(green));
        QTRY_COMPARE(ready.count(), 1);
        QVERIFY(picture->url() != first);
        QTRY_COMPARE(shown(preview), QColor(Qt::green));
        QVERIFY(!picture->capture(nullptr));
        QCOMPARE(ready.count(), 1);
        QTRY_COMPARE(shown(preview), QColor(Qt::green));
    }

    void dragPicturesAllowPendingItemsAndWindowsToDisappear()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import Folio 1.0
            Window {
                width: 64; height: 64; visible: true
                Item {
                    objectName: "delegate"; anchors.fill: parent
                    DragPicture { objectName: "picture" }
                    Rectangle { objectName: "source"; width: 24; height: 24; color: "red" }
                }
            }
        )", QUrl("file:///PendingDragPictureTest.qml"));
        // Remove just the source, the delegate and its helper while the
        // window keeps rendering, or the whole window, with a grab queued.
        for (int i = 0; i < 18; ++i) {
            std::unique_ptr<QObject> root(component.create());
            QVERIFY2(root, qPrintable(component.errorString()));
            auto *window = qobject_cast<QQuickWindow *>(root.get());
            QVERIFY(QTest::qWaitForWindowExposed(window));
            auto *picture = root->findChild<DragPicture *>("picture");
            auto *source = root->findChild<QQuickItem *>("source");
            QVERIFY(picture && source);
            QSignalSpy ready(picture, &DragPicture::ready);
            QVERIFY(picture->capture(source));
            if (i % 3 == 2) {
                QPointer<DragPicture> closing(picture);
                root.reset();
                QVERIFY(closing.isNull());
                QCoreApplication::processEvents();
            } else {
                if (i % 3 == 0) {
                    delete source;
                } else {
                    // Scrolling away removes the source and helper while
                    // their window stays open to finish the pending capture.
                    QPointer<DragPicture> removedPicture(picture);
                    QPointer<QQuickItem> removedSource(source);
                    auto *delegate = root->findChild<QQuickItem *>("delegate");
                    QVERIFY(delegate);
                    delete delegate;
                    QVERIFY(removedPicture.isNull());
                    QVERIFY(removedSource.isNull());
                }
                // A rendered frame is the boundary for the pending grab.
                QSignalSpy frame(window, &QQuickWindow::frameSwapped);
                window->update();
                QTRY_VERIFY(!frame.isEmpty());
                QCOMPARE(ready.count(), 0);
            }
        }
    }

    void fileDelegatesPrepareDragPictures_data()
    {
        QTest::addColumn<QString>("delegate");
        QTest::newRow("list-and-columns") << QString("FileRow");
        QTest::newRow("grid") << QString("FileTile");
    }

    void fileDelegatesPrepareDragPictures()
    {
        QFETCH(QString, delegate);
        QTemporaryDir home;
        Backend backend(home.path());
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), sourceFolder() + "/i18n");
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(QString(R"(
            import QtQuick
            Window {
                width: 640; height: 240; visible: true
                %1 {
                    id: entry; objectName: "entry"; width: 300; y: 20; height: %3
                    index: 0; name: "notes.txt"; path: "/notes.txt"; isDir: false
                    kind: "text"; mime: "text/plain"; extension: "TXT"
                    size: 1; modified: new Date(0); itemCount: -1; icon: ""; selected: false
                    %2
                }
                function pictureUrl() { return String(entry.dragImage) }
            }
        )").arg(delegate, delegate == "FileRow" ? "depth: 0; expanded: false" : "",
               delegate == "FileRow" ? "32" : "160").toUtf8(),
                          QUrl::fromLocalFile(sourceFolder() + "/DelegateDragPictureTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *entry = root->findChild<QQuickItem *>("entry");
        QVERIFY(entry);
        // Move out and back in: the real hover handler must precompute the
        // picture and keep its still-live URL for the drag.
        QTest::mouseMove(window, QPoint(600, 220));
        QTest::mouseMove(window, entry->mapToScene(QPointF(100, 16)).toPoint());
        QVariant url;
        QTRY_VERIFY((QMetaObject::invokeMethod(root.get(), "pictureUrl", Q_RETURN_ARG(QVariant, url)),
                     !url.toString().isEmpty()));
        auto *picture = entry->findChild<DragPicture *>();
        QVERIFY(picture);
        QCOMPARE(QUrl(url.toString()), picture->url());
    }

    void foldersSpringOpenUnderHeldFiles_data()
    {
        QTest::addColumn<QString>("delegate");
        QTest::newRow("list-and-columns") << QString("FileRow");
        QTest::newRow("grid") << QString("FileTile");
    }

    // Files held over a folder for a second open it, so they can be
    // dropped somewhere inside. Carried off sooner, it stays shut.
    void foldersSpringOpenUnderHeldFiles()
    {
        QFETCH(QString, delegate);
        QTemporaryDir home;
        QDir(home.path()).mkpath("folder");
        write(home.filePath("notes.txt"), "x");
        Backend backend(home.path());
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), sourceFolder() + "/i18n");
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("folder", home.filePath("folder"));
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(QString(R"(
            import QtQuick
            Window {
                width: 640; height: 240; visible: true
                property int opened: 0
                %1 {
                    width: 300; y: 20; height: %3
                    index: 0; name: "folder"; path: folder; isDir: true
                    kind: "folder"; mime: "inode/directory"; extension: ""
                    size: 0; modified: new Date(0); itemCount: 0; icon: ""; selected: false
                    %2
                    onActivated: opened += 1
                }
            }
        )").arg(delegate, delegate == "FileRow" ? "depth: 0; expanded: false" : "",
               delegate == "FileRow" ? "32" : "160").toUtf8(),
                          QUrl::fromLocalFile(sourceFolder() + "/SpringOpenTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));

        QMimeData data;
        data.setUrls({QUrl::fromLocalFile(home.filePath("notes.txt"))});
        const auto hold = [&] {
            QDragEnterEvent enter(QPointF(100, 36), Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
            QGuiApplication::sendEvent(window, &enter);
            QVERIFY(enter.isAccepted());
        };
        hold();
        // Timing test: leave before SpringOpen's 1000 ms animation completes,
        // then wait past the full duration to confirm leaving cancelled it.
        QTest::qWait(300);
        QDragLeaveEvent leave;
        QGuiApplication::sendEvent(window, &leave);
        QTest::qWait(1200);
        QCOMPARE(root->property("opened").toInt(), 0);

        hold();
        // Negative invariant: must not open before SpringOpen's 700 ms pause + blinks elapse.
        QTest::qWait(600);
        QCOMPARE(root->property("opened").toInt(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(root->property("opened").toInt(), 1, 1500);
    }

    // The list gives the rows it scrolls out to the files it scrolls in.
    // One that lands under a still pointer is still hovered, so it takes a
    // new picture for dragging there rather than keep its last file's.
    void listRowsReusedUnderThePointerRetakeTheirDragPicture()
    {
        QTemporaryDir home;
        for (int i = 0; i < 100; ++i)
            write(home.filePath(QString("file%1.txt").arg(i, 3, 10, QChar('0'))), "x");
        Backend backend(home.path());
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), sourceFolder() + "/i18n");
        std::unique_ptr<QQmlPropertyMap> plugins(QQmlPropertyMap::create());
        plugins->insert("views", QVariantMap{});
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", plugins.get());
        backend.navigate(home.path());
        QTRY_COMPARE(backend.folder()->count(), 100);
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                width: 640; height: 320; visible: true
                FolderList { id: list; objectName: "list"; anchors.fill: parent }
                function pictureUrl(index) { return String(list.itemAtIndex(index).dragImage) }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ReusedRowTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *list = root->findChild<QQuickItem *>("list");
        QVERIFY(list);
        const auto row = [&](int index) {
            QQuickItem *item = nullptr;
            QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, item), Q_ARG(int, index));
            return item;
        };
        const auto picture = [&](int index) {
            QVariant url;
            QMetaObject::invokeMethod(root.get(), "pictureUrl", Q_RETURN_ARG(QVariant, url), Q_ARG(QVariant, index));
            return url.toString();
        };
        QTRY_VERIFY(row(2));
        QTest::mouseMove(window, QPoint(600, 300));
        QTest::mouseMove(window, row(2)->mapToScene(QPointF(100, 16)).toPoint());
        QTRY_VERIFY(!picture(2).isEmpty());
        const QString before = picture(2);

        // Pages on, between two frames, another file is where file 2 was,
        // in the row file 2 had.
        QPointer<QQuickItem> reused = row(2);
        QMetaObject::invokeMethod(list, "positionViewAtIndex", Q_ARG(int, 50), Q_ARG(int, 1));
        QMetaObject::invokeMethod(list, "forceLayout");
        QVERIFY(reused && reused->isVisible());
        const int index = reused->property("index").toInt();
        QVERIFY(index > 2);
        QMetaObject::invokeMethod(list, "positionViewAtIndex", Q_ARG(int, index - 2), Q_ARG(int, 1));
        QMetaObject::invokeMethod(list, "forceLayout");
        QCOMPARE(row(index), reused.data());
        QTRY_VERIFY(!picture(index).isEmpty() && picture(index) != before);
    }

    void foldersRememberTheirOrderAndPassItDown()
    {
        QTemporaryDir home;
        for (const char *dir : {"Downloads/monkey/deep", "Downloads/zebra", "Music"})
            QDir(home.path()).mkpath(dir);
        const QString downloads = home.filePath("Downloads"), monkey = home.filePath("Downloads/monkey");
        Backend backend(home.path());
        backend.navigate(downloads);
        QCOMPARE(backend.folder()->sortMode(), QString("name"));
        backend.chooseSort("modified");

        // The folders inside take it, however deep; the ones beside don't.
        backend.navigate(monkey);
        QCOMPARE(backend.folder()->sortMode(), QString("modified"));
        backend.navigate(monkey + "/deep");
        QCOMPARE(backend.folder()->sortMode(), QString("modified"));
        backend.navigate(home.filePath("Music"));
        QCOMPARE(backend.folder()->sortMode(), QString("name"));
        backend.navigate(home.path());
        QCOMPARE(backend.folder()->sortMode(), QString("name"));

        // A folder inside can have its own, which its parent's doesn't undo.
        backend.navigate(monkey);
        backend.chooseSort("size");
        backend.navigate(downloads);
        QCOMPARE(backend.folder()->sortMode(), QString("modified"));
        backend.chooseSort("kind");
        backend.navigate(home.filePath("Downloads/zebra"));
        QCOMPARE(backend.folder()->sortMode(), QString("kind"));
        backend.back();
        backend.back();
        QCOMPARE(backend.path(), monkey);
        QCOMPARE(backend.folder()->sortMode(), QString("size"));
        QCOMPARE(Backend::sortFor(monkey + "/deep"), QString("size"));

        // Kept for the next launch, and for every window: another pane
        // arrives in the same orders.
        Backend other(home.path());
        other.navigate(monkey + "/deep");
        QCOMPARE(other.folder()->sortMode(), QString("size"));

        // Put back in its parent's order, a folder follows the parent again.
        backend.chooseSort("kind");
        backend.navigate(downloads);
        backend.chooseSort("oldest");
        QCOMPARE(Backend::sortFor(monkey), QString("oldest"));

        // Choosing the order a folder already has, now its parent's too,
        // frees it to follow the parent.
        backend.navigate(monkey);
        backend.chooseSort("size");
        backend.navigate(downloads);
        backend.chooseSort("size");
        backend.navigate(monkey);
        backend.chooseSort("size");
        backend.navigate(downloads);
        backend.chooseSort("name");
        QCOMPARE(Backend::sortFor(monkey), QString("name"));
    }

    void foldersRememberOrderWhenSettingsDirDoesNotExist()
    {
        QTemporaryDir home, freshSettings;
        QVERIFY(home.isValid());
        QVERIFY(freshSettings.isValid());
        QVERIFY(QDir(home.path()).mkpath("Downloads"));
        const QString downloads = home.filePath("Downloads");
        const QString previousSettings = slotConfig->filePath("folio.conf");
        const QString missingDirSettings = freshSettings.filePath("missing/nested/folio.conf");
        QVERIFY(!QFileInfo::exists(QFileInfo(missingDirSettings).absolutePath()));

        Backend::setSettingsFile(missingDirSettings);
        const auto restore = qScopeGuard([previousSettings] {
            Backend::setSettingsFile(previousSettings);
        });

        Backend backend(home.path());
        backend.navigate(downloads);
        QCOMPARE(backend.folder()->sortMode(), QString("name"));
        backend.chooseSort("modified");
        QVERIFY(QFileInfo::exists(missingDirSettings));
        QCOMPARE(Backend::sortFor(downloads), QString("modified"));

        // Flush the in-memory sorts cache by querying another file, then reload
        // from disk in a fresh Backend instance.
        Backend::setSettingsFile(previousSettings);
        (void)Backend::sortFor(downloads);
        Backend::setSettingsFile(missingDirSettings);

        Backend other(home.path());
        other.navigate(downloads);
        QCOMPARE(other.folder()->sortMode(), QString("modified"));
    }

    void columnsShowEachFolderInItsOwnOrder()
    {
        QTemporaryDir home;
        QDir(home.path()).mkpath("Downloads/monkey/deep");
        const QString downloads = home.filePath("Downloads"), monkey = home.filePath("Downloads/monkey");
        Backend backend(home.path());
        backend.navigate(downloads);
        backend.chooseSort("modified");
        backend.navigate(monkey + "/deep");
        backend.chooseSort("size");
        backend.goUp();
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                width: 900; height: 480; visible: true
                property alias cursor: folderView.currentIndex
                FolderColumns { id: folderView; anchors.fill: parent; Component.onCompleted: focusView() }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ColumnsSortTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        // The orders of the folders the columns show, the one shown too.
        const auto orders = [&] {
            QStringList found;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                auto *model = qobject_cast<FolderModel *>(item->property("model").value<QObject *>());
                if (model && !model->path().isEmpty())
                    found << QFileInfo(model->path()).fileName() + ":" + model->sortMode();
                for (auto *child : item->childItems())
                    walk(child);
            };
            walk(qobject_cast<QQuickWindow *>(root.get())->contentItem());
            found.removeDuplicates();
            found.sort();
            return found;
        };
        // The cursor on deep, its contents beside it in deep's order; the
        // folders above in their own.
        QTRY_COMPARE(backend.folder()->rowCount(), 1);
        root->setProperty("cursor", 0);
        QTRY_VERIFY2(orders().contains("deep:size"), qPrintable(orders().join(" ")));
        QVERIFY(orders().contains("Downloads:modified"));
        QVERIFY(orders().contains(QFileInfo(home.path()).fileName() + ":name"));
        // A choice in the folder shown reaches the columns as it's made:
        // deep keeps its own, home its own.
        backend.chooseSort("oldest");
        QStringList expected({"Downloads:modified", QFileInfo(home.path()).fileName() + ":name", "deep:size", "monkey:oldest"});
        expected.sort();
        QTRY_COMPARE(orders(), expected);
    }

    void columnsLoadAncestorsWhenFirstShown_data()
    {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("ltr") << false;
        QTest::newRow("rtl") << true;
    }

    void columnsLoadAncestorsWhenFirstShown()
    {
        QFETCH(bool, mirrored);
        QTemporaryDir home, outside;
        QVERIFY(home.isValid());
        QVERIFY(outside.isValid());
        for (int i = 0; i < 40; ++i)
            QVERIFY(QDir().mkpath(home.filePath("ahead" + QString::number(i))));
        QString deep = home.path();
        for (int depth = 0; depth < 8; ++depth) {
            deep += "/step";
            QVERIFY(QDir().mkpath(deep));
        }
        write(deep + "/last.txt", "x");
        Backend backend(home.path());
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                property bool mirrored
                width: 783; height: 480; visible: true
                Item {
                    anchors.fill: parent
                    LayoutMirroring.enabled: mirrored
                    LayoutMirroring.childrenInherit: true
                    FolderColumns { id: columns; anchors.fill: parent }
                }
                function pick(path) { columns.startAt(path) }
                function oldest() {
                    const flick = columns.children[columns.children.length - 1]
                    flick.contentX = mirrored ? flick.contentWidth - flick.width : 0
                }
                function newest() { columns.revealEnd() }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ColumnsLazyTest.qml"));
        std::unique_ptr<QObject> root(component.createWithInitialProperties({{"mirrored", mirrored}}));
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        const auto lists = [&] {
            QMap<QString, QQuickItem *> found;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                auto *model = qobject_cast<FolderModel *>(item->property("model").value<QObject *>());
                if (model && !model->path().isEmpty())
                    found.insert(model->path(), item);
                for (auto *child : item->childItems()) walk(child);
            };
            walk(window->contentItem());
            return found;
        };
        // Pick a deep place as the sidebar does: ancestors start hidden.
        QMetaObject::invokeMethod(root.get(), "pick", Q_ARG(QVariant, deep));
        backend.navigate(deep);
        QTRY_COMPARE(backend.folder()->count(), 1);
        QTRY_VERIFY(lists().size() >= 2);
        QVERIFY2(lists().size() <= 3, "hidden ancestors must not create models");
        QVERIFY(!lists().contains(home.path()));
        write(home.filePath("late.txt"), "fresh");
        QMetaObject::invokeMethod(root.get(), "oldest");
        QTRY_VERIFY(lists().contains(home.path()));
        auto *column = lists().value(home.path());
        auto *model = qobject_cast<FolderModel *>(column->property("model").value<QObject *>());
        QTRY_VERIFY(model->indexOf("late.txt") >= 0);
        QTRY_VERIFY(column->property("contentHeight").toReal() > 800);
        const auto highlighted = [&] {
            bool found = false;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (item->property("path").toString() == home.filePath("step") && item->property("trail").toBool()) {
                    const qreal y = item->mapToItem(column, QPointF()).y();
                    found = y >= 0 && y + item->height() <= column->height();
                }
                for (auto *child : item->childItems()) walk(child);
            };
            walk(column);
            return found;
        };
        QTRY_VERIFY(highlighted());
        column->setProperty("contentY", 300.0);
        const qreal scroll = column->property("contentY").toReal();
        QMetaObject::invokeMethod(root.get(), "newest");
        const auto offscreen = [&] {
            const qreal x = column->mapToItem(window->contentItem(), QPointF()).x();
            return x + column->width() <= 0 || x >= window->width();
        };
        QTRY_VERIFY(offscreen());
        QMetaObject::invokeMethod(root.get(), "oldest");
        QTRY_VERIFY(!offscreen());
        QTRY_COMPARE(lists().value(home.path()), column);
        QCOMPARE(column->property("contentY").toReal(), scroll);
        // The real drop handler still targets this ancestor after revealing it.
        const QString parcel = outside.filePath("parcel.txt");
        write(parcel, "parcel");
        QMimeData data;
        data.setUrls({QUrl::fromLocalFile(parcel)});
        // A file row lets the column handle the drop; a folder row would
        // correctly drop into that child instead.
        column->setProperty("contentY", column->property("contentHeight").toReal() - column->height());
        QQuickItem *fileRow = nullptr;
        const auto findFile = [&] {
            fileRow = nullptr;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (item->property("path").toString() == home.filePath("late.txt")) fileRow = item;
                for (auto *child : item->childItems()) walk(child);
            };
            walk(column);
            if (!fileRow) return false;
            const qreal y = fileRow->mapToItem(column, QPointF()).y();
            return y >= 0 && y + fileRow->height() <= column->height();
        };
        QTRY_VERIFY(findFile());
        const QPointF at = fileRow->mapToItem(window->contentItem(), QPointF(100, fileRow->height() / 2));
        QDragEnterEvent enter(at, Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &enter);
        QDropEvent drop(at, Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &drop);
        QVERIFY(drop.isAccepted());
        QTRY_VERIFY(QFileInfo::exists(home.filePath("parcel.txt")));
    }

    // A name that looks like markup is drawn as written, in the list and
    // the grid alike, not as rich text that's bold and without its tags.
    void namesDrawAsPlainText()
    {
        QTemporaryDir home;
        const QString name = "<b>bold.txt";
        write(home.filePath(name), "x");
        Backend backend(home.path());
        backend.navigate(home.path());
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QTRY_COMPARE(backend.folder()->rowCount(), 1);
        for (const QString &view : QStringList{"FolderList", "FolderGrid"}) {
            QQmlComponent component(&engine);
            component.setData(QString(R"(
                import QtQuick
                Window {
                    width: 900; height: 480; visible: true
                    %1 { anchors.fill: parent }
                }
            )").arg(view).toUtf8(), QUrl::fromLocalFile(sourceFolder() + "/PlainNamesTest.qml"));
            std::unique_ptr<QObject> root(component.create());
            QVERIFY2(root, qPrintable(component.errorString()));
            QList<QQuickItem *> labels;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (item->property("text").toString() == name && item->property("textFormat").isValid())
                    labels << item;
                for (auto *child : item->childItems())
                    walk(child);
            };
            QTRY_VERIFY2((labels.clear(), walk(qobject_cast<QQuickWindow *>(root.get())->contentItem()), !labels.isEmpty()),
                         qPrintable(view));
            for (QQuickItem *label : labels)
                QCOMPARE(label->property("textFormat").toInt(), int(Qt::PlainText));
        }
    }

    // A place picked in the sidebar is the first column shown, with the
    // folders above it scrolled out of sight to the left; going up shows
    // them again.
    void columnsStartAtAPlacePicked()
    {
        QTemporaryDir home;
        QDir(home.path()).mkpath("Dropbox/Audio");
        QDir(home.path()).mkpath("Work");
        const QString dropbox = home.filePath("Dropbox");
        Backend backend(home.path());
        backend.navigate(home.filePath("Work"));
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                width: 1200; height: 480; visible: true
                FolderColumns { id: folderView; anchors.fill: parent; Component.onCompleted: focusView() }
                function startAt(path) { folderView.startAt(path) }
                function scrolled() {
                    const flick = folderView.children[folderView.children.length - 1]
                    return flick.contentX
                }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ColumnsStartTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        const auto scrolled = [&] {
            QVariant x;
            QMetaObject::invokeMethod(root.get(), "scrolled", Q_RETURN_ARG(QVariant, x));
            return x.toReal();
        };
        // Wide enough for home, Work and more: nothing's scrolled.
        QTRY_COMPARE(backend.path(), home.filePath("Work"));
        QCOMPARE(scrolled(), 0.0);
        // Dropbox from the sidebar: home's column is out of sight.
        QMetaObject::invokeMethod(root.get(), "startAt", Q_ARG(QVariant, dropbox));
        backend.navigate(dropbox);
        QTRY_COMPARE(scrolled(), 261.0);
        // Deeper, it stays out of sight.
        backend.navigate(dropbox + "/Audio");
        QTRY_COMPARE(scrolled(), 261.0);
        // Back up to Dropbox and then home, it's shown again.
        backend.goUp();
        QTRY_COMPARE(scrolled(), 261.0);
        backend.goUp();
        QTRY_COMPARE(scrolled(), 0.0);
        // Picking where it already is starts there too.
        backend.navigate(dropbox);
        QTRY_COMPARE(scrolled(), 0.0);
        QMetaObject::invokeMethod(root.get(), "startAt", Q_ARG(QVariant, dropbox));
        QTRY_COMPARE(scrolled(), 261.0);
    }

    // A click on a folder in the last column, the one showing what's inside
    // the selected folder, goes there: the folder it's in is shown, with it
    // selected and its own contents beside it.
    void columnsClickIntoTheLastColumn()
    {
        QTemporaryDir home;
        QDir(home.path()).mkpath("Documents/Racing/2025/Le Mans");
        Backend backend(home.path());
        backend.navigate(home.filePath("Documents"));
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                width: 1200; height: 480; visible: true
                property alias cursor: folderView.currentIndex
                readonly property string selected: folderView.selected.name || ""
                FolderColumns { id: folderView; anchors.fill: parent; Component.onCompleted: focusView() }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ColumnsClickTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QTRY_COMPARE(backend.folder()->rowCount(), 1);
        root->setProperty("cursor", 0);
        QTRY_COMPARE(root->property("selected").toString(), QString("Racing"));
        // home's column, Documents', then Racing's contents: 2025.
        auto *insideModel = window->findChild<FolderModel *>();
        QVERIFY(insideModel);
        QTRY_VERIFY(insideModel->path() == home.filePath("Documents/Racing")
                    && !insideModel->loading() && insideModel->rowCount() == 1);
        QQuickItem *insideRow = nullptr;
        QTRY_VERIFY((insideRow = findVisibleItem(window->contentItem(), [&](QQuickItem *item) {
            return item->property("path").toString() == home.filePath("Documents/Racing/2025")
                   && item->width() > 0 && item->height() > 0;
        })) != nullptr);
        QTest::mouseClick(window, Qt::LeftButton, {},
                          insideRow->mapToScene(QPointF(insideRow->width() / 2, insideRow->height() / 2)).toPoint());
        QTRY_COMPARE(backend.path(), home.filePath("Documents/Racing"));
        QTRY_COMPARE(root->property("selected").toString(), QString("2025"));
    }

    // An unreadable folder's preview column says why it couldn't be read,
    // wrapped inside the column, rather than claiming "No items" like an empty one.
    void columnsPreviewShowsErrorForUnreadableFolder()
    {
        if (::geteuid() == 0)
            QSKIP("root can read chmod 000 directories");
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QString empty = home.filePath("empty");
        const QString locked = home.filePath("locked");
        QVERIFY(QDir().mkdir(empty));
        QVERIFY(QDir().mkdir(locked));
        write(home.filePath("readme.txt"), "hello");
        QCOMPARE(::chmod(QFile::encodeName(locked).constData(), 0000), 0);
        const auto unlock = qScopeGuard([&] {
            ::chmod(QFile::encodeName(locked).constData(), 0755);
        });

        Backend backend(home.path());
        backend.navigate(home.path());
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                width: 900; height: 480; visible: true
                property alias cursor: folderView.currentIndex
                FolderColumns { id: folderView; anchors.fill: parent; Component.onCompleted: focusView() }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ColumnsUnreadableTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QTRY_COMPARE(backend.folder()->rowCount(), 3);

        const auto placeholderOf = [](QQuickItem *column) -> QQuickItem * {
            for (auto *child : column->childItems())
                if (child->property("text").isValid())
                    return child;
            return nullptr;
        };

        auto *insideModel = window->findChild<FolderModel *>();
        QVERIFY(insideModel);
        auto *insideColumn = qobject_cast<QQuickItem *>(insideModel->parent());
        QVERIFY(insideColumn);
        QQuickItem *placeholder = placeholderOf(insideColumn);
        QVERIFY(placeholder);

        // Selecting the unreadable folder shows the permission error wrapped inside the column.
        root->setProperty("cursor", backend.folder()->indexOf("locked"));
        const QString expectedError = QObject::tr("You don't have permission to open this folder.");
        QTRY_VERIFY(insideModel->path() == locked && !insideModel->loading() && insideModel->error() == expectedError);
        QVERIFY(placeholder->isVisible());
        QCOMPARE(placeholder->property("text").toString(), expectedError);
        QVERIFY(placeholder->x() >= 0);
        QVERIFY(placeholder->x() + placeholder->width() <= insideColumn->width());
        QVERIFY(placeholder->property("paintedWidth").toReal() <= placeholder->width() + 1);

        // Selecting a file clears the preview column's path and error.
        root->setProperty("cursor", backend.folder()->indexOf("readme.txt"));
        QTRY_VERIFY(insideModel->path().isEmpty());
        QVERIFY(insideModel->error().isEmpty());

        // Selecting a genuinely empty folder still shows "No items".
        root->setProperty("cursor", backend.folder()->indexOf("empty"));
        QTRY_VERIFY(insideModel->path() == empty && !insideModel->loading());
        QVERIFY(insideModel->error().isEmpty());
        QVERIFY(placeholder->isVisible());
        QCOMPARE(placeholder->property("text").toString(), QString("No items"));
    }

    // The list's tree: a folder opened in place lists its items under it a
    // level in, read again with the folder when anything changes; closed,
    // they go, with anything opened or selected inside.
    void folderOpensFoldersInPlace()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("alpha/inner");
        QDir(dir.path()).mkpath("beta");
        write(dir.filePath("alpha/x.txt"), "x");
        write(dir.filePath("alpha/inner/deep.txt"), "x");
        write(dir.filePath("top.txt"), "x");
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));
        const auto names = [&] {
            QStringList list;
            for (int row = 0; row < model.count(); ++row)
                list << QString(model.get(row).value("depth").toInt() * 2, ' ') + model.get(row).value("name").toString();
            return list;
        };
        QCOMPARE(names(), QStringList({"alpha", "beta", "top.txt"}));
        QVERIFY(model.expandable());

        model.setExpanded(0, true);
        QVERIFY(model.isExpanded(0));
        QTRY_COMPARE(names(), QStringList({"alpha", "  inner", "  x.txt", "beta", "top.txt"}));
        QCOMPARE(model.parentRow(2), 0);
        QCOMPARE(model.parentRow(3), -1);
        // Only the folder's own items go by their names.
        QCOMPARE(model.indexOf("x.txt"), -1);
        QCOMPARE(model.indexOfPath(dir.filePath("alpha/x.txt")), 2);

        // A level deeper still.
        model.setExpanded(1, true);
        QTRY_COMPARE(names(), QStringList({"alpha", "  inner", "    deep.txt", "  x.txt", "beta", "top.txt"}));

        // A file added inside shows, the folder read again with it.
        write(dir.filePath("alpha/y.txt"), "y");
        QTRY_COMPARE_WITH_TIMEOUT(names(), QStringList({"alpha", "  inner", "    deep.txt", "  x.txt", "  y.txt", "beta", "top.txt"}), 3000);

        // Closed, what's inside goes, the folder opened within it and what
        // was selected there too.
        model.selectRows({2, 4});
        QCOMPARE(model.selectedCount(), 2);
        model.setExpanded(0, false);
        QCOMPARE(names(), QStringList({"alpha", "beta", "top.txt"}));
        QCOMPARE(model.selectedCount(), 0);
        model.setExpanded(0, true);
        QTRY_COMPARE(names(), QStringList({"alpha", "  inner", "  x.txt", "  y.txt", "beta", "top.txt"}));

        // Closed and opened again before its first reading is in, it lists
        // its items once, not once for each opening.
        model.setExpanded(0, false);
        model.setExpanded(0, true);
        model.setExpanded(0, false);
        model.setExpanded(0, true);
        QTRY_COMPARE(names(), QStringList({"alpha", "  inner", "  x.txt", "  y.txt", "beta", "top.txt"}));
        // Negative invariant: no stale concurrent expand reply duplicates the rows later.
        QTest::qWait(200);
        QCOMPARE(names(), QStringList({"alpha", "  inner", "  x.txt", "  y.txt", "beta", "top.txt"}));

        // One that can't be read closes again, saying why, rather than
        // looking empty.
        QSignalSpy failed(&model, &FolderModel::expandFailed);
        QVERIFY(QFile::setPermissions(dir.filePath("beta"), QFileDevice::Permissions()));
        model.setExpanded(4, true);
        QTRY_COMPARE(failed.count(), 1);
        QVERIFY(failed.last().first().toString().startsWith("beta: "));
        QVERIFY(!model.isExpanded(4));
        QCOMPARE(names(), QStringList({"alpha", "  inner", "  x.txt", "  y.txt", "beta", "top.txt"}));
        QVERIFY(QFile::setPermissions(dir.filePath("beta"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        // Files and the folder's other views don't open.
        model.setExpanded(5, true);
        QVERIFY(!model.isExpanded(5));
        model.collapseAll();
        QCOMPARE(names(), QStringList({"alpha", "beta", "top.txt"}));

        // A search is a flat list, and nothing opens in it.
        model.setExpanded(0, true);
        QTRY_COMPARE(model.count(), 6);
        model.setQuery("x");
        QVERIFY(!model.expandable());
        QVERIFY(loaded.wait(3000));
        QVERIFY(!names().join(",").contains("  "));
        model.setQuery({});
        QVERIFY(loaded.wait(3000));
        QCOMPARE(names(), QStringList({"alpha", "beta", "top.txt"}));
    }

    void folderListsDirectoriesFirstWithoutHidden()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("zeta");
        write(dir.filePath("alpha.md"), "# hi");
        write(dir.filePath("photo10.jpg"), "x");
        write(dir.filePath("photo9.jpg"), "x");
        write(dir.filePath(".secret"), "x");

        QString error;
        const auto entries = FolderModel::list(dir.path(), false, "name", &error);
        QVERIFY(error.isEmpty());
        QStringList names;
        for (const auto &e : entries) names << e.name;
        // Folders first, then natural order, so photo9 comes before photo10.
        QCOMPARE(names, QStringList({"zeta", "alpha.md", "photo9.jpg", "photo10.jpg"}));
        QCOMPARE(entries.at(0).kind, QString("folder"));
        QCOMPARE(entries.at(1).kind, QString("text"));
        QCOMPARE(entries.at(2).kind, QString("image"));
        QCOMPARE(entries.at(2).extension, QString("JPG"));

        QCOMPARE(FolderModel::list(dir.path(), true, "name", &error).size(), 5);
    }

    void folderListMatchesEntryForMimeExceptions()
    {
        // Fast extension-cached listing in list() must produce the exact same
        // MIME type, kind and extension as entryFor() for literal filenames,
        // compound extensions, case-sensitive and uppercase extensions,
        // dotfiles, backup suffixes and repeated extensions.
        QTemporaryDir dir;
        const QStringList files{
            "CMakeLists.txt", "Makefile", "README", "README.md", "meson.build",
            "archive.tar.gz", "backup.tar.xz", "icon.svg.gz", "types.d.ts",
            "main.C", "main.c", "PHOTO.JPG", "photo.jpg", "NOTES.TXT",
            ".bashrc", "notes.txt~", "page.1", "001.vdr",
            "a.txt", "b.txt", "c.png", "d.png", "e.cpp", "f.cpp",
        };
        for (const QString &name : files)
            write(dir.filePath(name), "x");

        QString error;
        const auto listed = FolderModel::list(dir.path(), true, "name", &error);
        QVERIFY(error.isEmpty());
        QCOMPARE(listed.size(), files.size());

        const QMimeDatabase mimes;
        for (const auto &entry : listed) {
            const auto expected = FolderModel::entryFor(QFileInfo(entry.path), mimes);
            QCOMPARE(entry.mime, expected.mime);
            QCOMPARE(entry.kind, expected.kind);
            QCOMPARE(entry.extension, expected.extension);
        }
    }

    void folderSortsByTheGivenLanguagesAlphabet()
    {
        // Swedish puts å after z; English sorts it with a.
        QTemporaryDir dir;
        write(dir.filePath("zeta.txt"), "x");
        write(dir.filePath("åsa.txt"), "x");
        auto names = [&](const QLocale &locale) {
            QStringList out;
            for (const auto &e : FolderModel::list(dir.path(), false, "name", nullptr, {}, locale))
                out << e.name;
            return out;
        };
        QCOMPARE(names(QLocale("sv_SE")), QStringList({"zeta.txt", "åsa.txt"}));
        QCOMPARE(names(QLocale("en_US")), QStringList({"åsa.txt", "zeta.txt"}));
    }

    void folderReportsMissingFolders()
    {
        QString error;
        QVERIFY(FolderModel::list("/definitely/not/here", false, "name", &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }

    void folderSummaryCountsAndPeeks()
    {
        QTemporaryDir dir;
        write(dir.filePath("a.jpg"), "x");
        write(dir.filePath("b.png"), "x");
        write(dir.filePath("c.png"), "x");
        write(dir.filePath("notes.txt"), "x");
        write(dir.filePath(".hidden"), "x");
        FolderModel::Entry entry;
        entry.path = dir.path();
        FolderModel::summarize(entry, false);
        QCOMPARE(entry.itemCount, 4);
        QCOMPARE(entry.peek.size(), 2);
        // The folder counts just count, the hidden only when they show.
        QCOMPARE(FolderModel::itemCount(dir.path(), false), 4);
        QCOMPARE(FolderModel::itemCount(dir.path(), true), 5);
        // Stopped partway through, a count is unknown rather than partial.
        int checks = 0;
        QCOMPARE(FolderModel::itemCount(dir.path(), false, [&] { return ++checks > 1; }), -1);
    }

    void folderModelLoadsInTheBackground()
    {
        QTemporaryDir dir;
        write(dir.filePath("one.txt"), "x");
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 1);
        QCOMPARE(model.get(0).value("name").toString(), QString("one.txt"));
        QCOMPARE(model.indexOf("one.txt"), 0);
    }

    void folderSearchesEveryFolderBelow()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("Photos/2024");
        QDir(dir.path()).mkpath(".cache");
        write(dir.filePath("beach notes.txt"), "x");
        write(dir.filePath("Photos/2024/Beach.jpg"), "x");
        write(dir.filePath("Photos/city.jpg"), "x");
        write(dir.filePath(".cache/beach.tmp"), "x");

        auto names = [&](bool hidden) {
            QStringList out;
            for (const auto &e : FolderModel::search(dir.path(), "beach", hidden, "name"))
                out << e.name;
            return out.join(", ");
        };
        // Named by where they are, ignoring case, hidden ones only when shown.
        QCOMPARE(names(false), QString("beach notes.txt, Photos/2024/Beach.jpg"));
        QCOMPARE(names(true), QString(".cache/beach.tmp, beach notes.txt, Photos/2024/Beach.jpg"));
        // Stopped, it gives nothing rather than half an answer.
        QVERIFY(FolderModel::search(dir.path(), "beach", false, "name", [] { return true; }).isEmpty());

        // In the model, a query swaps the folder for its matches; clearing
        // it, or going elsewhere, brings the folder back.
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 2);
        model.setQuery("BEACH");
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 2);
        QCOMPARE(model.get(1).value("path").toString(), dir.filePath("Photos/2024/Beach.jpg"));
        model.setQuery("");
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.indexOf("Photos"), 0);
        model.setQuery("city");
        QVERIFY(loaded.wait(3000));
        model.setPath(dir.filePath("Photos"));
        QVERIFY(model.query().isEmpty());
    }

    // A search tells what it finds as it goes, rather than all at the end:
    // a big tree could keep the window showing nothing for a long while.
    void folderSearchShowsMatchesAsTheyreFound()
    {
        QTemporaryDir dir;
        for (int i = 0; i < 40; ++i) {
            const QString folder = QString("d%1").arg(i, 2, 10, QLatin1Char('0'));
            QDir(dir.path()).mkpath(folder);
            write(dir.filePath(folder + "/match-" + folder + ".txt"), "x");
            write(dir.filePath(folder + "/other.txt"), "x");
        }
        // A slow walk (each look at the stop check takes a while), so the
        // matches come in several batches before it's done.
        QStringList told;
        int batches = 0;
        const auto found = FolderModel::search(dir.path(), "match", false, "name",
            [] { QThread::usleep(2000); return false; }, 1000, QLocale(), {},
            [&](const QVector<FolderModel::Entry> &batch) {
                ++batches;
                for (const auto &e : batch)
                    told << e.name;
            });
        QVERIFY2(batches > 1, qPrintable(QString::number(batches)));
        QStringList all;
        for (const auto &e : found)
            all << e.name;
        QCOMPARE(all.size(), 40);
        told.sort();
        QCOMPARE(told, all);

        // The model shows a new search from empty, at once, not the folder it
        // searches; and ends with its matches in the folder's order.
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 40);
        model.setQuery("match");
        QCOMPARE(model.count(), 0);
        QVERIFY(model.loading());
        QTRY_VERIFY(!model.loading());
        QCOMPARE(model.count(), 40);
        for (int row = 0; row < 40; ++row)
            QCOMPARE(model.get(row).value("name").toString(), all.at(row));
        // The same search again (the folder changed) keeps its matches up,
        // and what was selected and is gone is no longer selected.
        model.selectRows({0, 1});
        QVERIFY(QFile::remove(dir.filePath("d00/match-d00.txt")));
        model.reload();
        QCOMPARE(model.count(), 40);
        QTRY_VERIFY(!model.loading());
        QCOMPARE(model.count(), 39);
        QCOMPARE(model.selectedCount(), 1);
        QCOMPARE(model.selectedPaths(), QStringList({dir.filePath("d01/match-d01.txt")}));

        // A match found early is told before the walk ends, though nothing
        // else matches after it.
        QTemporaryDir quiet;
        write(quiet.filePath("early-match.txt"), "x");
        for (int i = 0; i < 30; ++i) {
            QDir(quiet.path()).mkpath(QString("f%1").arg(i));
            for (int j = 0; j < 5; ++j)
                write(quiet.filePath(QString("f%1/file-%2.txt").arg(i).arg(j)), "x");
        }
        int looks = 0, lookedWhenTold = -1;
        FolderModel::search(quiet.path(), "match", false, "name",
            [&] { ++looks; QThread::usleep(2000); return false; }, 1000, QLocale(), {},
            [&](const QVector<FolderModel::Entry> &) { if (lookedWhenTold < 0) lookedWhenTold = looks; });
        QVERIFY2(lookedWhenTold > 0 && lookedWhenTold < looks / 2,
                 qPrintable(QString("told at %1 of %2").arg(lookedWhenTold).arg(looks)));
    }

    void folderSearchFiltersByExtension()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("Photos/ext.d");
        write(dir.filePath("IMG_001.JPG"), "x");
        write(dir.filePath("IMG_002.png"), "x");
        write(dir.filePath("Photos/notes.txt"), "x");
        write(dir.filePath("Photos/IMG_x.jpg"), "x");
        auto names = [&](const QString &query) {
            QStringList out;
            for (const auto &e : FolderModel::search(dir.path(), query, false, "name"))
                out << e.name;
            return out.join(", ");
        };
        QCOMPARE(names("ext:jpg"), QString("IMG_001.JPG, Photos/IMG_x.jpg"));
        QCOMPARE(names("ext:.PNG,txt"), QString("IMG_002.png, Photos/notes.txt"));
        QCOMPARE(names("img ext:jpg"), QString("IMG_001.JPG, Photos/IMG_x.jpg"));
        // Plain text is matched as typed, spaces and all.
        write(dir.filePath("my  notes.txt"), "x");
        write(dir.filePath("my notes.txt"), "x");
        QCOMPARE(names("my  notes"), QString("my  notes.txt"));
    }

    void folderSearchSkipsSymlinkedFolders()
    {
        // A link back up the tree would otherwise be walked round and round.
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("real");
        write(dir.filePath("real/match.txt"), "x");
        QVERIFY(QFile::link(dir.path(), dir.filePath("loop")));
        const auto found = FolderModel::search(dir.path(), "match", false, "name");
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.first().name, QString("real/match.txt"));
    }

    void searchStartsOnItsFirstResult()
    {
        // A search lists its matches on the folder's own path, so it kept the
        // cursor's row as a re-read does, instead of starting on its first (#96).
        QTemporaryDir home, plugins;
        QVERIFY(QDir(home.path()).mkdir("files"));
        for (int i = 0; i < 12; ++i)
            write(home.filePath(QString("files/file-%1.txt").arg(i, 2, 10, QLatin1Char('0'))), "x");
        Backend backend(home.path());
        Theme theme(home.filePath("theme"));
        Places places(home.path());
        FileOps fileOps;
        Plugins bundled("en", {plugins.path()}, home.filePath("folio.conf"));
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", &bundled);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("places", &places);
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import QtQuick.Controls
            ApplicationWindow {
                width: 900; height: 620; visible: true
                property string viewMode: "columns"
                property real zoom: 1
                property bool split: false
                property bool helpVisible: false
                property var activePane: null
                function raise() {}
                function requestActivate() {}
                FolderPane { id: pane; anchors.fill: parent; focus: true }
                Component.onCompleted: activePane = pane
                readonly property var paneItem: pane
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/SearchFirstResultTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        auto *pane = root->property("paneItem").value<QObject *>();
        QVERIFY(pane);
        QVERIFY(QMetaObject::invokeMethod(pane, "focusView"));

        // Let the pane record the unfiltered folder before searching it.
        backend.navigate(home.filePath("files"));
        QTRY_COMPARE(backend.folder()->count(), 12);
        const auto cursor = [&] { return pane->property("current").toMap().value("path").toString(); };
        QTRY_COMPARE(cursor(), home.filePath("files/file-00.txt"));
        for (int i = 0; i < 5; ++i)
            QTest::keyClick(window, Qt::Key_Down);
        QTRY_COMPARE(cursor(), home.filePath("files/file-05.txt"));

        // Two matches, the first of them file-10: a new query starts on its
        // first result, not on the row the cursor had.
        backend.folder()->setQuery("file-1");
        QTRY_COMPARE(backend.folder()->count(), 2);
        QTRY_COMPARE(cursor(), home.filePath("files/file-10.txt"));

        // Ending it keeps the cursor on what it found.
        backend.folder()->setQuery(QString());
        QTRY_VERIFY(!backend.folder()->loading());
        QTRY_COMPARE(cursor(), home.filePath("files/file-10.txt"));
    }

    void newFolderInAnEarlierColumnAsksItsName()
    {
        // The columns view makes a folder in whichever column was right-
        // clicked, not only the one the pane is in; it's named all the same.
        QTemporaryDir home, plugins;
        QVERIFY(QDir(home.path()).mkdir("inner"));
        Backend backend(home.filePath("inner"));
        Theme theme(home.filePath("theme"));
        Places places(home.path());
        FileOps fileOps;
        Plugins bundled("en", {plugins.path()}, home.filePath("folio.conf"));
        Translator translator(home.filePath("language"), home.path());
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", &bundled);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("places", &places);
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import QtQuick.Controls
            ApplicationWindow {
                width: 900; height: 620; visible: true
                property string viewMode: "columns"
                property real zoom: 1
                property bool split: false
                property bool helpVisible: false
                property var activePane: null
                function raise() {}
                function requestActivate() {}
                FolderPane { id: pane; anchors.fill: parent; focus: true }
                Component.onCompleted: activePane = pane
                readonly property var paneItem: pane
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/NewFolderNameTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *pane = root->property("paneItem").value<QObject *>();
        QVERIFY(pane);
        QVERIFY(!pane->property("asking").toBool());

        fileOps.newFolder(home.path());
        QVERIFY(QFileInfo(home.filePath("Untitled Folder")).isDir());
        QTRY_VERIFY(pane->property("asking").toBool());
    }

    void folderModelSwapsFoldersWithoutAnEmptyFrame()
    {
        QTemporaryDir a, b;
        write(a.filePath("one.txt"), "x");
        write(b.filePath("two.txt"), "x");
        write(b.filePath("three.txt"), "x");
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(a.path());
        QVERIFY(loaded.wait(3000));

        // Moving on keeps the old entries until the new ones are in.
        QSignalSpy counts(&model, &FolderModel::countChanged);
        model.setPath(b.path());
        QCOMPARE(model.count(), 1);
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 2);
        QCOMPARE(counts.count(), 1); // straight from one to two, never zero

        // A column with no folder clears at once.
        model.setPath(QString());
        QCOMPARE(model.count(), 0);

        // Going back to a folder just seen shows it in the same step, and
        // the background re-read leaves it alone when nothing changed.
        loaded.clear();
        model.setPath(a.path());
        QCOMPARE(model.count(), 1);
        QCOMPARE(loaded.count(), 1);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QVERIFY(loaded.wait(3000));
        QCOMPARE(resets.count(), 0);
        QCOMPARE(model.count(), 1);
    }

    void folderModelCountsFoldersAfterAQuickReread()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("Photos");
        QDir(dir.path()).mkpath("Music");
        write(dir.filePath("Photos/a.jpg"), "x");
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));
        // A re-read before the counts came in still ends with them.
        model.reload();
        QVERIFY(loaded.wait(3000));
        QTRY_COMPARE(model.get(0).value("itemCount").toInt(), 0);
        QTRY_COMPARE(model.get(1).value("itemCount").toInt(), 1);
    }

    void folderModelStreamsSmallFolderCountsAheadOfLargeFolders()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("000_large");
        QDir(dir.path()).mkpath("small_a");
        QDir(dir.path()).mkpath("small_b");
        for (int i = 0; i < 1200; ++i)
            write(dir.filePath(QString("000_large/f%1").arg(i)), "x");
        write(dir.filePath("small_a/a.txt"), "x");
        write(dir.filePath("small_b/b1.txt"), "x");
        write(dir.filePath("small_b/b2.txt"), "x");

        FolderModel model;
        bool smallArrivedBeforeLarge = false;
        QObject::connect(&model, &QAbstractItemModel::dataChanged, &model,
                         [&](const QModelIndex &, const QModelIndex &, const QList<int> &roles) {
            if (!roles.contains(FolderModel::ItemCountRole))
                return;
            if (model.get(1).value("itemCount").toInt() == 1
                && model.get(2).value("itemCount").toInt() == 2
                && model.get(0).value("itemCount").toInt() < 0)
                smallArrivedBeforeLarge = true;
        });
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));
        QTRY_COMPARE(model.get(0).value("itemCount").toInt(), 1200);
        QCOMPARE(model.get(1).value("itemCount").toInt(), 1);
        QCOMPARE(model.get(2).value("itemCount").toInt(), 2);
        QVERIFY(smallArrivedBeforeLarge);
    }

    void folderModelForgetsAFolderLeftWhileLoading()
    {
        QTemporaryDir dir;
        write(dir.filePath("one.txt"), "x");
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(model.loading());
        // Emptied before the listing lands, the column stays empty.
        model.setPath(QString());
        QVERIFY(!model.loading());
        QVERIFY(!loaded.wait(200));
        QCOMPARE(model.count(), 0);
    }

    void folderModelStopsReadingWhatsBeenOvertaken()
    {
        // With one listing thread, the next folder shows in a fraction of the
        // time a big read takes only if the overtaken read stops.
        QTemporaryDir big, small, other;
        for (int i = 0; i < 20000; ++i)
            write(big.filePath(QString("%1.txt").arg(i)), "x");
        write(small.filePath("a.txt"), "x");
        write(other.filePath("b.txt"), "x");
        QElapsedTimer timer;
        timer.start();
        FolderModel::list(big.path(), false, "name", nullptr);
        const qint64 listing = timer.restart();
        FolderModel::search(big.path(), "none", false, "name");
        const qint64 searching = timer.elapsed();

        QThreadPool *pool = &FolderModel::listingPool();
        pool->waitForDone();
        const int threads = pool->maxThreadCount();
        pool->setMaxThreadCount(1);
        const auto restore = qScopeGuard([&] { pool->setMaxThreadCount(threads); });
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);

        model.setPath(big.path());
        timer.restart();
        model.setPath(small.path());
        QVERIFY(loaded.wait(5000));
        QVERIFY(timer.elapsed() < listing / 2);

        model.setPath(big.path());
        QVERIFY(loaded.wait(5000));
        model.setQuery("none");
        timer.restart();
        model.setPath(other.path());
        QVERIFY(loaded.wait(5000));
        QVERIFY(timer.elapsed() < searching / 2);
    }

    void folderModelTellsCopiedFoldersApart()
    {
        // A copy (cp -a, rsync -a) lists exactly like its original, but its
        // items are its own.
        QTemporaryDir a, b;
        const QDateTime when = QDateTime::fromSecsSinceEpoch(1700000000);
        for (const QTemporaryDir *dir : {&a, &b}) {
            QFile file(dir->filePath("report.txt"));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("same");
            file.flush();
            QVERIFY(file.setFileTime(when, QFileDevice::FileModificationTime));
        }
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(a.path());
        QVERIFY(loaded.wait(3000));
        model.setPath(b.path());
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.get(0).value("path").toString(), b.filePath("report.txt"));
    }

    void fileOpsKnowsTheEditorOmarchyOpens()
    {
        // The editor picked under Setup > Default > Editor, read the way
        // omarchy-launch-editor reads it: Neovim when none was picked, or
        // when the picked one isn't installed.
        QTemporaryDir home, bin;
        const QByteArray oldHome = qgetenv("HOME"), oldPath = qgetenv("PATH");
        const auto restore = qScopeGuard([&] {
            qputenv("HOME", oldHome);
            qputenv("PATH", oldPath);
        });
        qputenv("HOME", QFile::encodeName(home.path()));
        qputenv("PATH", QFile::encodeName(bin.path()));
        for (const char *name : {"code", "subl"}) {
            write(bin.filePath(name), "#!/bin/sh\n");
            QVERIFY(QFile::setPermissions(bin.filePath(name), QFile::ReadOwner | QFile::ExeOwner));
        }
        QCOMPARE(FileOps::omarchyEditor(), QString("nvim"));
        const QString setting = home.filePath(".local/state/omarchy/defaults/editor");
        QVERIFY(QDir().mkpath(QFileInfo(setting).path()));
        write(setting, "code\n");
        QCOMPARE(FileOps::omarchyEditor(), QString("code"));
        write(setting, "sublime_text\n");
        QCOMPARE(FileOps::omarchyEditor(), QString("subl"));
        write(setting, "zeditor\n");
        QCOMPARE(FileOps::omarchyEditor(), QString("nvim"));

        // The handler is named after the app that runs the picked editor,
        // by its executable's name wherever it lives; with none, nothing,
        // and it keeps its own name.
        const QVariantList apps{QVariantMap{{"executable", "/usr/bin/code"}, {"name", "Visual Studio Code"}},
                                QVariantMap{{"executable", "nvim"}, {"name", "Neovim"}}};
        write(setting, "code\n");
        QCOMPARE(FileOps::editorAppName(apps), QString("Visual Studio Code"));
        write(setting, "zeditor\n");
        QCOMPARE(FileOps::editorAppName(apps), QString("Neovim"));
        write(setting, "subl\n");
        QCOMPARE(FileOps::editorAppName({apps.first()}), QString());
    }

    void fileOpsListsTheEditorHandlerOnce()
    {
        // Named after Neovim, the handler and Neovim's own entry would be two
        // of one name: the handler, the default that follows the picked
        // editor, stands for both. Apps that share a name otherwise stay.
        const QVariantMap handler{{"id", "omarchy-launch-editor.desktop"}, {"name", "Neovim"}, {"isDefault", true}};
        const QVariantMap writer{{"id", "libreoffice-writer.desktop"}, {"name", "LibreOffice Writer"}, {"isDefault", false}};
        const QVariantMap neovim{{"id", "nvim.desktop"}, {"name", "Neovim"}, {"isDefault", false}};
        QCOMPARE(FileOps::foldHandlerRepeats({handler, writer, neovim}), QVariantList({handler, writer}));
        QVariantMap other = neovim;
        other["isDefault"] = true;
        const QVariantMap twin{{"id", "nvim-qt.desktop"}, {"name", "Neovim"}, {"isDefault", false}};
        QCOMPARE(FileOps::foldHandlerRepeats({other, writer, twin}), QVariantList({other, writer, twin}));
    }

    void fileOpsMakesFilesExecutable()
    {
        // Run is allowed for whoever may read, and taken away from
        // everyone. Only for one's own files: not folders, whose x means
        // something else, nor links.
        QTemporaryDir dir;
        const QString script = dir.filePath("run.sh"), secret = dir.filePath("secret.sh"),
                      link = dir.filePath("link"), folder = dir.filePath("folder");
        write(script, "#!/bin/sh\n");
        write(secret, "#!/bin/sh\n");
        QCOMPARE(::chmod(QFile::encodeName(script).constData(), 0644), 0);
        QCOMPARE(::chmod(QFile::encodeName(secret).constData(), 0600), 0);
        QVERIFY(QFile::link(script, link));
        QVERIFY(QDir().mkdir(folder));
        const auto mode = [](const QString &path) {
            struct stat st;
            return ::stat(QFile::encodeName(path).constData(), &st) == 0 ? st.st_mode & 07777 : 0u;
        };
        FileOps ops;
        QVERIFY(ops.canSetExecutable({script, secret}));
        QVERIFY(!ops.canSetExecutable({script, folder}));
        QVERIFY(!ops.canSetExecutable({link}));
        QVERIFY(!ops.canSetExecutable({}));
        if (::geteuid() != 0)
            QVERIFY(!ops.canSetExecutable({"/etc/hostname"}));
        QVERIFY(!ops.executable({script, secret}));

        // The details pane reads the item again on hearing which changed.
        QSignalSpy changed(&ops, &FileOps::modesChanged);
        ops.setExecutable({script, secret, folder}, true);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toStringList(), QStringList({script, secret}));
        QCOMPARE(mode(script), 0755u);
        QCOMPARE(mode(secret), 0700u);
        QVERIFY(ops.executable({script, secret}));
        QCOMPARE(::chmod(QFile::encodeName(secret).constData(), 0600), 0);
        QVERIFY(!ops.executable({script, secret}));

        ops.setExecutable({script, secret}, false);
        QCOMPARE(mode(script), 0644u);
        QCOMPARE(mode(secret), 0600u);

        // A file gone since the menu opened says so; the folder beside it
        // is still left alone without a word.
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.setExecutable({dir.filePath("gone.sh"), folder}, true);
        QCOMPARE(failed.count(), 1);
        QVERIFY(failed.at(0).at(0).toString().contains("gone.sh"));

        // Not while other work is under way: a copy still being written
        // would put its source's mode back once it's done.
        ops.trash({dir.filePath("gone.txt")});
        QVERIFY(!ops.busy().isEmpty());
        ops.setExecutable({script}, true);
        QCOMPARE(failed.count(), 2);
        QCOMPARE(failed.last().first().toString(), QString("Try again once the work under way is done."));
        QCOMPARE(mode(script), 0644u);
        QTRY_VERIFY(ops.busy().isEmpty());
    }

    void fileOpsDeleteForeverOutsideTheTrash()
    {
        // Shift+Delete deletes for good anywhere: the folder and what's in
        // it are gone, a link goes without what it points at, and nothing
        // lands in the trash.
        QTemporaryDir dir, data;
        const auto restore = dataHomeAt(data.path());
        QDir(dir.path()).mkpath("album/inner");
        write(dir.filePath("album/inner/a.jpg"), "picture");
        write(dir.filePath("kept.txt"), "kept");
        QVERIFY(QFile::link(dir.filePath("kept.txt"), dir.filePath("link")));
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.deleteForever({dir.filePath("album"), dir.filePath("link")});
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QVERIFY(!QFileInfo::exists(dir.filePath("album")));
        QVERIFY(!QFileInfo(dir.filePath("link")).isSymLink());
        QVERIFY(QFile::exists(dir.filePath("kept.txt")));
        QVERIFY(!QFileInfo::exists(data.filePath("Trash/files/album")));
    }

    void fileOpsKnowsTheTrashFromThePath()
    {
        // The home trash's files and below, and a drive's own .Trash-<uid> or
        // .Trash/<uid> at its top, not a folder by that name lower down.
        QTemporaryDir data;
        const auto restore = dataHomeAt(data.path());
        const QString home = data.filePath("Trash");
        FileOps ops;
        QVERIFY(ops.inTrash(home + "/files"));
        QVERIFY(ops.inTrash(home + "/files/album"));
        QVERIFY(!ops.inTrash(home));
        QVERIFY(!ops.inTrash(home + "/info"));
        QCOMPARE(FileOps::infoFileFor(home + "/files/album"), home + "/info/album.trashinfo");
        QCOMPARE(FileOps::infoFileFor(home + "/files/album/a.jpg"), QString());

        const QString uid = QString::number(getuid());
        QVERIFY(ops.inTrash("/.Trash/" + uid + "/files"));
        QCOMPARE(FileOps::infoFileFor("/.Trash-" + uid + "/files/x"), "/.Trash-" + uid + "/info/x.trashinfo");
        QVERIFY(!ops.inTrash("/.Trash-" + uid + "/files-old/x"));
        QVERIFY(!ops.inTrash(data.filePath(".Trash-" + uid + "/files/x")));
    }

    void fileOpsKnowsTheTrashUnderADataHomeAsWritten()
    {
        // ~/.local/share/ is the same folder, and link/../data is where link
        // leads, not the folder beside link that cleaning the path names.
        QTemporaryDir data;
        const QString trash = data.filePath("real/data/Trash");
        QVERIFY(QDir().mkpath(trash + "/info") && QDir().mkpath(data.filePath("real/child")));
        QVERIFY(QFile::link(data.filePath("real/child"), data.filePath("link")));
        write(trash + "/info/a.txt.trashinfo", "[Trash Info]\nPath=/a.txt\n");
        FileOps ops;
        for (const QString &home : {data.filePath("real/data") + '/', data.filePath("link/../data")}) {
            const auto restore = dataHomeAt(home);
            QVERIFY(ops.inTrash(trash + "/files"));
            QCOMPARE(FileOps::originalPath(trash + "/files/a.txt"), QString("/a.txt"));
        }
    }

    void fileOpsRestoresFromTheRootDrivesTrashToTheTop()
    {
        // A drive's own trash notes paths from the top of the drive; for /
        // that top is /, not the folder Folio was started in. Needs a
        // throwaway / (bwrap --tmpfs /, or a CI container), and never
        // touches a /.Trash that's already there.
        const QString uid = QString::number(getuid());
        const QString dir = "/.Trash/" + uid;
        if (!QFileInfo(QStringLiteral("/")).isWritable() || QFileInfo::exists(QStringLiteral("/.Trash")))
            QSKIP("needs a writable / without a .Trash");
        QVERIFY(QDir().mkpath(dir + "/info"));
        const auto gone = qScopeGuard([] { QDir(QStringLiteral("/.Trash")).removeRecursively(); });
        write(dir + "/info/a.txt.trashinfo", "[Trash Info]\nPath=docs/a.txt\n");
        QCOMPARE(FileOps::originalPath(dir + "/files/a.txt"), QString("/docs/a.txt"));
    }

    void folderPaneKeysAreNotBoundTwice()
    {
        // Two shortcuts on one key, both on, make Qt call neither: the key
        // does nothing. A standard key can carry more than its usual one
        // (Cut is Shift+Delete too on Linux), so they count as theirs.
        QFile qml(QFINDTESTDATA("../src/FolderPane.qml"));
        QVERIFY(qml.open(QIODevice::ReadOnly));
        const QRegularExpression shortcut("^\\s*Shortcut \\{ sequences?: \\[?(.*?)\\]?; enabled: ");
        const QRegularExpression item("\"([^\"]+)\"|StandardKey\\.(\\w+)");
        const QMetaEnum standard = QMetaEnum::fromType<QKeySequence::StandardKey>();
        QHash<QKeySequence, QString> bound;
        int count = 0;
        for (const QString &line : QString::fromUtf8(qml.readAll()).split('\n')) {
            const auto found = shortcut.match(line);
            if (!found.hasMatch())
                continue;
            for (auto it = item.globalMatch(found.captured(1)); it.hasNext();) {
                const auto key = it.next();
                const QList<QKeySequence> sequences = key.captured(1).isEmpty()
                    ? QKeySequence::keyBindings(QKeySequence::StandardKey(standard.keyToValue(key.captured(2).toLatin1())))
                    : QList<QKeySequence>{QKeySequence(key.captured(1))};
                for (const QKeySequence &sequence : sequences) {
                    QVERIFY2(!bound.contains(sequence),
                             qPrintable(sequence.toString() + " is bound by both " + bound.value(sequence) + " and " + line.trimmed()));
                    bound.insert(sequence, line.trimmed());
                    ++count;
                }
            }
        }
        QVERIFY(count > 30);
        QVERIFY(bound.contains(QKeySequence("Shift+Del")));
    }

    void fileOpsNeverOverwrite()
    {
        QTemporaryDir dir;
        write(dir.filePath("notes.tar.gz"), "x");
        QDir(dir.path()).mkdir("Photos");
        QCOMPARE(FileOps::freeName(dir.path(), "fresh.txt"), QString("fresh.txt"));
        QCOMPARE(FileOps::freeName(dir.path(), "notes.tar.gz"), QString("notes (copy).tar.gz"));
        write(dir.filePath("notes (copy).tar.gz"), "x");
        QCOMPARE(FileOps::freeName(dir.path(), "notes.tar.gz"), QString("notes (copy 2).tar.gz"));
        QCOMPARE(FileOps::freeName(dir.path(), "Photos"), QString("Photos (copy)"));
        // The extension starts at the last dot, so dots in the name stay.
        QCOMPARE(FileOps::extensionStart("Report v1.2.pdf", false), 11);
        write(dir.filePath("Report v1.2.pdf"), "x");
        QCOMPARE(FileOps::freeName(dir.path(), "Report v1.2.pdf"), QString("Report v1.2 (copy).pdf"));
        // A name with a placeholder of its own in it keeps it.
        write(dir.filePath("50%2 off.pdf"), "x");
        write(dir.filePath("50%2 off (copy).pdf"), "x");
        QCOMPARE(FileOps::freeName(dir.path(), "50%2 off.pdf"), QString("50%2 off (copy 2).pdf"));
    }

    void fileOpsRenameNeverOverwrites()
    {
        // The rename itself refuses to overwrite. Nothing checks for the new
        // name first, since on drives that ignore case it "exists" when only
        // its case changes; the tests' drive heeds case, though, so the case
        // change at the end is an ordinary rename here.
        QTemporaryDir dir;
        write(dir.filePath("IMG.JPG"), "photo");
        write(dir.filePath("notes.txt"), "notes");
        QDir(dir.path()).mkdir("Album");
        QDir(dir.path()).mkdir("Empty");
        FileOps ops;
        QCOMPARE(ops.rename(dir.filePath("IMG.JPG"), "notes.txt"), QString("notes.txt already exists here."));
        QCOMPARE(ops.rename(dir.filePath("Album"), "Empty"), QString("Empty already exists here."));
        QFile kept(dir.filePath("notes.txt"));
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), QByteArray("notes"));
        QVERIFY(QFileInfo(dir.filePath("Album")).isDir());
        QCOMPARE(ops.rename(dir.filePath("IMG.JPG"), "img.jpg"), QString());
        QVERIFY(QFile::exists(dir.filePath("img.jpg")));
    }

    void fileOpsCopyAndMove()
    {
        QTemporaryDir from, to;
        QDir(from.path()).mkpath("album/inner");
        write(from.filePath("album/inner/a.jpg"), "picture");
        write(from.filePath("todo.txt"), "list");
        write(to.filePath("todo.txt"), "already here");

        QString error;
        QStringList made = FileOps::transfer({from.filePath("album"), from.filePath("todo.txt")}, to.path(), FileOps::Copy, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(made, QStringList({"album", "todo (copy).txt"}));
        QVERIFY(QFile::exists(to.filePath("album/inner/a.jpg")));
        QFile kept(to.filePath("todo.txt"));
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), QByteArray("already here"));
        QVERIFY(QFile::exists(from.filePath("todo.txt"))); // copied, not moved

        made = FileOps::transfer({from.filePath("todo.txt")}, to.path(), FileOps::Move, &error);
        QCOMPARE(made, QStringList({"todo (copy 2).txt"}));
        QVERIFY(!QFile::exists(from.filePath("todo.txt")));

        // A folder can't go inside itself.
        error.clear();
        FileOps::transfer({to.filePath("album")}, to.filePath("album/inner"), FileOps::Move, &error);
        QVERIFY(!error.isEmpty());
        QVERIFY(QFile::exists(to.filePath("album/inner/a.jpg")));
        // Nor through a link to a folder inside it, which would copy it into
        // its own copy until the drive was full.
        QVERIFY(QFile::link(to.filePath("album/inner"), from.filePath("inner")));
        error.clear();
        FileOps::transfer({to.filePath("album")}, from.filePath("inner"), FileOps::Copy, &error);
        QCOMPARE(error, QString("Can't put album inside itself."));
        QVERIFY(!QFile::exists(to.filePath("album/inner/album")));
    }

    void fileOpsMoveAcrossDrivesLeavesWhatArrivesMeanwhile()
    {
        // Across drives, a move copies, then removes the original. What
        // turns up in a folder while the rest of it copies was never copied,
        // so it stays where it is.
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        QTemporaryDir from;
        QDir(from.path()).mkdir("box");
        // Copying a pipe waits until whoever writes to it is done, which
        // holds the move after it has looked in the folder.
        const QByteArray pipe = QFile::encodeName(from.filePath("box/pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        QString error;
        QFuture<QStringList> moved = QtConcurrent::run([&] {
            return FileOps::transfer({from.filePath("box")}, other->path(), FileOps::Move, &error);
        });
        int writer = -1;
        // Even when a check fails, the move is let go of and finishes
        // before what it uses is gone.
        const auto finish = qScopeGuard([&] {
            if (writer >= 0)
                close(writer);
            moved.waitForFinished();
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        write(from.filePath("box/new.txt"), "new");
        close(std::exchange(writer, -1));
        QCOMPARE(moved.result(), QStringList({"box"}));
        QVERIFY(QFile::exists(from.filePath("box/new.txt")));
        QCOMPARE(error, QString("Copied box, but couldn't remove the original."));
        QVERIFY(!QFileInfo::exists(from.filePath("box/pipe")));
        QVERIFY(QFileInfo::exists(other->filePath("box/pipe")));

        // With nothing new, all of it goes.
        QDir(from.path()).mkpath("album/inner");
        write(from.filePath("album/inner/a.jpg"), "picture");
        error.clear();
        QCOMPARE(FileOps::transfer({from.filePath("album")}, other->path(), FileOps::Move, &error), QStringList({"album"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(!QFileInfo::exists(from.filePath("album")));
        QVERIFY(QFile::exists(other->filePath("album/inner/a.jpg")));
    }

    void fileOpsSayWhenAMoveAcrossDrivesStopsPartway()
    {
        // Each original goes as it's copied, so a move that stops partway
        // (a full USB stick) has already taken some of the folder. What
        // arrived is shown and said to be only part, not left looking like
        // a failed copy that's safe to delete.
        if (geteuid() == 0)
            QSKIP("Root can read every file.");
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        QTemporaryDir from;
        QDir(from.path()).mkpath("box/a");
        QDir(from.path()).mkpath("box/z");
        write(from.filePath("box/a/1.txt"), "1");
        write(from.filePath("box/m.txt"), "m");
        write(from.filePath("box/z/2.txt"), "2");
        QVERIFY(QFile::setPermissions(from.filePath("box/m.txt"), QFile::WriteOwner));
        QString error;
        QCOMPARE(FileOps::transfer({from.filePath("box")}, other->path(), FileOps::Move, &error), QStringList({"box"}));
        QCOMPARE(error, QString("Moved only part of box: Couldn't copy m.txt."));
        QVERIFY(QFile::exists(other->filePath("box/a/1.txt")));
        QVERIFY(!QFile::exists(from.filePath("box/a/1.txt")));
        QVERIFY(QFile::exists(from.filePath("box/z/2.txt")));
    }

    void fileOpsCopyLinksAsWritten()
    {
        // A link relative to its folder points into the copy, not back at
        // the original.
        QTemporaryDir from, to;
        QDir(from.path()).mkdir("project");
        write(from.filePath("project/data.txt"), "data");
        QVERIFY(QFile::link("data.txt", from.filePath("project/link")));
        QString error;
        QCOMPARE(FileOps::transfer({from.filePath("project")}, to.path(), FileOps::Copy, &error), QStringList({"project"}));
        QCOMPARE(QFileInfo(to.filePath("project/link")).readSymLink(), QString("data.txt"));
    }

    void fileOpsMoveLinksAcrossDrivesAsLinks()
    {
        // A link moved or restored to another drive arrives as the link it
        // was, not as a copy of what it leads to. One dropped from another
        // drive is copied, wherever it leads.
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        QTemporaryDir here, data, folder;
        write(here.filePath("data.txt"), "data");
        QVERIFY(QFile::link("data.txt", here.filePath("relative")));
        QVERIFY(QFile::link(here.filePath("data.txt"), here.filePath("absolute")));
        QString error;
        QCOMPARE(FileOps::transfer({here.filePath("relative"), here.filePath("absolute")}, other->path(), FileOps::Move, &error),
                 QStringList({"relative", "absolute"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(QFileInfo(other->filePath("relative")).readSymLink(), QString("data.txt"));
        QCOMPARE(QFileInfo(other->filePath("absolute")).readSymLink(), here.filePath("data.txt"));
        QVERIFY(!QFileInfo(here.filePath("relative")).isSymLink());

        const auto restore = dataHomeAt(data.path());
        QDir().mkpath(data.filePath("Trash/files"));
        QDir().mkpath(data.filePath("Trash/info"));
        QVERIFY(QFile::link(here.filePath("data.txt"), data.filePath("Trash/files/trashed")));
        write(data.filePath("Trash/info/trashed.trashinfo"), "[Trash Info]\nPath=" + other->filePath("trashed").toUtf8() + "\n");
        QCOMPARE(FileOps::restoreOne(data.filePath("Trash/files/trashed"), &error), other->filePath("trashed"));
        QCOMPARE(QFileInfo(other->filePath("trashed")).readSymLink(), here.filePath("data.txt"));

        FileOps ops;
        QSignalSpy done(&ops, &FileOps::done);
        ops.dropInto({QUrl::fromLocalFile(other->filePath("absolute"))}, folder.path());
        QVERIFY(done.wait(3000));
        QCOMPARE(QFileInfo(folder.filePath("absolute")).readSymLink(), here.filePath("data.txt"));
        QVERIFY(QFileInfo(other->filePath("absolute")).isSymLink());
    }

    void fileOpsCopyFolderPermissions()
    {
        // A private folder stays private, and a read-only one is filled
        // before it's made read-only.
        QTemporaryDir from, to;
        QDir(from.path()).mkdir("private");
        QDir(from.path()).mkdir("locked");
        write(from.filePath("locked/a.txt"), "a");
        const auto all = QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner;
        QVERIFY(QFile::setPermissions(from.filePath("private"), all));
        QVERIFY(QFile::setPermissions(from.filePath("locked"), QFile::ReadOwner | QFile::ExeOwner));
        const auto unlock = qScopeGuard([&] {
            QFile::setPermissions(from.filePath("locked"), all);
            QFile::setPermissions(to.filePath("locked"), all);
        });
        QString error;
        QCOMPARE(FileOps::transfer({from.filePath("private"), from.filePath("locked")}, to.path(), FileOps::Copy, &error),
                 QStringList({"private", "locked"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(QFile::exists(to.filePath("locked/a.txt")));
        QCOMPARE(QFileInfo(to.filePath("private")).permissions(), QFileInfo(from.filePath("private")).permissions());
        QCOMPARE(QFileInfo(to.filePath("locked")).permissions(), QFileInfo(from.filePath("locked")).permissions());
    }

    void fileOpsCopyOnlyWhatCanBeRead()
    {
        // A folder that can't be read would look empty, so copying it fails
        // rather than making an empty copy.
        if (geteuid() == 0)
            QSKIP("Root can read every folder.");
        QTemporaryDir from, to;
        QDir(from.path()).mkdir("secret");
        write(from.filePath("secret/a.txt"), "a");
        QVERIFY(QFile::setPermissions(from.filePath("secret"), QFile::WriteOwner | QFile::ExeOwner));
        const auto unlock = qScopeGuard([&] {
            QFile::setPermissions(from.filePath("secret"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        });
        QString error;
        QVERIFY(FileOps::transfer({from.filePath("secret")}, to.path(), FileOps::Copy, &error).isEmpty());
        QCOMPARE(error, QString("Couldn't read secret."));
        QVERIFY(!QFile::exists(to.filePath("secret")));

        // A copy that stops at a file that can't be read is left as private
        // as the folder it came from.
        QDir(from.path()).mkpath("private/keys");
        write(from.filePath("private/z.txt"), "z");
        QVERIFY(QFile::setPermissions(from.filePath("private"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(QFile::setPermissions(from.filePath("private/z.txt"), QFile::WriteOwner));
        QVERIFY(FileOps::transfer({from.filePath("private")}, to.path(), FileOps::Copy, &error).isEmpty());
        QCOMPARE(error, QString("Couldn't copy z.txt."));
        QCOMPARE(QFileInfo(to.filePath("private")).permissions(), QFileInfo(from.filePath("private")).permissions());
    }

    void fileOpsClipboardFormats()
    {
        std::unique_ptr<QMimeData> data(FileOps::mimeDataFor({"/tmp/a b.txt", "/tmp/c.txt"}, true));
        QCOMPARE(data->text(), QString("/tmp/a b.txt\n/tmp/c.txt"));
        QVERIFY(data->data("x-special/gnome-copied-files").startsWith("cut\nfile:///tmp/a%20b.txt"));
        bool cut = false;
        QCOMPARE(FileOps::pathsFrom(data.get(), &cut), QStringList({"/tmp/a b.txt", "/tmp/c.txt"}));
        QVERIFY(cut);

        // From another app that only offers a URI list: a copy.
        QMimeData plain;
        plain.setUrls({QUrl::fromLocalFile("/tmp/x.png")});
        QCOMPARE(FileOps::pathsFrom(&plain, &cut), QStringList({"/tmp/x.png"}));
        QVERIFY(!cut);
    }

    void fileOpsForgetTheCutWhenTheClipboardMovesOn()
    {
        // Cut items stay cut, in every pane, until the paste lands or something else takes the clipboard.
        QTemporaryDir from, to;
        write(from.filePath("a.txt"), "a");
        write(from.filePath("b.txt"), "b");
        FileOps ops, other;
        QSignalSpy done(&ops, &FileOps::done);
        ops.cut({from.filePath("a.txt")});
        QTRY_VERIFY(other.isCut(from.filePath("a.txt")));
        QVERIFY(ops.isCut(from.filePath("a.txt")) && !ops.isCut(from.filePath("b.txt")));
        // What's inside a cut folder goes with it, but not a neighbour whose name starts the same.
        QVERIFY(QDir(from.path()).mkpath("box/inner") && QDir(from.path()).mkpath("box2"));
        ops.cut({from.filePath("box")});
        QTRY_VERIFY(ops.isCut(from.filePath("box/inner")));
        QVERIFY(!ops.isCut(from.filePath("box2")) && !ops.isCut(from.path()));
        ops.copy({from.filePath("a.txt")});
        QTRY_COMPARE(ops.cutCount(), 0);
        ops.cut({from.filePath("b.txt")});
        QTRY_VERIFY(ops.isCut(from.filePath("b.txt")));
        ops.cut({from.filePath("a.txt")});
        QTRY_VERIFY(!ops.isCut(from.filePath("b.txt")));

        QGuiApplication::clipboard()->setText("from another app");
        QTRY_COMPARE(other.cutCount(), 0);
        QTRY_COMPARE(ops.cutCount(), 0);
        ops.cut({from.filePath("a.txt"), from.filePath("b.txt")});
        QTRY_COMPARE(ops.cutCount(), 2);
        QTRY_COMPARE(other.cutCount(), 2);
        ops.paste(to.path());
        QVERIFY(done.wait(3000));
        QTRY_COMPARE(ops.cutCount(), 0);
        QCOMPARE(other.cutCount(), 0);
    }

    void cutItemsDrawDimmerInEveryView()
    {
        QTemporaryDir home;
        write(home.filePath("cut.txt"), "x");
        write(home.filePath("kept.txt"), "x");
        Backend backend(home.path());
        backend.navigate(home.path());
        QTRY_COMPARE(backend.folder()->rowCount(), 2);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap()}});
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        QQmlComponent component(&engine);
        component.setData("import QtQuick\n"
                          "Window { width: 1000; height: 600; visible: true\n"
                          "    property string view\n"
                          "    Loader { id: loader; anchors.fill: parent; source: view + '.qml' }\n"
                          "    function dim(name) {\n"
                          "        const find = item => {\n"
                          "            if (item instanceof Text && item.text === name) return item\n"
                          "            for (const child of Array.from(item.children).concat(item.contentItem ? [item.contentItem] : [])) {\n"
                          "                const found = find(child); if (found) return found }\n"
                          "            return null }\n"
                          "        const text = find(loader.item)\n"
                          "        return text ? '' + text.color === '' + theme.secondaryForeground : 'not shown'\n"
                          "    }\n"
                          "}\n",
                          QUrl::fromLocalFile(sourceFolder() + "/CutViewsTest.qml"));
        // The columns make a model for each folder on the way, as main() lets them.
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        const auto dim = [](QObject *window, const QString &name) {
            QVariant result;
            QMetaObject::invokeMethod(window, "dim", Q_RETURN_ARG(QVariant, result), Q_ARG(QVariant, name));
            return result.toString();
        };
        // Drawn dimmer at once in each view, and bright again once a copy takes the clipboard.
        fileOps.cut({home.filePath("cut.txt")});
        std::vector<std::unique_ptr<QObject>> windows;
        for (const char *view : {"FolderGrid", "FolderList", "FolderColumns"}) {
            windows.emplace_back(component.createWithInitialProperties({{"view", view}}));
            QVERIFY2(windows.back(), qPrintable(component.errorString()));
            QTRY_COMPARE(dim(windows.back().get(), "cut.txt"), QString("true"));
            QTRY_COMPARE(dim(windows.back().get(), "kept.txt"), QString("false"));
        }
        fileOps.copy({home.filePath("cut.txt")});
        for (const auto &window : windows)
            QTRY_COMPARE(dim(window.get(), "cut.txt"), QString("false"));
    }

    void fileOpsCompressAcrossFolders()
    {
        // Search results and Recents can hold items from different folders:
        // the archive goes in the folder holding them all, with their paths.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Compressing needs bsdtar.");
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("a/inner");
        QDir(dir.path()).mkpath("b");
        write(dir.filePath("a/inner/x.txt"), "x");
        write(dir.filePath("b/y.txt"), "y");
        FileOps ops;
        QSignalSpy done(&ops, &FileOps::done);
        const auto compress = [&](const QStringList &names) {
            QStringList paths;
            for (const QString &name : names)
                paths << dir.filePath(name);
            ops.compress(paths);
            if (!done.wait(5000))
                return QStringList();
            const QList<QVariant> made = done.takeFirst();
            QProcess list;
            list.start("bsdtar", {"-tf", QDir(made[0].toString()).filePath(made[1].toString())});
            list.waitForFinished();
            return QStringList({made[0].toString(), made[1].toString()})
                 + QString::fromUtf8(list.readAllStandardOutput()).split('\n', Qt::SkipEmptyParts);
        };
        QCOMPARE(compress({"a/inner/x.txt", "b/y.txt"}), QStringList({dir.path(), "Archive.zip", "a/inner/x.txt", "b/y.txt"}));
        // A folder beside a file inside it (as search results list them):
        // the archive holds the folder, and the file once, within it.
        QCOMPARE(compress({"a/inner/x.txt", "a/inner"}), QStringList({dir.filePath("a"), "inner.zip", "inner/", "inner/x.txt"}));
    }

    void fileOpsCompressNeverOverwritesAnArchive()
    {
        // Two windows compressing into one folder at once each get an
        // archive of their own, and one that fails takes only its own with
        // it, leaving nothing half-written behind.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Compressing needs bsdtar.");
        QTemporaryDir dir;
        for (const char *name : {"a.txt", "b.txt", "c.txt"})
            write(dir.filePath(name), name);
        FileOps one, two, three;
        QSignalSpy doneOne(&one, &FileOps::done), doneTwo(&two, &FileOps::done), failed(&three, &FileOps::failed);
        one.compress({dir.filePath("a.txt"), dir.filePath("b.txt")});
        two.compress({dir.filePath("b.txt"), dir.filePath("c.txt")});
        three.compress({dir.filePath("a.txt"), dir.filePath("gone.txt")});
        QTRY_VERIFY(doneOne.count() == 1 && doneTwo.count() == 1 && failed.count() == 1);
        const auto members = [&](const QSignalSpy &done) {
            QProcess list;
            list.start("bsdtar", {"-tf", dir.filePath(done.first().at(1).toString())});
            list.waitForFinished();
            return QString::fromUtf8(list.readAllStandardOutput()).split('\n', Qt::SkipEmptyParts);
        };
        QCOMPARE(members(doneOne), QStringList({"a.txt", "b.txt"}));
        QCOMPARE(members(doneTwo), QStringList({"b.txt", "c.txt"}));
        QStringList names{doneOne.first().at(1).toString(), doneTwo.first().at(1).toString()};
        names.sort();
        QCOMPARE(names, QStringList({"Archive (copy).zip", "Archive.zip"}));
        QCOMPARE(QDir(dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDir::Name),
                 QStringList({"Archive (copy).zip", "Archive.zip", "a.txt", "b.txt", "c.txt"}));
    }

    void fileOpsTakeAFolderOnceWithWhatsInIt()
    {
        // Search results can list a folder and what's in it. The folder
        // takes those along, so they aren't copied twice, found gone once
        // it has moved, deleted twice, or restored without a note of their
        // own.
        QTemporaryDir from, copies, moves, trash;
        QDir(from.path()).mkpath("album/inner");
        write(from.filePath("album/inner/a.jpg"), "picture");
        const QStringList both{from.filePath("album"), from.filePath("album/inner/a.jpg")};
        QString error;
        QCOMPARE(FileOps::transfer(both, copies.path(), FileOps::Copy, &error), QStringList({"album"}));
        QVERIFY(!QFile::exists(copies.filePath("a.jpg")));
        QCOMPARE(FileOps::transfer(both, moves.path(), FileOps::Move, &error), QStringList({"album"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(QFile::exists(moves.filePath("album/inner/a.jpg")));

        QDir(trash.path()).mkpath("files/album");
        write(trash.filePath("files/album/a.jpg"), "picture");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.deleteForever({trash.filePath("files/album"), trash.filePath("files/album/a.jpg")});
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QVERIFY(!QFileInfo::exists(trash.filePath("files/album")));

        const auto restore = dataHomeAt(trash.path());
        QDir(trash.path()).mkpath("Trash/files/album");
        QDir(trash.path()).mkpath("Trash/info");
        write(trash.filePath("Trash/files/album/a.jpg"), "picture");
        write(trash.filePath("Trash/info/album.trashinfo"), "[Trash Info]\nPath=" + copies.filePath("restored").toUtf8() + "\n");
        ops.restore({trash.filePath("Trash/files/album"), trash.filePath("Trash/files/album/a.jpg")});
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QVERIFY(QFile::exists(copies.filePath("restored/a.jpg")));
    }

    void fileOpsKeepWhatsChosenBeyondALink()
    {
        // A link is copied as a link, not gone into, so something chosen
        // through it (Recents lists both) is still copied in its own right.
        QTemporaryDir from, to;
        QDir(from.path()).mkpath("real/inner");
        write(from.filePath("real/inner/a.txt"), "a");
        QVERIFY(QFile::link("real", from.filePath("link")));
        QDir(from.path()).mkdir("box");
        QVERIFY(QFile::link("../real", from.filePath("box/through")));
        QString error;
        const QStringList chosen{from.filePath("link"), from.filePath("link/inner/a.txt"),
                                 from.filePath("box"), from.filePath("box/through/inner/a.txt")};
        QCOMPARE(FileOps::transfer(chosen, to.path(), FileOps::Copy, &error),
                 QStringList({"a.txt", "a (copy).txt", "link", "box"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(QFileInfo(to.filePath("link")).isSymLink());
        QVERIFY(QFileInfo(to.filePath("box/through")).isSymLink());

        // Moved, what's beyond the link goes before the link does, while
        // it can still be reached through it.
        QTemporaryDir moves;
        QCOMPARE(FileOps::transfer({from.filePath("link"), from.filePath("link/inner/a.txt")}, moves.path(), FileOps::Move, &error),
                 QStringList({"a.txt", "link"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(QFile::exists(moves.filePath("a.txt")));
        QVERIFY(QFileInfo(moves.filePath("link")).isSymLink());
    }

    void fileOpsRestoreAcrossDrivesLeavesWhatArrivesMeanwhile()
    {
        // Restoring across drives moves the way a move across drives does:
        // what turns up in the trashed folder meanwhile stays in the trash,
        // with the note that can bring it back.
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        QTemporaryDir home;
        const auto restore = dataHomeAt(home.path());
        const QString trash = home.filePath("Trash");
        QDir().mkpath(trash + "/files/box");
        QDir().mkpath(trash + "/info");
        write(trash + "/info/box.trashinfo", "[Trash Info]\nPath=" + other->filePath("box").toUtf8() + "\n");
        const QByteArray pipe = QFile::encodeName(trash + "/files/box/pipe");
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        QString error;
        QFuture<QString> restored = QtConcurrent::run([&] { return FileOps::restoreOne(trash + "/files/box", &error); });
        int writer = -1;
        const auto finish = qScopeGuard([&] {
            if (writer >= 0)
                close(writer);
            restored.waitForFinished();
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        write(trash + "/files/box/new.txt", "new");
        close(std::exchange(writer, -1));
        QCOMPARE(restored.result(), QString());
        QCOMPARE(error, QString("Restored box, but couldn't remove it from the trash."));
        QVERIFY(QFile::exists(trash + "/files/box/new.txt"));
        QVERIFY(QFile::exists(trash + "/info/box.trashinfo"));
        QVERIFY(QFileInfo::exists(other->filePath("box/pipe")));

        // With nothing new, all of it goes, and its note with it.
        QDir().mkpath(trash + "/files/album/inner");
        write(trash + "/files/album/inner/a.jpg", "picture");
        write(trash + "/info/album.trashinfo", "[Trash Info]\nPath=" + other->filePath("album").toUtf8() + "\n");
        error.clear();
        QCOMPARE(FileOps::restoreOne(trash + "/files/album", &error), other->filePath("album"));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(!QFileInfo::exists(trash + "/files/album"));
        QVERIFY(!QFile::exists(trash + "/info/album.trashinfo"));
        QVERIFY(QFile::exists(other->filePath("album/inner/a.jpg")));

        // One that can't be copied at all keeps its note.
        if (geteuid() != 0) {
            write(trash + "/files/locked.txt", "x");
            write(trash + "/info/locked.txt.trashinfo", "[Trash Info]\nPath=" + other->filePath("locked.txt").toUtf8() + "\n");
            QVERIFY(QFile::setPermissions(trash + "/files/locked.txt", QFile::WriteOwner));
            error.clear();
            QCOMPARE(FileOps::restoreOne(trash + "/files/locked.txt", &error), QString());
            QCOMPARE(error, QString("Couldn't copy locked.txt."));
            QVERIFY(QFile::exists(trash + "/info/locked.txt.trashinfo"));

            // One that stops partway says where what arrived went, and keeps
            // its note for the rest.
            QDir().mkpath(trash + "/files/part/a");
            write(trash + "/files/part/a/1.txt", "1");
            write(trash + "/files/part/m.txt", "m");
            QVERIFY(QFile::setPermissions(trash + "/files/part/m.txt", QFile::WriteOwner));
            write(trash + "/info/part.trashinfo", "[Trash Info]\nPath=" + other->filePath("part").toUtf8() + "\n");
            error.clear();
            QCOMPARE(FileOps::restoreOne(trash + "/files/part", &error), QString());
            QCOMPARE(error, QString("Restored only part of part, to %1: Couldn't copy m.txt.").arg(other->filePath("part")));
            QVERIFY(QFile::exists(other->filePath("part/a/1.txt")));
            QVERIFY(QFile::exists(trash + "/info/part.trashinfo"));
        }
    }

    void fileOpsWeedOutWhatsInsideQuickly()
    {
        // Select All in a big folder hands over every item. Comparing each
        // with every other to find what's inside another took most of a
        // minute for 20,000 photos before the first was touched.
        QTemporaryDir dir;
        QStringList paths{dir.filePath("gone")};
        for (int i = 0; i < 20000; ++i)
            paths << dir.filePath(QString("photos/%1.jpg").arg(i));
        QElapsedTimer timer;
        timer.start();
        // The first is missing, so it stops there, once they're weeded out.
        QString error;
        FileOps::transfer(paths, dir.path(), FileOps::Copy, &error);
        QCOMPARE(error, QString("gone is no longer there."));
        QVERIFY2(timer.elapsed() < 1000, qPrintable(QString("Took %1 ms.").arg(timer.elapsed())));
    }

    void fileOpsLetGoOfOnlyThePastedCut()
    {
        // Cut files are gone once pasted, so the clipboard lets go of them,
        // but not of something copied while they moved.
        QTemporaryDir from, to;
        write(from.filePath("a.txt"), "a");
        write(from.filePath("b.txt"), "b");
        FileOps ops;
        QSignalSpy done(&ops, &FileOps::done);
        ops.cut({from.filePath("a.txt")});
        ops.paste(to.path());
        ops.copy({from.filePath("b.txt")});
        QVERIFY(done.wait(3000));
        bool cut = true;
        QCOMPARE(FileOps::pathsFrom(QGuiApplication::clipboard()->mimeData(), &cut), QStringList({from.filePath("b.txt")}));
        QVERIFY(!cut);

        ops.cut({from.filePath("b.txt")});
        ops.paste(to.path());
        QVERIFY(done.wait(3000));
        QVERIFY(!ops.canPaste());
    }

    void fileOpsDropMovesOnlyWhatsOnTheSameDrive()
    {
        // Each dropped file is moved from the folder's drive and copied from
        // any other, whichever comes first.
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        QTemporaryDir here, folder;
        write(here.filePath("a.txt"), "a");
        write(other->filePath("b.txt"), "b");
        FileOps ops;
        QSignalSpy done(&ops, &FileOps::done);
        ops.dropInto({QUrl::fromLocalFile(here.filePath("a.txt")), QUrl::fromLocalFile(other->filePath("b.txt"))},
                     folder.path());
        QVERIFY(done.wait(3000));
        QVERIFY(QFile::exists(folder.filePath("a.txt")));
        QVERIFY(QFile::exists(folder.filePath("b.txt")));
        QVERIFY(!QFile::exists(here.filePath("a.txt")));
        QVERIFY(QFile::exists(other->filePath("b.txt")));
    }

    void fileOpsDropNothingWhereItAlreadyIs()
    {
        // Dropping a folder onto itself, or into the folder it's in, even by
        // a path through a link to that folder, moves nothing and makes no
        // "(copy)".
        QTemporaryDir home;
        QDir(home.path()).mkpath("project/install");
        QVERIFY(QFile::link(home.filePath("project"), home.filePath("shortcut")));
        const QList<QUrl> install{QUrl::fromLocalFile(home.filePath("project/install"))};
        FileOps ops;
        QSignalSpy done(&ops, &FileOps::done);
        for (const QString folder : {"project/install", "project", "shortcut"}) {
            QVERIFY2(!ops.canDrop(install, home.filePath(folder)), qPrintable(folder));
            ops.dropInto(install, home.filePath(folder));
        }
        QString error;
        QVERIFY(FileOps::transfer({home.filePath("project/install")}, home.filePath("shortcut"), FileOps::Move, &error).isEmpty());
        QVERIFY(error.isEmpty());
        // Negative invariant: no async transfer runs or emits done for a refused drop.
        QTest::qWait(200);
        QCOMPARE(done.count(), 0);
        QCOMPARE(QDir(home.filePath("project")).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList({"install"}));
    }

    void folderDropRefusesWhatAFolderOverItRefuses()
    {
        // The view's backdrop takes drops on empty space into its folder, ~,
        // while a folder item over it takes drops on itself. A folder item
        // that refuses one (here ~/project, which install is already in)
        // mustn't let it fall through to ~, which moved install up there.
        QTemporaryDir home;
        QDir(home.path()).mkpath("project/install");
        FileOps ops;
        const std::unique_ptr<QQmlPropertyMap> theme(QQmlPropertyMap::create());
        theme->insert("accent", QColor(Qt::blue));
        theme->insert("radius", 0);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("fileOps", &ops);
        engine.rootContext()->setContextProperty("theme", theme.get());
        engine.rootContext()->setContextProperty("home", home.path());
        QQmlComponent component(&engine);
        component.setData("import QtQuick\n"
                          "Window {\n"
                          "    width: 200; height: 200; visible: true\n"
                          "    FolderDrop { anchors.fill: parent; z: -1; folder: home; items: list }\n"
                          "    ListView {\n"
                          "        id: list; anchors.fill: parent; model: 1\n"
                          "        delegate: DropArea {\n"
                          "            readonly property bool isDir: true\n"
                          "            width: 200; height: 40\n"
                          "            onEntered: (drag) => { drag.accepted = fileOps.canDrop(drag.urls, home + '/project') }\n"
                          "        }\n"
                          "    }\n"
                          "}\n",
                          QUrl::fromLocalFile(QFINDTESTDATA("../src/FolderDrop.qml") + ".test.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));

        QMimeData data;
        data.setUrls({QUrl::fromLocalFile(home.filePath("project/install"))});
        const auto dropAt = [&](QPointF at) {
            QDragEnterEvent enter(at, Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
            QGuiApplication::sendEvent(window, &enter);
            QDropEvent drop(at, Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
            QGuiApplication::sendEvent(window, &drop);
            return drop.isAccepted();
        };
        QSignalSpy done(&ops, &FileOps::done);
        QVERIFY(!dropAt({100, 20}));
        // Negative invariant: refused drop must not fall through to ~ or emit done.
        QTest::qWait(200);
        QCOMPARE(done.count(), 0);
        QVERIFY(QFileInfo(home.filePath("project/install")).isDir());

        // On empty space, it lands in ~.
        QVERIFY(dropAt({100, 150}));
        QVERIFY(done.wait(3000));
        QVERIFY(QFileInfo(home.filePath("install")).isDir());
    }

    void fileOpsDragUriLists()
    {
        // Names holding what means something in a URI ("#", "?", "%") are
        // dragged as the same paths they came from.
        FileOps ops;
        const QStringList paths{"/tmp/Track #1.mp3", "/tmp/what?.txt", "/tmp/100% done/caf\u00e9.txt"};
        QMimeData data;
        data.setData("text/uri-list", ops.uriList(paths).toUtf8());
        QCOMPARE(ops.localPaths(data.urls()), paths);
        // Only local files are dropped as paths.
        QCOMPARE(ops.localPaths({QUrl("https://example.com/a"), QUrl::fromLocalFile("/tmp/x")}), QStringList({"/tmp/x"}));
    }

    void fileOpsGuardDropsRenamesAndNames()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("album/inner");
        write(dir.filePath("a.txt"), "a");
        write(dir.filePath("b.txt"), "b");
        write(dir.filePath("c.txt"), "c");
        const auto urls = [&](const QString &name) { return QList<QUrl>{QUrl::fromLocalFile(dir.filePath(name))}; };
        FileOps ops;

        // A drop has to take something somewhere new: not where it already
        // is, not onto or into itself, and not onto a file.
        QVERIFY(ops.canDrop(urls("a.txt"), dir.filePath("album")));
        QVERIFY(!ops.canDrop(urls("a.txt"), dir.path()));
        QVERIFY(!ops.canDrop(urls("album"), dir.filePath("album")));
        QVERIFY(!ops.canDrop(urls("album"), dir.filePath("album/inner")));
        QVERIFY(!ops.canDrop(urls("album"), dir.filePath("a.txt")));
        QVERIFY(QFile::link(dir.filePath("album/inner"), dir.filePath("shortcut")));
        QVERIFY(!ops.canDrop(urls("album"), dir.filePath("shortcut")));
        // A link is moved as a link, so it can go into the folder it leads to.
        QVERIFY(ops.canDrop(urls("shortcut"), dir.filePath("album/inner")));
        // Moving something into the folder it's in leaves it alone rather
        // than making a "(copy)" of it.
        QString error;
        QVERIFY(FileOps::transfer({dir.filePath("a.txt")}, dir.path(), FileOps::Move, &error).isEmpty());
        QVERIFY(error.isEmpty());
        QVERIFY(QFile::exists(dir.filePath("a.txt")));

        // A slash would move the file elsewhere, so it's refused; the same
        // name changes nothing, and spaces around a name are dropped.
        QVERIFY(!ops.rename(dir.filePath("a.txt"), "x/y").isEmpty());
        QCOMPARE(ops.rename(dir.filePath("a.txt"), "a.txt"), QString());
        QCOMPARE(ops.rename(dir.filePath("c.txt"), " d.txt "), QString());
        QVERIFY(QFile::exists(dir.filePath("d.txt")));

        QCOMPARE(FileOps::archiveName({dir.filePath("d.txt")}, dir.path()), QString("d.txt.zip"));
        QCOMPARE(FileOps::archiveName({dir.filePath("a.txt"), dir.filePath("b.txt")}, dir.path()), QString("Archive.zip"));

        QSignalSpy done(&ops, &FileOps::done);
        QSignalSpy created(&ops, &FileOps::folderCreated);
        ops.newFolder(dir.path());
        ops.newFolder(dir.path());
        QCOMPARE(done.count(), 2);
        // Each new folder is also announced, for naming straight away.
        QCOMPARE(created.count(), 2);
        QCOMPARE(created.first().at(1).toString(), QString("Untitled Folder"));
        QCOMPARE(done.takeFirst().at(1).toString(), QString("Untitled Folder"));
        QCOMPARE(done.takeFirst().at(1).toString(), QString("Untitled Folder 2"));
    }

    void recentsReadGtkRecentFiles()
    {
        QTemporaryDir dir;
        write(dir.filePath("old.txt"), "x");
        write(dir.filePath("new.pdf"), "x");
        write(dir.filePath(".secret"), "x");
        const QByteArray url = QUrl::fromLocalFile(dir.path()).toEncoded();
        write(dir.filePath("recently-used.xbel"),
              "<?xml version=\"1.0\"?>\n<xbel version=\"1.0\">\n"
              "<bookmark href=\"" + url + "/old.txt\" modified=\"2026-01-01T10:00:00Z\" visited=\"2026-01-02T10:00:00Z\"/>\n"
              "<bookmark href=\"" + url + "/gone.txt\" modified=\"2026-05-01T10:00:00Z\"/>\n"
              "<bookmark href=\"" + url + "/.secret\" modified=\"2026-05-01T10:00:00Z\"/>\n"
              "<bookmark href=\"https://example.com/\" modified=\"2026-05-01T10:00:00Z\"/>\n"
              "<bookmark href=\"" + url + "/new.pdf\" modified=\"2026-03-01T10:00:00Z\" visited=\"2026-03-01T10:00:00Z\"/>\n"
              "</xbel>\n");
        const auto entries = FolderModel::listRecent(dir.filePath("recently-used.xbel"), false);
        // Missing, hidden and web entries are left out; newest use first.
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries.at(0).name, QString("new.pdf"));
        QCOMPARE(entries.at(1).name, QString("old.txt"));
        QCOMPARE(entries.at(0).kind, QString("pdf"));
        // Left before it's done, it stops checking what's on the list.
        int checks = 0;
        QVERIFY(FolderModel::listRecent(dir.filePath("recently-used.xbel"), false, 200, [&] { return ++checks > 3; }).size() == 1);
    }

    void trashListsEveryDrivesTrash()
    {
        // Another drive's trash is listed and searched with the home one's,
        // sorted together; a drive without one is passed over.
        QTemporaryDir home, other;
        QDir().mkpath(home.filePath("files"));
        QDir().mkpath(other.filePath("files"));
        write(home.filePath("files/b.txt"), "x");
        write(other.filePath("files/a.txt"), "x");
        const QStringList dirs{home.path(), other.path(), other.filePath("none")};
        const auto entries = FolderModel::listTrash(dirs, {}, false, "name");
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries.at(0).path, other.filePath("files/a.txt"));
        QCOMPARE(entries.at(1).path, home.filePath("files/b.txt"));
        const auto found = FolderModel::listTrash(dirs, "a", false, "name");
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.at(0).path, other.filePath("files/a.txt"));
        // A search's limit is for every trash together, and a listing left
        // once the first trash is read reads no other.
        QCOMPARE(FolderModel::listTrash(dirs, "txt", false, "name", {}, 1).size(), 1);
        int checks = 0;
        QVERIFY(FolderModel::listTrash(dirs, {}, false, "name", [&] { return ++checks > 2; }).isEmpty());
    }

    void folderSortsFiveWays()
    {
        QVector<FolderModel::Entry> e(4);
        e[0].name = "b.txt"; e[0].kind = "text"; e[0].extension = "TXT"; e[0].size = 10; e[0].modified = QDateTime::fromSecsSinceEpoch(300);
        e[1].name = "a.png"; e[1].kind = "image"; e[1].extension = "PNG"; e[1].size = 500; e[1].modified = QDateTime::fromSecsSinceEpoch(100);
        e[2].name = "c.txt"; e[2].kind = "text"; e[2].extension = "TXT"; e[2].size = 99; e[2].modified = QDateTime::fromSecsSinceEpoch(200);
        e[3].name = "Zeta"; e[3].isDir = true; e[3].modified = QDateTime::fromSecsSinceEpoch(50);
        auto order = [&](const QString &sort) {
            auto copy = e;
            FolderModel::sortEntries(copy, sort);
            QStringList names;
            for (const auto &x : copy) names << x.name;
            return names.join(' ');
        };
        QCOMPARE(order("name"), QString("Zeta a.png b.txt c.txt"));
        QCOMPARE(order("kind"), QString("Zeta a.png b.txt c.txt"));
        QCOMPARE(order("modified"), QString("Zeta b.txt c.txt a.png"));
        QCOMPARE(order("oldest"), QString("Zeta a.png c.txt b.txt"));
        QCOMPARE(order("size"), QString("Zeta a.png c.txt b.txt"));
    }

    void folderSortsAsTheCollatorCompares()
    {
        // Names that differ in case, accents, numbers and nothing at all,
        // shuffled: sorting by keys gives the order (ties included) a
        // stable sort comparing every pair gives.
        QVector<FolderModel::Entry> entries;
        const QStringList names{"file2.txt", "File10.txt", "file1.TXT", "éclair.png", "eclair.png", "Zebra",
                                "zebra", "a b.md", "a-b.md", "readme", "README", "10.jpg", "9.jpg"};
        for (int i = 0; i < 400; ++i) {
            FolderModel::Entry e;
            e.name = names[i % names.size()];
            e.path = QString::number(i);
            e.isDir = i % 7 == 0;
            e.size = i % 3;
            e.modified = QDateTime::fromSecsSinceEpoch(i % 5);
            e.extension = QFileInfo(e.name).suffix().toUpper();
            e.kind = i % 2 ? "text" : "image";
            entries.push_back(e);
        }
        std::mt19937 shuffle(7);
        std::shuffle(entries.begin(), entries.end(), shuffle);
        for (const QLocale &locale : {QLocale("en_US"), QLocale("sv_SE"), QLocale::c()}) {
            for (const QString &sort : FolderModel::sortModes()) {
                auto keyed = entries, compared = entries;
                FolderModel::sortEntries(keyed, sort, locale);
                std::stable_sort(compared.begin(), compared.end(), FolderModel::before(sort, locale));
                QStringList a, b;
                for (int i = 0; i < keyed.size(); ++i) {
                    a << keyed[i].path;
                    b << compared[i].path;
                }
                QCOMPARE(a, b);
            }
        }
    }

    void folderKeepsASelection()
    {
        QTemporaryDir dir;
        for (const char *name : {"a.txt", "b.txt", "c.txt", "d.txt"})
            write(dir.filePath(name), "x");
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));

        model.selectOnly(1);
        QCOMPARE(model.selectedCount(), 1);
        model.selectRange(1, 3, false);
        QCOMPARE(model.selectedPaths(), QStringList({dir.filePath("b.txt"), dir.filePath("c.txt"), dir.filePath("d.txt")}));
        model.toggleSelected(2);
        QCOMPARE(model.selectedCount(), 2);
        QVERIFY(!model.isSelected(2));
        model.selectRange(0, 0, true);
        QCOMPARE(model.selectedCount(), 3);

        // A file that goes away leaves the selection; the rest stay.
        QFile::remove(dir.filePath("b.txt"));
        model.reload();
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.selectedPaths(), QStringList({dir.filePath("a.txt"), dir.filePath("d.txt")}));

        model.selectAll();
        QCOMPARE(model.selectedCount(), 3);
        model.clearSelection();
        QCOMPARE(model.selectedCount(), 0);
    }

    void recentsSelectOneOfTwoSameNamedFiles()
    {
        // Recents can hold two files of the same name from different
        // folders; selecting one leaves the other alone.
        QTemporaryDir data;
        QDir(data.path()).mkpath("a");
        QDir(data.path()).mkpath("b");
        write(data.filePath("a/README.md"), "x");
        write(data.filePath("b/README.md"), "x");
        const QByteArray url = QUrl::fromLocalFile(data.path()).toEncoded();
        write(data.filePath("recently-used.xbel"),
              "<?xml version=\"1.0\"?>\n<xbel version=\"1.0\">\n"
              "<bookmark href=\"" + url + "/a/README.md\" modified=\"2026-01-01T10:00:00Z\"/>\n"
              "<bookmark href=\"" + url + "/b/README.md\" modified=\"2026-02-01T10:00:00Z\"/>\n"
              "</xbel>\n");
        const auto restore = dataHomeAt(data.path());

        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(FolderModel::recentPath());
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 2);
        model.selectOnly(0);
        QCOMPARE(model.selectedCount(), 1);
        QVERIFY(!model.isSelected(1));
        QCOMPARE(model.selectedPaths(), QStringList({data.filePath("b/README.md")}));
        // The cursor comes back by path, which tells them apart too.
        QCOMPARE(model.indexOfPath(data.filePath("a/README.md")), 1);
        QCOMPARE(model.indexOfPath(data.filePath("b/README.md")), 0);
    }

    void trashRestoresAndEmpties()
    {
        QTemporaryDir home;
        const auto restore = dataHomeAt(home.path());
        const QString trash = home.filePath("Trash");
        QDir().mkpath(trash + "/files");
        QDir().mkpath(trash + "/info");
        QDir().mkpath(home.filePath("Docs"));
        auto trashed = [&](const QString &name, const QString &from) {
            write(trash + "/files/" + name, "x");
            write(trash + "/info/" + name + ".trashinfo",
                  "[Trash Info]\nPath=" + QUrl::toPercentEncoding(from, "/") + "\nDeletionDate=2026-11-10T12:00:00\n");
        };
        trashed("notes 1.txt", home.filePath("Docs/notes 1.txt"));
        trashed("gone.txt", home.filePath("Gone/Deep/gone.txt"));
        trashed("clash.txt", home.filePath("Docs/clash.txt"));
        write(home.filePath("Docs/clash.txt"), "newer");

        QCOMPARE(FileOps::originalPath(trash + "/files/notes 1.txt"), home.filePath("Docs/notes 1.txt"));
        QCOMPARE(FileOps::deletedAt(trash + "/files/notes 1.txt"), QDateTime(QDate(2026, 11, 10), QTime(12, 0)));

        QString error;
        QCOMPARE(FileOps::restoreOne(trash + "/files/notes 1.txt", &error), home.filePath("Docs/notes 1.txt"));
        QVERIFY(!QFile::exists(trash + "/info/notes 1.txt.trashinfo"));
        // A folder that's gone is made again; a name that's taken isn't overwritten.
        QCOMPARE(FileOps::restoreOne(trash + "/files/gone.txt", &error), home.filePath("Gone/Deep/gone.txt"));
        QCOMPARE(FileOps::restoreOne(trash + "/files/clash.txt", &error), home.filePath("Docs/clash (copy).txt"));
        QFile kept(home.filePath("Docs/clash.txt"));
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), QByteArray("newer"));

        trashed("a.txt", home.filePath("a.txt"));
        QDir().mkpath(trash + "/files/folder/inner");
        write(trash + "/info/folder.trashinfo", "[Trash Info]\nPath=" + home.filePath("folder").toUtf8() + "\n");
        // Something being trashed gets its note first, then its file, so a
        // note without a file may be for something arriving.
        write(trash + "/info/arriving.txt.trashinfo", "[Trash Info]\nPath=" + home.filePath("arriving.txt").toUtf8() + "\n");
        QCOMPARE(FileOps::emptyTrashDir(trash), 2);
        QVERIFY(QDir(trash + "/files").isEmpty());
        QCOMPARE(QDir(trash + "/info").entryList(QDir::Files), QStringList({"arriving.txt.trashinfo"}));
    }

    void trashKeepsTheNoteOfWhatStays()
    {
        // A note goes only once its item is gone, so what couldn't be
        // deleted, or removed from the trash once restored to another drive,
        // can still be restored.
        QTemporaryDir data;
        const auto restore = dataHomeAt(data.path());
        const QString trash = data.filePath("Trash");
        QDir().mkpath(trash + "/files/box");
        QDir().mkpath(trash + "/info");
        write(trash + "/files/box/x.txt", "x");
        const auto other = elsewhere();
        const QString original = other ? other->filePath("box") : data.filePath("box");
        write(trash + "/info/box.trashinfo", "[Trash Info]\nPath=" + QUrl::toPercentEncoding(original, "/") + "\n");
        // Nothing can be taken out of a folder that can't be written to.
        const auto locked = QFile::ReadOwner | QFile::ExeOwner;
        QVERIFY(QFile::setPermissions(trash + "/files/box", locked));
        const auto unlock = qScopeGuard([&] {
            for (const QString &box : {trash + "/files/box", original})
                QFile::setPermissions(box, locked | QFile::WriteOwner);
        });
        QVERIFY(!FileOps::deleteTrashed(trash + "/files/box"));
        QVERIFY(QFile::exists(trash + "/info/box.trashinfo"));

        if (!other)
            QSKIP("Needs a second drive.");
        QString error;
        QCOMPARE(FileOps::restoreOne(trash + "/files/box", &error), QString());
        QCOMPARE(error, QString("Restored box, but couldn't remove it from the trash."));
        QVERIFY(QFile::exists(original + "/x.txt"));
        QVERIFY(QFile::exists(trash + "/info/box.trashinfo"));
    }

    void trashFindsNotesOnlyForWhatWasTrashed()
    {
        // Only what's directly in Trash/files has a note in Trash/info.
        // Something inside a trashed folder came along with it and has none;
        // the same name in Trash/files/info is a file in a trashed folder
        // called "info".
        QTemporaryDir data;
        const auto restore = dataHomeAt(data.path());
        const QString trash = data.filePath("Trash");
        QDir().mkpath(trash + "/files/photos");
        QDir().mkpath(trash + "/files/info");
        write(trash + "/files/photos/a", "a");
        write(trash + "/files/info/a.trashinfo", "[Trash Info]\nPath=" + data.filePath("elsewhere/a").toUtf8() + "\n");

        QCOMPARE(FileOps::originalPath(trash + "/files/photos/a"), QString());
        QString error;
        QCOMPARE(FileOps::restoreOne(trash + "/files/photos/a", &error), QString());
        QCOMPARE(error, QString("a has no record of where it came from."));
        QVERIFY(QFile::exists(trash + "/files/photos/a"));
        QVERIFY(FileOps::deleteTrashed(trash + "/files/photos/a"));
        QVERIFY(QFile::exists(trash + "/files/info/a.trashinfo"));
    }

    void trashAndRestoreRunInTheBackground()
    {
        // Trashing asks GIO about each item, and restoring can copy a whole
        // folder from another drive, so neither holds up the window: each
        // shows that it's busy, and says how it went once it's done.
        QTemporaryDir data;
        const auto restore = dataHomeAt(data.path());
        const QString trash = data.filePath("Trash");
        QDir().mkpath(trash + "/files");
        QDir().mkpath(trash + "/info");
        write(trash + "/files/a.txt", "a");
        write(trash + "/info/a.txt.trashinfo", "[Trash Info]\nPath=" + data.filePath("a.txt").toUtf8() + "\n");
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice), failed(&ops, &FileOps::failed);
        ops.restore({trash + "/files/a.txt"});
        QVERIFY(!ops.busy().isEmpty());
        QCOMPARE(notice.count(), 0);
        QTRY_COMPARE(notice.count(), 1);
        QVERIFY(ops.busy().isEmpty());
        QCOMPARE(notice.first().first().toString(), QString("Restored a.txt to %1.").arg(data.path()));
        QVERIFY(QFile::exists(data.filePath("a.txt")));

        // What's no longer there fails before GIO goes near a trash.
        ops.trash({data.filePath("gone.txt")});
        QVERIFY(!ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QTRY_COMPARE(failed.count(), 1);
        QVERIFY(ops.busy().isEmpty());
        QVERIFY(failed.first().first().toString().startsWith("Couldn't move to the trash: gone.txt ("));

        // One piece of work runs at a time. What's asked for meanwhile
        // doesn't start, and says so rather than doing nothing.
        ops.trash({data.filePath("gone.txt")});
        ops.restore({trash + "/files/a.txt"});
        QCOMPARE(failed.count(), 2);
        QCOMPARE(failed.last().first().toString(), QString("Try again once the work under way is done."));
        QTRY_COMPARE(failed.count(), 3);
    }

    void trashTakesNothingButDeletes()
    {
        // A paste or a drop into the trash would leave items with no note
        // saying where they came from.
        QTemporaryDir data, from;
        const auto restore = dataHomeAt(data.path());
        const QString files = data.filePath("Trash/files");
        QDir().mkpath(files);
        write(from.filePath("a.txt"), "a");
        FileOps ops;
        QVERIFY(ops.inTrash(files));
        QVERIFY(!ops.canDrop({QUrl::fromLocalFile(from.filePath("a.txt"))}, files));
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.cut({from.filePath("a.txt")});
        ops.paste(files);
        QCOMPARE(failed.count(), 1);
        QVERIFY(QDir(files).isEmpty());
    }

    void fileOpsCancelStopsACopyPartway()
    {
        // Cancel stops at the next file, or the next piece of a big one: a
        // file copied partway is removed, and what was copied before stays.
        // Copying a pipe reads it as its writer writes, so the copy is
        // partway for as long as the test likes.
        QTemporaryDir from, to;
        write(from.filePath("a.txt"), "a");
        const QByteArray pipe = QFile::encodeName(from.filePath("pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        FileOps::Job job;
        QString error;
        QFuture<QStringList> copied = QtConcurrent::run([&] {
            return FileOps::transfer({from.filePath("a.txt"), from.filePath("pipe")}, to.path(), FileOps::Copy, &error, {}, &job);
        });
        int writer = -1;
        const auto finish = qScopeGuard([&] {
            if (writer >= 0)
                close(writer);
            copied.waitForFinished();
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        QCOMPARE(::write(writer, "partial", 7), 7);
        QTRY_VERIFY(job.bytes >= 8);
        job.cancelled = true;
        QCOMPARE(::write(writer, "more", 4), 4);
        close(std::exchange(writer, -1));
        QCOMPARE(copied.result(), QStringList({"a.txt"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(job.done.load(), 1);
        QCOMPARE(job.total.load(), 2);
        QVERIFY(QFile::exists(to.filePath("a.txt")));
        QVERIFY(!QFileInfo::exists(to.filePath("pipe")));

        // From the window, Cancel says how far it got.
        QTemporaryDir again;
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice);
        ops.copy({from.filePath("a.txt"), from.filePath("pipe")});
        ops.paste(again.path());
        QVERIFY(!ops.busy().isEmpty());
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        ops.cancel();
        QCOMPARE(::write(writer, "x", 1), 1);
        close(std::exchange(writer, -1));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(notice.count(), 1);
        QCOMPARE(notice.first().first().toString(), QString("Stopped after 1 of 2 items."));
        QVERIFY(!QFileInfo::exists(again.filePath("pipe")));
    }

    void fileOpsKeepFolioRunningUntilDone()
    {
        // Closing the last window mid-copy leaves Folio running until the
        // copy is done, rather than quitting under it. The copy reads a pipe,
        // so it's under way until the test closes the pipe's writer.
        QTemporaryDir from, to;
        const QByteArray pipe = QFile::encodeName(from.filePath("pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        FileOps ops;
        ops.copy({from.filePath("pipe")});
        ops.paste(to.path());
        QVERIFY(!ops.busy().isEmpty());
        int writer = -1;
        const auto finish = qScopeGuard([&] {
            if (writer >= 0)
                close(writer);
            QTRY_VERIFY(ops.busy().isEmpty());
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));

        QObject scope;
        QTimer::singleShot(300, &scope, [&] { close(std::exchange(writer, -1)); });
        QCOMPARE(lastWindowClosed(), 0);
        QVERIFY(ops.busy().isEmpty());
        QVERIFY(QFileInfo::exists(to.filePath("pipe")));
    }

    void fileOpsKeepFolioRunningUntilAHelperIsDone()
    {
        // Compressing runs bsdtar, which a closed last window waits for too,
        // and one that can't start doesn't keep Folio running.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Compressing needs bsdtar.");
        QTemporaryDir dir;
        write(dir.filePath("x.txt"), "x");
        FileOps ops;
        ops.compress({dir.filePath("x.txt")});
        QVERIFY(!ops.busy().isEmpty());
        QCOMPARE(lastWindowClosed(), 0);
        QVERIFY(ops.busy().isEmpty());
        QVERIFY(QFileInfo::exists(dir.filePath("x.txt.zip")));

        QTemporaryDir empty;
        const auto path = pathAt(empty.path());
        ops.compress({dir.filePath("x.txt")});
        QCOMPARE(lastWindowClosed(), 0);
        QVERIFY(ops.busy().isEmpty());
    }

    void fileOpsCancelStopsACopyWaitingOnItsSource()
    {
        // Stop ends a copy waiting on a pipe nobody writes to, or on a file another program holds a lease on, and a signal meanwhile doesn't end the wait.
        QTemporaryDir from, to;
        const QByteArray pipe = QFile::encodeName(from.filePath("pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        write(from.filePath("leased"), "kept");
        const int holder = open(QFile::encodeName(from.filePath("leased")).constData(), O_RDWR);
        QVERIFY(holder >= 0);
        // Breaking a lease tells its holder with SIGIO, which would end the test.
        const auto io = signal(SIGIO, SIG_IGN), usr1 = signal(SIGUSR1, [](int) {});
        const auto restored = qScopeGuard([&] {
            close(holder);
            signal(SIGIO, io);
            signal(SIGUSR1, usr1);
        });
        for (const QString name : {"pipe", "leased"}) {
            if (name == "leased" && fcntl(holder, F_SETLEASE, F_WRLCK) != 0)
                QSKIP("This filesystem gives no leases.");
            FileOps::Job job;
            QString error;
            std::atomic<pthread_t> copier{};
            QFuture<bool> copied = QtConcurrent::run([&] {
                copier = pthread_self();
                return FileOps::copyRecursively(from.filePath(name), to.filePath(name), &error, false, &job);
            });
            // A copy Stop didn't reach ends once its source is let go, so a run that fails ends too.
            const auto finish = qScopeGuard([&] {
                job.cancelled = true;
                fcntl(holder, F_SETLEASE, F_UNLCK);
                if (const int writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK); writer >= 0)
                    close(writer);
                copied.waitForFinished();
            });
            QTRY_VERIFY(copier != pthread_t{});
            // Longer than a few of the copy's looks for Stop, 100 ms apart.
            QTest::qWait(300);
            pthread_kill(copier, SIGUSR1);
            // Negative invariant: EINTR from SIGUSR1 must not abort the blocked copy.
            QTest::qWait(100);
            QVERIFY(!copied.isFinished());
            job.cancelled = true;
            QTRY_VERIFY(copied.isFinished());
            QVERIFY(!copied.result());
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QVERIFY(!QFileInfo::exists(to.filePath(name)));
        }
    }

    void fileOpsCopyWaitsOutAPipesPause()
    {
        // A writer that goes quiet for longer than the copy's 100 ms looks for Stop is waited for, and what it sends after still arrives.
        QTemporaryDir from, to;
        const QByteArray pipe = QFile::encodeName(from.filePath("pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        FileOps::Job job;
        QString error;
        QFuture<bool> copied = QtConcurrent::run(
            [&] { return FileOps::copyRecursively(from.filePath("pipe"), to.filePath("pipe"), &error, false, &job); });
        int writer = -1;
        const auto finish = qScopeGuard([&] {
            job.cancelled = true;
            if (writer >= 0)
                close(writer);
            copied.waitForFinished();
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        QCOMPARE(::write(writer, "first ", 6), 6);
        QTRY_COMPARE(job.bytes.load(), 6);
        // Negative invariant: pause longer than the 100 ms cancel-poll interval must not end the copy.
        QTest::qWait(300);
        QVERIFY(!copied.isFinished());
        QCOMPARE(::write(writer, "second", 6), 6);
        close(std::exchange(writer, -1));
        QTRY_VERIFY(copied.isFinished());
        QVERIFY(copied.result());
        QCOMPARE(contents(to.filePath("pipe")), QByteArray("first second"));
    }

    void fileOpsCopyWaitsOutALease()
    {
        // A file another program holds a lease on is copied whole once the lease is given up.
        QTemporaryDir from, to;
        write(from.filePath("leased"), "kept");
        const int holder = open(QFile::encodeName(from.filePath("leased")).constData(), O_RDWR);
        QVERIFY(holder >= 0);
        // Breaking a lease tells its holder with SIGIO, which would end the test.
        const auto io = signal(SIGIO, SIG_IGN);
        const auto restored = qScopeGuard([&] {
            close(holder);
            signal(SIGIO, io);
        });
        if (fcntl(holder, F_SETLEASE, F_WRLCK) != 0)
            QSKIP("This filesystem gives no leases.");
        FileOps::Job job;
        QString error;
        QFuture<bool> copied = QtConcurrent::run(
            [&] { return FileOps::copyRecursively(from.filePath("leased"), to.filePath("leased"), &error, false, &job); });
        const auto finish = qScopeGuard([&] {
            job.cancelled = true;
            fcntl(holder, F_SETLEASE, F_UNLCK);
            copied.waitForFinished();
        });
        // The copy's open has asked for the lease to be given up.
        QTRY_COMPARE(fcntl(holder, F_GETLEASE), F_RDLCK);
        QCOMPARE(fcntl(holder, F_SETLEASE, F_UNLCK), 0);
        QTRY_VERIFY(copied.isFinished());
        QVERIFY(copied.result());
        QCOMPARE(contents(to.filePath("leased")), QByteArray("kept"));
    }

    void fileOpsCancelledMoveAcrossDrivesKeepsOriginals()
    {
        // Across drives each original goes once it's copied, so a move
        // cancelled partway removes only what fully arrived: the file it
        // was on stays, and so does what it never reached.
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        QTemporaryDir from;
        QDir(from.path()).mkdir("box");
        write(from.filePath("box/a.txt"), "a");
        write(from.filePath("box/z.txt"), "z");
        const QByteArray pipe = QFile::encodeName(from.filePath("box/pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        FileOps::Job job;
        QString error;
        QFuture<QStringList> moved = QtConcurrent::run([&] {
            return FileOps::transfer({from.filePath("box")}, other->path(), FileOps::Move, &error, {}, &job);
        });
        int writer = -1;
        const auto finish = qScopeGuard([&] {
            if (writer >= 0)
                close(writer);
            moved.waitForFinished();
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        QCOMPARE(::write(writer, "partial", 7), 7);
        QTRY_VERIFY(job.bytes >= 8);
        job.cancelled = true;
        QCOMPARE(::write(writer, "more", 4), 4);
        close(std::exchange(writer, -1));
        // What arrived is the only copy of a.txt now, so it's shown.
        QCOMPARE(moved.result(), QStringList({"box"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        // A single folder counts what's in it.
        QCOMPARE(job.total.load(), 3);
        QCOMPARE(job.done.load(), 1);
        QVERIFY(QFile::exists(other->filePath("box/a.txt")));
        QVERIFY(!QFile::exists(from.filePath("box/a.txt")));
        QVERIFY(QFileInfo::exists(from.filePath("box/pipe")));
        QVERIFY(!QFileInfo::exists(other->filePath("box/pipe")));
        QVERIFY(QFile::exists(from.filePath("box/z.txt")));
        QVERIFY(!QFile::exists(other->filePath("box/z.txt")));
    }

    void fileOpsAskWhichClashes()
    {
        // Only a name that's taken by something else clashes: not a copy
        // onto itself (kept beside it, as always), nor a move into the
        // folder it's in.
        QTemporaryDir from, to;
        write(from.filePath("a.txt"), "a");
        write(from.filePath("b.txt"), "b");
        write(to.filePath("a.txt"), "old");
        QCOMPARE(FileOps::clashes({from.filePath("a.txt"), from.filePath("b.txt")}, to.path()),
                 QStringList({from.filePath("a.txt")}));
        QCOMPARE(FileOps::clashes({from.filePath("a.txt")}, from.path()), QStringList());
    }

    void fileOpsCopyOntoItselfKeepsBoth()
    {
        // Copied into its own folder, an item is kept beside itself, never
        // asked about, and never replaced by itself, also when the folder
        // is reached through a link to it, where replacing would send the
        // original to the trash before copying it.
        QTemporaryDir data, dir, links;
        const auto restore = dataHomeAt(data.path());
        write(dir.filePath("a.txt"), "a");
        QVERIFY(QFile::link(dir.path(), links.filePath("same")));
        const QString same = links.filePath("same");
        QCOMPARE(FileOps::clashes({dir.filePath("a.txt")}, same), QStringList());
        QString error;
        QCOMPARE(FileOps::transfer({dir.filePath("a.txt")}, dir.path(), FileOps::Copy, &error),
                 QStringList({"a (copy).txt"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(FileOps::transfer({dir.filePath("a.txt")}, same, FileOps::Copy, &error,
                                   {{dir.filePath("a.txt"), FileOps::Replace}}),
                 QStringList({"a (copy 2).txt"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        // Moved into where it already is, it stays.
        FileOps::transfer({dir.filePath("a.txt")}, same, FileOps::Move, &error, {{dir.filePath("a.txt"), FileOps::Replace}});
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(contents(dir.filePath("a.txt")), QByteArray("a"));
        QVERIFY(!QFileInfo::exists(data.filePath("Trash/files/a.txt")));
    }

    void fileOpsReplaceSkipOrKeepBoth()
    {
        QTemporaryDir data, from, to;
        const auto restore = dataHomeAt(data.path());
        for (const char *name : {"replace.txt", "skip.txt", "both.txt"}) {
            write(from.filePath(name), "new");
            write(to.filePath(name), "old");
        }
        const QStringList paths{from.filePath("replace.txt"), from.filePath("skip.txt"), from.filePath("both.txt")};
        QString error;
        QList<FileOps::Step> steps;
        const QStringList made = FileOps::transfer(paths, to.path(), FileOps::Copy, &error,
                                                   {{paths[0], FileOps::Replace}, {paths[1], FileOps::Skip}, {paths[2], FileOps::KeepBoth}},
                                                   nullptr, &steps);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(made, QStringList({"replace.txt", "both (copy).txt"}));
        QCOMPARE(contents(to.filePath("replace.txt")), QByteArray("new"));
        QCOMPARE(contents(to.filePath("skip.txt")), QByteArray("old"));
        QCOMPARE(contents(to.filePath("both.txt")), QByteArray("old"));
        QCOMPARE(contents(to.filePath("both (copy).txt")), QByteArray("new"));
        // What's replaced isn't deleted: it's in the trash, with its note.
        const QString trashed = data.filePath("Trash/files/replace.txt");
        QCOMPARE(contents(trashed), QByteArray("old"));
        QCOMPARE(FileOps::originalPath(trashed), to.filePath("replace.txt"));
        QCOMPARE(steps.size(), 3);
        QCOMPARE(steps[0].other, trashed);
    }

    void fileOpsKeepBothBesideALinkThatLeadsNowhere()
    {
        // A link that leads nowhere takes its name: Keep Both copies beside
        // it, and the link, never the copy's, is never noted for undo to
        // send to the trash.
        QTemporaryDir from, to;
        write(from.filePath("a.txt"), "a");
        QVERIFY(QFile::link(to.filePath("gone"), to.filePath("a.txt")));
        QCOMPARE(FileOps::freeName(to.path(), "a.txt"), QString("a (copy).txt"));
        QString error;
        QList<FileOps::Step> steps;
        QCOMPARE(FileOps::transfer({from.filePath("a.txt")}, to.path(), FileOps::Copy, &error, {}, nullptr, &steps),
                 QStringList({"a (copy).txt"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(steps.size(), 1);
        QCOMPARE(steps[0].path, to.filePath("a (copy).txt"));
        QVERIFY(QFileInfo(to.filePath("a.txt")).isSymLink());

        // A copy that can't make its item says it made nothing.
        bool made = true;
        QVERIFY(!FileOps::copyRecursively(from.filePath("a.txt"), to.filePath("a.txt"), &error, false, nullptr, &made));
        QVERIFY(!made);
    }

    void fileOpsReplaceThatFailsPutsTheOldOneBack()
    {
        // What's replaced goes to the trash first; when nothing takes its
        // place (a file that can't be read, a full drive, a cancel), it's
        // put back rather than left there.
        QTemporaryDir data, from, to;
        const auto restore = dataHomeAt(data.path());
        write(from.filePath("a.txt"), "new");
        write(to.filePath("a.txt"), "old");
        QFile::setPermissions(from.filePath("a.txt"), QFile::Permissions());
        if (QFile(from.filePath("a.txt")).open(QIODevice::ReadOnly))
            QSKIP("Running as root reads everything.");
        QString error;
        QList<FileOps::Step> steps;
        QVERIFY(FileOps::transfer({from.filePath("a.txt")}, to.path(), FileOps::Copy, &error,
                                  {{from.filePath("a.txt"), FileOps::Replace}}, nullptr, &steps)
                    .isEmpty());
        QCOMPARE(error, QString("Couldn't copy a.txt."));
        QCOMPARE(contents(to.filePath("a.txt")), QByteArray("old"));
        QVERIFY(!QFileInfo::exists(data.filePath("Trash/files/a.txt")));
        QVERIFY(steps.isEmpty());
    }

    void fileOpsMergeFolders()
    {
        // A folder onto a folder merges: what's new goes in, and a clash
        // inside is replaced the same way, the old one to the trash.
        QTemporaryDir data, from, to;
        const auto restore = dataHomeAt(data.path());
        QDir(from.path()).mkpath("album/sub");
        QDir(to.path()).mkpath("album/sub");
        write(from.filePath("album/a.jpg"), "new");
        write(from.filePath("album/sub/c.jpg"), "c");
        write(to.filePath("album/a.jpg"), "old");
        write(to.filePath("album/keep.jpg"), "keep");
        QString error;
        QCOMPARE(FileOps::transfer({from.filePath("album")}, to.path(), FileOps::Move, &error,
                                   {{from.filePath("album"), FileOps::Replace}}),
                 QStringList({"album"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(contents(to.filePath("album/a.jpg")), QByteArray("new"));
        QCOMPARE(contents(to.filePath("album/keep.jpg")), QByteArray("keep"));
        QCOMPARE(contents(to.filePath("album/sub/c.jpg")), QByteArray("c"));
        QCOMPARE(contents(data.filePath("Trash/files/a.jpg")), QByteArray("old"));
        // Moved, the emptied folder goes.
        QVERIFY(!QFileInfo::exists(from.filePath("album")));
    }

    void fileOpsAskAboutEachClashOrAll()
    {
        // Pasting asks about each clash before anything is copied; the
        // answer can go for the rest, and Escape cancels the lot.
        QTemporaryDir from, to;
        for (const char *name : {"x.txt", "y.txt", "z.txt"})
            write(from.filePath(name), "new");
        write(to.filePath("x.txt"), "old");
        write(to.filePath("y.txt"), "old");
        QDir(from.path()).mkdir("box");
        QDir(to.path()).mkdir("box");
        FileOps ops;
        QSignalSpy done(&ops, &FileOps::done);
        ops.copy({from.filePath("box"), from.filePath("x.txt"), from.filePath("y.txt"), from.filePath("z.txt")});
        ops.paste(to.path());
        QVERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.clash().value("name").toString(), QString("box"));
        QCOMPARE(ops.clash().value("folder").toString(), QFileInfo(to.path()).fileName());
        QVERIFY(ops.clash().value("merge").toBool());
        QCOMPARE(ops.clash().value("others").toInt(), 2);
        ops.answerClash("both", false);
        QCOMPARE(ops.clash().value("name").toString(), QString("x.txt"));
        QVERIFY(!ops.clash().value("merge").toBool());
        QCOMPARE(ops.clash().value("others").toInt(), 1);
        // Nothing is copied until the last answer.
        QVERIFY(!QFile::exists(to.filePath("z.txt")));
        ops.answerClash("skip", true);
        QVERIFY(ops.clash().isEmpty());
        QVERIFY(done.wait(3000));
        QVERIFY(QFileInfo(to.filePath("box (copy)")).isDir());
        QCOMPARE(contents(to.filePath("x.txt")), QByteArray("old"));
        QCOMPARE(contents(to.filePath("y.txt")), QByteArray("old"));
        QCOMPARE(contents(to.filePath("z.txt")), QByteArray("new"));
        QVERIFY(!QFile::exists(to.filePath("x (copy).txt")));

        // Cancelled, nothing happens at all.
        QTemporaryDir fresh;
        write(fresh.filePath("x.txt"), "old");
        ops.copy({from.filePath("x.txt"), from.filePath("z.txt")});
        ops.paste(fresh.path());
        QVERIFY(!ops.clash().isEmpty());
        ops.dropClash();
        QVERIFY(ops.clash().isEmpty());
        QVERIFY(ops.busy().isEmpty());
        QVERIFY(!QFile::exists(fresh.filePath("z.txt")));
    }

    void undoAndRedoRenameMoveAndTrash()
    {
        QTemporaryDir data, dir;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        write(dir.filePath("a.txt"), "a");
        write(dir.filePath("c.txt"), "c");
        QDir(dir.path()).mkdir("sub");
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice), failed(&ops, &FileOps::failed);
        // Each rename is told, so the sidebar's pins follow it: by Rename,
        // and by undoing and redoing one. A blank name renames nothing.
        QSignalSpy renamed(&ops, &FileOps::renamed);
        const auto lastRename = [&] { return renamed.last().at(0).toString() + " > " + renamed.last().at(1).toString(); };
        QCOMPARE(ops.undoName(), QString());

        QCOMPARE(ops.rename(dir.filePath("a.txt"), "  "), QString());
        QCOMPARE(renamed.count(), 0);
        QCOMPARE(ops.rename(dir.filePath("a.txt"), "b.txt"), QString());
        QCOMPARE(lastRename(), dir.filePath("a.txt") + " > " + dir.filePath("b.txt"));
        QCOMPARE(ops.undoName(), QString("Undo Rename"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QFile::exists(dir.filePath("a.txt")));
        QVERIFY(!QFile::exists(dir.filePath("b.txt")));
        QCOMPARE(notice.last().first().toString(), QString("Undid renaming a.txt."));
        QCOMPARE(lastRename(), dir.filePath("b.txt") + " > " + dir.filePath("a.txt"));
        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QFile::exists(dir.filePath("b.txt")));
        QCOMPARE(notice.last().first().toString(), QString("Redid renaming a.txt."));
        QCOMPARE(lastRename(), dir.filePath("a.txt") + " > " + dir.filePath("b.txt"));
        const int renames = renamed.count();

        ops.cut({dir.filePath("b.txt"), dir.filePath("c.txt")});
        ops.paste(dir.filePath("sub"));
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QFile::exists(dir.filePath("sub/b.txt")));
        QCOMPARE(ops.undoName(), QString("Undo Move"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QFile::exists(dir.filePath("b.txt")));
        QVERIFY(QFile::exists(dir.filePath("c.txt")));
        QVERIFY(QDir(dir.filePath("sub")).isEmpty());
        QCOMPARE(notice.last().first().toString(), QString("Undid moving 2 items."));
        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QFile::exists(dir.filePath("sub/b.txt")));
        QVERIFY(QFile::exists(dir.filePath("sub/c.txt")));

        ops.trash({dir.filePath("sub/b.txt"), dir.filePath("sub/c.txt")});
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QDir(dir.filePath("sub")).isEmpty());
        QCOMPARE(ops.undoName(), QString("Undo Delete"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(dir.filePath("sub/b.txt")), QByteArray("a"));
        QCOMPARE(contents(dir.filePath("sub/c.txt")), QByteArray("c"));
        QVERIFY(QDir(data.filePath("Trash/files")).isEmpty());
        QVERIFY(QDir(data.filePath("Trash/info")).isEmpty());
        QCOMPARE(notice.last().first().toString(), QString("Undid moving 2 items to the trash."));
        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QDir(dir.filePath("sub")).isEmpty());
        QCOMPARE(QDir(data.filePath("Trash/files")).entryList(QDir::Files), QStringList({"b.txt", "c.txt"}));
        QCOMPARE(failed.count(), 0);
        // Moving and trashing aren't renaming.
        QCOMPARE(renamed.count(), renames);

        // Undo goes back through them all, the newest first.
        for (int i = 0; i < 3; ++i) {
            ops.undo();
            QTRY_VERIFY(ops.busy().isEmpty());
        }
        QCOMPARE(contents(dir.filePath("a.txt")), QByteArray("a"));
        QCOMPARE(contents(dir.filePath("c.txt")), QByteArray("c"));
        QCOMPARE(ops.undoName(), QString());
        QCOMPARE(failed.count(), 0);
        // The last of them a rename, told as the others weren't.
        QCOMPARE(renamed.count(), renames + 1);
        QCOMPARE(lastRename(), dir.filePath("b.txt") + " > " + dir.filePath("a.txt"));
    }

    void undoAndRedoPasteAndReplace()
    {
        // A copy is undone by moving it to the trash, and redone by
        // bringing it back; a replace puts the replaced one back too.
        QTemporaryDir data, from, to;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        write(from.filePath("a.txt"), "new");
        write(from.filePath("b.txt"), "new");
        write(from.filePath("r.txt"), "new");
        write(to.filePath("r.txt"), "old");
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice), failed(&ops, &FileOps::failed);
        ops.copy({from.filePath("a.txt"), from.filePath("b.txt")});
        ops.paste(to.path());
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.undoName(), QString("Undo Copy"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(!QFile::exists(to.filePath("a.txt")));
        QVERIFY(!QFile::exists(to.filePath("b.txt")));
        QCOMPARE(contents(data.filePath("Trash/files/a.txt")), QByteArray("new"));
        QCOMPARE(notice.last().first().toString(), QString("Undid copying 2 items."));
        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(to.filePath("a.txt")), QByteArray("new"));
        QCOMPARE(contents(to.filePath("b.txt")), QByteArray("new"));
        QVERIFY(QDir(data.filePath("Trash/files")).isEmpty());

        ops.copy({from.filePath("r.txt")});
        ops.paste(to.path());
        ops.answerClash("replace", false);
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(to.filePath("r.txt")), QByteArray("new"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(to.filePath("r.txt")), QByteArray("old"));
        // The new one went to the trash while the old one was still there.
        QCOMPARE(QDir(data.filePath("Trash/files")).entryList(QDir::Files), QStringList({"r.txt.2"}));
        QCOMPARE(contents(data.filePath("Trash/files/r.txt.2")), QByteArray("new"));
        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(to.filePath("r.txt")), QByteArray("new"));
        QCOMPARE(contents(data.filePath("Trash/files/r.txt")), QByteArray("old"));
        QCOMPARE(failed.count(), 0);
    }

    void undoAndRedoAMergingMove()
    {
        // Moved onto a folder of the same name, a folder merges and goes;
        // undo makes it and each folder in it again, empty ones too, with
        // their permissions and times, and redo takes them away again.
        QTemporaryDir data, from, to;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        QDir(from.path()).mkpath("album/empty");
        QDir(to.path()).mkpath("album/empty");
        write(from.filePath("album/a.jpg"), "a");
        QFile::setPermissions(from.filePath("album/empty"), QFile::ReadOwner | QFile::ExeOwner | QFile::ReadGroup);
        QFile::setPermissions(from.filePath("album"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ExeOther);
        const QDateTime then = QDateTime::currentDateTime().addDays(-3);
        for (const char *folder : {"album", "album/empty"}) {
            const timespec times[2] = {{0, UTIME_OMIT}, {then.toSecsSinceEpoch(), 0}};
            QCOMPARE(::utimensat(AT_FDCWD, QFile::encodeName(from.filePath(folder)).constData(), times, 0), 0);
        }
        const auto permissions = [&](const char *folder) { return QFileInfo(from.filePath(folder)).permissions(); };
        const auto wasThen = [&](const char *folder) {
            return QFileInfo(from.filePath(folder)).lastModified().toSecsSinceEpoch() == then.toSecsSinceEpoch();
        };
        const auto emptyWas = permissions("album/empty"), albumWas = permissions("album");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.cut({from.filePath("album")});
        ops.paste(to.path());
        ops.answerClash("replace", false);
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(!QFileInfo::exists(from.filePath("album")));
        QCOMPARE(contents(to.filePath("album/a.jpg")), QByteArray("a"));

        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(from.filePath("album/a.jpg")), QByteArray("a"));
        QVERIFY(QFileInfo(from.filePath("album/empty")).isDir());
        QCOMPARE(permissions("album/empty"), emptyWas);
        QCOMPARE(permissions("album"), albumWas);
        QVERIFY(wasThen("album"));
        QVERIFY(wasThen("album/empty"));
        QVERIFY(QFileInfo(to.filePath("album/empty")).isDir());

        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(!QFileInfo::exists(from.filePath("album")));
        QCOMPARE(contents(to.filePath("album/a.jpg")), QByteArray("a"));
        QCOMPARE(failed.count(), 0);
    }

    void undoAndRedoTakeTurnsAcrossPanes()
    {
        // The history is every pane's: while one pane undoes, another can't
        // undo too.
        QTemporaryDir dir;
        FileOps::forgetHistory();
        write(dir.filePath("a.txt"), "a");
        write(dir.filePath("c.txt"), "c");
        FileOps left, right;
        QSignalSpy failed(&right, &FileOps::failed), leftFailed(&left, &FileOps::failed);
        QCOMPARE(left.rename(dir.filePath("a.txt"), "b.txt"), QString());
        QCOMPARE(left.rename(dir.filePath("c.txt"), "d.txt"), QString());
        left.undo();
        right.undo();
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.last().first().toString(), QString("Try again once the work under way is done."));
        QTRY_VERIFY(left.busy().isEmpty());
        QVERIFY(QFile::exists(dir.filePath("c.txt")));
        QVERIFY(QFile::exists(dir.filePath("b.txt")));

        // Nor can another pane change files while an undo runs, which could
        // put another item where the undo hasn't reached yet.
        left.undo();
        QCOMPARE(right.rename(dir.filePath("c.txt"), "e.txt"), QString("Try again once the work under way is done."));
        right.newFolder(dir.path());
        right.duplicate(dir.filePath("c.txt"));
        QCOMPARE(failed.count(), 3);
        QCOMPARE(failed.last().first().toString(), QString("Try again once the work under way is done."));
        QTRY_VERIFY(left.busy().isEmpty());
        QCOMPARE(QDir(dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList({"a.txt", "c.txt"}));
        QCOMPARE(left.undoName(), QString());

        // And an undo waits for file work in another pane.
        right.duplicate(dir.filePath("c.txt"));
        left.redo();
        QCOMPARE(leftFailed.count(), 1);
        QCOMPARE(leftFailed.last().first().toString(), QString("Try again once the work under way is done."));
        QTRY_VERIFY(right.busy().isEmpty());
        QVERIFY(QFile::exists(dir.filePath("a.txt")));
    }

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

    void workOutlivesItsClosedPane()
    {
        // A pane closed while its work runs leaves the work to finish, and
        // what it changed can still be undone from another.
        QTemporaryDir data, dir;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        write(dir.filePath("a.txt"), "a");
        QPointer<FileOps> closed = new FileOps;
        closed->duplicate(dir.filePath("a.txt"));
        QVERIFY(!closed->busy().isEmpty());
        closed->deleteWhenDone();
        QVERIFY(closed);
        QTRY_VERIFY(!closed);
        FileOps other;
        QCOMPARE(other.undoName(), QString("Undo Duplicate"));
        QVERIFY(QFile::exists(dir.filePath("a (copy).txt")));

        // One waiting on a clash goes without asking.
        closed = new FileOps;
        closed->copy({dir.filePath("a.txt")});
        QTemporaryDir to;
        write(to.filePath("a.txt"), "old");
        closed->paste(to.path());
        QVERIFY(!closed->clash().isEmpty());
        closed->deleteWhenDone();
        QTRY_VERIFY(!closed);
        QCOMPARE(contents(to.filePath("a.txt")), QByteArray("old"));
    }

    void undoRefusesWhatsChangedSince()
    {
        // Undo checks everything is still where the change left it, and
        // that nothing's in the way, before it touches anything; refused,
        // the change stays there to undo.
        QTemporaryDir dir;
        FileOps::forgetHistory();
        write(dir.filePath("a.txt"), "a");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        QCOMPARE(ops.rename(dir.filePath("a.txt"), "b.txt"), QString());
        QVERIFY(QFile::rename(dir.filePath("b.txt"), dir.filePath("c.txt")));
        ops.undo();
        QVERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.last().first().toString(), QString("Can't undo that: b.txt isn't where it was left."));
        QCOMPARE(ops.undoName(), QString("Undo Rename"));

        QVERIFY(QFile::rename(dir.filePath("c.txt"), dir.filePath("b.txt")));
        write(dir.filePath("a.txt"), "newer");
        ops.undo();
        QCOMPARE(failed.last().first().toString(),
                 QString("Can't undo that: a.txt already exists in %1.").arg(QFileInfo(dir.path()).fileName()));
        QCOMPARE(contents(dir.filePath("a.txt")), QByteArray("newer"));
        QVERIFY(QFile::exists(dir.filePath("b.txt")));
        QCOMPARE(ops.undoName(), QString("Undo Rename"));
    }

    void undoRefusesAnotherItemPutWhereItsWas()
    {
        // Renamed, then moved away by another app, an item can have another
        // take its name; undo leaves that one be rather than renaming it.
        QTemporaryDir dir, away;
        FileOps::forgetHistory();
        write(dir.filePath("a.txt"), "mine");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        QCOMPARE(ops.rename(dir.filePath("a.txt"), "b.txt"), QString());
        QVERIFY(QFile::rename(dir.filePath("b.txt"), away.filePath("b.txt")));
        write(dir.filePath("b.txt"), "theirs");
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.last().first().toString(), QString("Can't undo that: b.txt isn't where it was left."));
        QCOMPARE(contents(dir.filePath("b.txt")), QByteArray("theirs"));
        QVERIFY(!QFileInfo::exists(dir.filePath("a.txt")));

        // Back where it was left, it's undone, and redone.
        QVERIFY(QFile::remove(dir.filePath("b.txt")));
        QVERIFY(QFile::rename(away.filePath("b.txt"), dir.filePath("b.txt")));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(dir.filePath("a.txt")), QByteArray("mine"));
        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(dir.filePath("b.txt")), QByteArray("mine"));
        QCOMPARE(failed.count(), 1);
    }

    void undoRefusesATrashedItemThatsSinceAnother()
    {
        // Deleted from the trash for good, an item's name there can go to
        // the next one trashed, by another app. Undoing the first trashing
        // would then bring that one back in its place.
        QTemporaryDir data, dir, elsewhere;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        write(dir.filePath("a.txt"), "mine");
        write(elsewhere.filePath("a.txt"), "theirs");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.trash({dir.filePath("a.txt")});
        QTRY_VERIFY(ops.busy().isEmpty());
        const QString trashed = data.filePath("Trash/files/a.txt");
        QVERIFY(FileOps::deleteTrashed(trashed));
        QString error;
        QCOMPARE(FileOps::trashOne(elsewhere.filePath("a.txt"), &error), trashed);
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.last().first().toString(), QString("Can't undo that: a.txt isn't where it was left."));
        QVERIFY(!QFileInfo::exists(dir.filePath("a.txt")));
        QCOMPARE(FileOps::originalPath(trashed), elsewhere.filePath("a.txt"));
    }

    void renamesNeverReplaceWhereDrivesCantPromiseIt()
    {
        // A drive that can't rename without replacing still never replaces:
        // a file or link is linked under its new name, a name that's taken
        // is passed over for the next, and a folder is copied.
        QTemporaryDir data, dir, to;
        const auto restore = dataHomeAt(data.path());
        FileOps::drivesRefuseNoReplace = true;
        const auto reset = qScopeGuard([] { FileOps::drivesRefuseNoReplace = false; });
        write(dir.filePath("a.txt"), "mine");
        QDir(data.path()).mkpath("Trash/files");
        write(data.filePath("Trash/files/a.txt"), "left behind");
        QString error;
        QCOMPARE(FileOps::trashOne(dir.filePath("a.txt"), &error), data.filePath("Trash/files/a.txt.2"));
        QCOMPARE(error, QString());
        QCOMPARE(contents(data.filePath("Trash/files/a.txt")), QByteArray("left behind"));
        QCOMPARE(contents(data.filePath("Trash/files/a.txt.2")), QByteArray("mine"));
        QVERIFY(!QFileInfo::exists(dir.filePath("a.txt")));

        QVERIFY(QFile::link("nowhere", dir.filePath("link")));
        QCOMPARE(FileOps::trashOne(dir.filePath("link"), &error), data.filePath("Trash/files/link"));
        QCOMPARE(QFileInfo(data.filePath("Trash/files/link")).readSymLink(), QString("nowhere"));

        QDir(dir.path()).mkdir("box");
        write(dir.filePath("box/b.txt"), "b");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.cut({dir.filePath("box")});
        ops.paste(to.path());
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(to.filePath("box/b.txt")), QByteArray("b"));
        QVERIFY(!QFileInfo::exists(dir.filePath("box")));
    }

    void fileOpsTakeAnItemChosenTwiceOnce()
    {
        // The same item can be handed over twice (from another app's
        // clipboard); it's copied once, not once more as a "(copy)".
        QTemporaryDir from, to;
        write(from.filePath("a.txt"), "a");
        QString error;
        QCOMPARE(FileOps::transfer({from.filePath("a.txt"), from.filePath("a.txt")}, to.path(), FileOps::Copy, &error),
                 QStringList({"a.txt"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(QDir(to.path()).entryList(QDir::Files), QStringList({"a.txt"}));
    }

    void extractOneItemBesideTheArchive()
    {
        // An archive holding one folder (or file) puts it beside the
        // archive, under its own name; nothing else is left behind.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir dir, source;
        QDir(source.path()).mkpath("album/sub");
        write(source.filePath("album/a.jpg"), "a");
        write(source.filePath("album/sub/b.jpg"), "b");
        pack(dir.filePath("photos.tar.gz"), source.path(), {"album"});
        FileOps ops;
        QVERIFY(ops.canExtract({dir.filePath("photos.tar.gz")}));
        QSignalSpy done(&ops, &FileOps::done), failed(&ops, &FileOps::failed);
        ops.extract({dir.filePath("photos.tar.gz")});
        QVERIFY(done.wait(5000));
        QCOMPARE(done.first(), QList<QVariant>({dir.path(), "album"}));
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(dir.filePath("album/a.jpg")), QByteArray("a"));
        QCOMPARE(contents(dir.filePath("album/sub/b.jpg")), QByteArray("b"));
        QCOMPARE(everything(dir.path()), QStringList({"album", "photos.tar.gz"}));
    }

    void extractManyItemsIntoAFolder()
    {
        // Several items go into a new folder named after the archive,
        // without its extensions, so they don't spill over the folder.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir dir, source;
        write(source.filePath("a.txt"), "a");
        write(source.filePath("b.txt"), "b");
        pack(dir.filePath("notes.tar.xz"), source.path(), {"a.txt", "b.txt"});
        pack(dir.filePath("more.zip"), source.path(), {"a.txt", "b.txt"});
        FileOps ops;
        QSignalSpy done(&ops, &FileOps::done);
        ops.extract({dir.filePath("notes.tar.xz"), dir.filePath("more.zip")});
        QVERIFY(done.wait(5000));
        QCOMPARE(done.first(), QList<QVariant>({dir.path(), "notes"}));
        QCOMPARE(contents(dir.filePath("notes/a.txt")), QByteArray("a"));
        QCOMPARE(contents(dir.filePath("notes/b.txt")), QByteArray("b"));
        QCOMPARE(contents(dir.filePath("more/b.txt")), QByteArray("b"));
        QCOMPARE(everything(dir.path()), QStringList({"more", "more.zip", "notes", "notes.tar.xz"}));
        // Only archives are offered: not a lone compressed file, a disk
        // image (that's for burning), a document, nor a folder.
        write(dir.filePath("single.txt.gz"), "x");
        write(dir.filePath("installer.iso"), QByteArray(64 * 1024, '\0'));
        write(dir.filePath("notes.txt"), "text");
        QVERIFY(!ops.canExtract({dir.filePath("installer.iso")}));
        QVERIFY(!ops.canExtract({dir.filePath("notes.txt")}));
        QVERIFY(ops.canExtract({dir.filePath("notes.tar.xz"), dir.filePath("more.zip")}));
        QVERIFY(!ops.canExtract({dir.filePath("notes.tar.xz"), dir.filePath("single.txt.gz")}));
        QVERIFY(!ops.canExtract({dir.filePath("notes")}));
        QVERIFY(!ops.canExtract({}));
    }

    void openingAnArchiveExtractsIt()
    {
        // Double-clicking (or Return on) an archive unpacks it beside
        // itself, as Extract does, instead of handing it to an app.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir dir, source;
        write(source.filePath("a.txt"), "a");
        write(source.filePath("b.txt"), "b");
        pack(dir.filePath("notes.zip"), source.path(), {"a.txt", "b.txt"});
        Backend backend(dir.path());
        FileOps ops;
        backend.setFileOps(&ops);
        QSignalSpy done(&ops, &FileOps::done);
        backend.open(dir.filePath("notes.zip"));
        QVERIFY(done.wait(5000));
        QCOMPARE(contents(dir.filePath("notes/a.txt")), QByteArray("a"));
        QCOMPARE(everything(dir.path()), QStringList({"notes", "notes.zip"}));
    }

    void extractAsksWhenTheNameIsTaken()
    {
        // The name that would appear is asked about like a paste's, Keep
        // Both first; cancelling leaves nothing, not even the hidden
        // extraction.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir data, dir, source;
        const auto restore = dataHomeAt(data.path());
        write(source.filePath("a.txt"), "new");
        write(source.filePath("b.txt"), "new");
        pack(dir.filePath("notes.zip"), source.path(), {"a.txt", "b.txt"});
        QDir(dir.path()).mkdir("notes");
        write(dir.filePath("notes/a.txt"), "old");
        FileOps ops;
        QSignalSpy done(&ops, &FileOps::done), clash(&ops, &FileOps::clashChanged);
        ops.extract({dir.filePath("notes.zip")});
        QVERIFY(clash.wait(5000));
        QCOMPARE(ops.clash().value("name").toString(), QString("notes"));
        QCOMPARE(ops.clash().value("merge").toBool(), true);
        ops.dropClash();
        QTRY_COMPARE(everything(dir.path()), QStringList({"notes", "notes.zip"}));
        QCOMPARE(everything(dir.filePath("notes")), QStringList({"a.txt"}));

        ops.extract({dir.filePath("notes.zip")});
        QVERIFY(clash.wait(5000));
        ops.answerClash("both", false);
        QVERIFY(done.wait(5000));
        QCOMPARE(done.first(), QList<QVariant>({dir.path(), "notes (copy)"}));
        QCOMPARE(contents(dir.filePath("notes (copy)/a.txt")), QByteArray("new"));
        QCOMPARE(contents(dir.filePath("notes/a.txt")), QByteArray("old"));

        // Merged, what's replaced inside goes to the trash.
        ops.extract({dir.filePath("notes.zip")});
        QVERIFY(clash.wait(5000));
        ops.answerClash("replace", false);
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(dir.filePath("notes/a.txt")), QByteArray("new"));
        QCOMPARE(contents(dir.filePath("notes/b.txt")), QByteArray("new"));
        QCOMPARE(contents(data.filePath("Trash/files/a.txt")), QByteArray("old"));
        QCOMPARE(everything(dir.path()), QStringList({"notes", "notes (copy)", "notes.zip"}));
    }

    void extractAsksAboutNamesTwoArchivesShare()
    {
        // Two archives each giving readme.txt, a name that's free: the
        // second is asked about, not quietly kept beside.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir data, dir, one, two;
        const auto restore = dataHomeAt(data.path());
        write(one.filePath("readme.txt"), "one");
        write(two.filePath("readme.txt"), "two");
        pack(dir.filePath("one.zip"), one.path(), {"readme.txt"});
        pack(dir.filePath("two.zip"), two.path(), {"readme.txt"});
        FileOps ops;
        QSignalSpy clash(&ops, &FileOps::clashChanged);
        ops.extract({dir.filePath("one.zip"), dir.filePath("two.zip")});
        QVERIFY(clash.wait(5000));
        QCOMPARE(ops.clash().value("name").toString(), QString("readme.txt"));
        ops.answerClash("skip", true);
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(everything(dir.path()), QStringList({"one.zip", "readme.txt", "two.zip"}));
        QCOMPARE(contents(dir.filePath("readme.txt")), QByteArray("one"));
    }

    void extractPlacesInTheBackgroundAndCanStop()
    {
        // Merging what's extracted into a folder that's there goes through
        // it all, off the UI thread, and Cancel stops it: what's not placed
        // goes with the hidden folder. The worker is held back until the
        // cancel, so it's stopped before it starts.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir data, dir, source;
        const auto restore = dataHomeAt(data.path());
        write(source.filePath("a.txt"), "new");
        write(source.filePath("b.txt"), "new");
        pack(dir.filePath("notes.zip"), source.path(), {"a.txt", "b.txt"});
        QDir(dir.path()).mkdir("notes");
        write(dir.filePath("notes/a.txt"), "old");
        FileOps ops;
        QSignalSpy clash(&ops, &FileOps::clashChanged), notice(&ops, &FileOps::notice);
        ops.extract({dir.filePath("notes.zip")});
        QVERIFY(clash.wait(5000));
        QTRY_VERIFY(ops.busy().isEmpty());

        QThreadPool *pool = QThreadPool::globalInstance();
        const int threads = pool->maxThreadCount();
        pool->setMaxThreadCount(1);
        std::atomic<bool> hold = true;
        pool->start([&] {
            while (hold)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        });
        ops.answerClash("replace", false);
        QCOMPARE(ops.busy(), QString("Extracting notes.zip…"));
        ops.cancel();
        hold = false;
        QTRY_VERIFY(ops.busy().isEmpty());
        pool->setMaxThreadCount(threads);
        QCOMPARE(notice.last().first().toString(), QString("Stopped extracting notes.zip; nothing was extracted."));
        QCOMPARE(everything(dir.path()), QStringList({"notes", "notes.zip"}));
        QCOMPARE(everything(dir.filePath("notes")), QStringList({"a.txt"}));
        QCOMPARE(contents(dir.filePath("notes/a.txt")), QByteArray("old"));
    }

    void extractRefusesWhatWouldLandOutside()
    {
        // bsdtar refuses ".." and links leading out, and an archive with
        // either is extracted not at all: nothing escapes, and nothing is
        // left half-made.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir outer;
        QDir(outer.path()).mkpath("dir");
        QDir(outer.path()).mkpath("target");
        const QString dir = outer.filePath("dir");
        write(outer.filePath("f"), "evil");
        const auto mtree = [&](const QString &archive, const QByteArray &spec) {
            write(outer.filePath("spec"), "#mtree\n" + spec);
            QProcess tar;
            tar.start("bsdtar", {"-cf", archive, "@" + outer.filePath("spec")});
            QVERIFY(tar.waitForFinished() && tar.exitCode() == 0);
        };
        const QByteArray f = QFile::encodeName(outer.filePath("f"));
        mtree(dir + "/dots.tar", "./ok.txt type=file contents=" + f + "\n../evil.txt type=file contents=" + f + "\n");
        mtree(dir + "/link.tar", "./l type=link link=" + QFile::encodeName(outer.filePath("target"))
                                     + "\n./l/evil.txt type=file contents=" + f + "\n");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.extract({dir + "/dots.tar"});
        QVERIFY(failed.wait(5000));
        QCOMPARE(failed.last().first().toString(), QString("Couldn't extract dots.tar: it would put files outside its folder."));
        QTRY_VERIFY(ops.busy().isEmpty());
        ops.extract({dir + "/link.tar"});
        QVERIFY(failed.wait(5000));
        QCOMPARE(failed.last().first().toString(), QString("Couldn't extract link.tar: it would put files outside its folder."));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(everything(outer.path()), QStringList({"dir", "f", "spec", "target"}));
        QCOMPARE(everything(dir), QStringList({"dots.tar", "link.tar"}));
        QCOMPARE(everything(outer.filePath("target")), QStringList());
    }

    void extractSaysWhenItCant()
    {
        // A password, or a damaged archive, is said as such.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir dir;
        write(dir.filePath("secret.txt"), "secret");
        QProcess tar;
        // AES, whose password check is two bytes: ZipCrypto's one byte let
        // Folio's stand-in password through once in 256 runs, and the
        // archive read as damaged.
        tar.start("bsdtar", {"--options", "zip:encryption=aes256", "--passphrase", "x", "-acf",
                             dir.filePath("locked.zip"), "-C", dir.path(), "secret.txt"});
        QVERIFY(tar.waitForFinished() && tar.exitCode() == 0);
        QFile::remove(dir.filePath("secret.txt"));
        write(dir.filePath("broken.zip"), QByteArray(300, 'x'));
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.extract({dir.filePath("locked.zip"), dir.filePath("broken.zip")});
        QVERIFY(failed.wait(5000));
        QCOMPARE(failed.first().first().toString(),
                 QString("Couldn't extract locked.zip: it's protected by a password. "
                         "Couldn't extract broken.zip: it's damaged, or isn't an archive Folio can read."));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(everything(dir.path()), QStringList({"broken.zip", "locked.zip"}));
    }

    void extractCancelLeavesNothing()
    {
        // Cancel stops bsdtar partway, and what it had made goes with it.
        // Reading the archive from a pipe keeps it partway for as long as
        // the test likes.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir dir, source;
        write(source.filePath("a.txt"), QByteArray(4096, 'a'));
        write(source.filePath("b.txt"), QByteArray(1 << 20, 'b'));
        pack(source.filePath("whole.tar"), source.path(), {"a.txt", "b.txt"});
        const QByteArray archive = contents(source.filePath("whole.tar"));
        const QByteArray pipe = QFile::encodeName(dir.filePath("slow.tar"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        FileOps ops;
        QSignalSpy notice(&ops, &FileOps::notice);
        ops.extract({dir.filePath("slow.tar")});
        int writer = -1;
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        // The first file whole, and some of the second: bsdtar reads ahead,
        // so it takes more than the first file to see it through.
        fcntl(writer, F_SETFL, 0);
        QCOMPARE(::write(writer, archive.constData(), 256 << 10), 256 << 10);
        QTRY_VERIFY(ops.busy().contains("1"));
        ops.cancel();
        close(writer);
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(notice.count(), 1);
        QCOMPARE(notice.first().first().toString(), QString("Stopped extracting slow.tar; nothing was extracted."));
        QCOMPARE(everything(dir.path()), QStringList({"slow.tar"}));
    }

    void undoAndRedoExtract()
    {
        // Undo sends what was extracted to the trash; redo brings it back.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir data, dir, source;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        write(source.filePath("a.txt"), "a");
        write(source.filePath("b.txt"), "b");
        pack(dir.filePath("notes.zip"), source.path(), {"a.txt", "b.txt"});
        FileOps ops;
        QSignalSpy done(&ops, &FileOps::done), notice(&ops, &FileOps::notice);
        ops.extract({dir.filePath("notes.zip")});
        QVERIFY(done.wait(5000));
        QCOMPARE(ops.undoName(), QString("Undo Extract"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(everything(dir.path()), QStringList({"notes.zip"}));
        QCOMPARE(contents(data.filePath("Trash/files/notes/a.txt")), QByteArray("a"));
        QCOMPARE(notice.last().first().toString(), QString("Undid extracting notes.zip."));
        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(dir.filePath("notes/b.txt")), QByteArray("b"));
        QCOMPARE(notice.last().first().toString(), QString("Redid extracting notes.zip."));
    }

    void extractKeepsAnArchiveOfDotsToItsFolder()
    {
        // "...tar" without its extension is "..": its items go in a folder
        // of its own, never into the folder above the archive's.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir dir, source;
        write(source.filePath("a.txt"), "a");
        write(source.filePath("b.txt"), "b");
        QDir(dir.path()).mkdir("sub");
        pack(dir.filePath("sub/...tar"), source.path(), {"a.txt", "b.txt"});
        FileOps ops;
        QSignalSpy done(&ops, &FileOps::done);
        ops.extract({dir.filePath("sub/...tar")});
        QVERIFY(done.wait(5000));
        QCOMPARE(everything(dir.path()), QStringList({"sub"}));
        QCOMPARE(everything(dir.filePath("sub")), QStringList({"...tar", "...tar contents"}));
        QCOMPARE(contents(dir.filePath("sub/...tar contents/b.txt")), QByteArray("b"));
    }

    void undoAndRedoAMergingExtract()
    {
        // Merged into a folder that's there, an extraction is undone like
        // any other: what it brought goes, and what it replaced is back.
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        QTemporaryDir data, dir, source;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        write(source.filePath("a.txt"), "new");
        write(source.filePath("b.txt"), "new");
        pack(dir.filePath("notes.zip"), source.path(), {"a.txt", "b.txt"});
        QDir(dir.path()).mkdir("notes");
        write(dir.filePath("notes/a.txt"), "old");
        FileOps ops;
        QSignalSpy clash(&ops, &FileOps::clashChanged), failed(&ops, &FileOps::failed);
        ops.extract({dir.filePath("notes.zip")});
        QVERIFY(clash.wait(5000));
        ops.answerClash("replace", false);
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(dir.filePath("notes/b.txt")), QByteArray("new"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(everything(dir.filePath("notes")), QStringList({"a.txt"}));
        QCOMPARE(contents(dir.filePath("notes/a.txt")), QByteArray("old"));
        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(dir.filePath("notes/a.txt")), QByteArray("new"));
        QCOMPARE(contents(dir.filePath("notes/b.txt")), QByteArray("new"));
    }

    void fileOpsCopyIsNeverOpenToOthersWhileCopying()
    {
        // A private file's copy is private from the start, not only once
        // it's all there. Copying a pipe keeps the copy partway.
        const mode_t mask = umask(022);
        const auto unmask = qScopeGuard([mask] { umask(mask); });
        QTemporaryDir from, to;
        const QByteArray pipe = QFile::encodeName(from.filePath("secret"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        FileOps::Job job;
        QString error;
        QFuture<bool> copied = QtConcurrent::run(
            [&] { return FileOps::copyRecursively(from.filePath("secret"), to.filePath("secret"), &error, false, &job); });
        int writer = -1;
        const auto finish = qScopeGuard([&] {
            if (writer >= 0)
                close(writer);
            copied.waitForFinished();
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        QCOMPARE(::write(writer, "partial", 7), 7);
        QTRY_VERIFY(job.bytes >= 7);
        QCOMPARE(QFileInfo(to.filePath("secret")).permissions() & (QFile::ReadGroup | QFile::ReadOther),
                 QFile::Permissions());
        close(std::exchange(writer, -1));
        QVERIFY(copied.result());
    }

    void undoACancelledMoveAcrossDrives()
    {
        // Stopped partway across drives, what moved is only where it went:
        // undo brings it back, and takes away the folder made for it.
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        QTemporaryDir data, from;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        QDir(from.path()).mkpath("box/sub");
        write(from.filePath("box/a.txt"), "a");
        write(from.filePath("box/sub/b.txt"), "b");
        write(from.filePath("box/z.txt"), "z");
        const QByteArray pipe = QFile::encodeName(from.filePath("box/pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.cut({from.filePath("box")});
        ops.paste(other->path());
        int writer = -1;
        const auto finish = qScopeGuard([&] {
            if (writer >= 0)
                close(writer);
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        ops.cancel();
        QCOMPARE(::write(writer, "x", 1), 1);
        close(std::exchange(writer, -1));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(other->filePath("box/a.txt")), QByteArray("a"));
        QVERIFY(!QFileInfo::exists(from.filePath("box/a.txt")));
        QCOMPARE(ops.undoName(), QString("Undo Move"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(from.filePath("box/a.txt")), QByteArray("a"));
        QCOMPARE(contents(from.filePath("box/sub/b.txt")), QByteArray("b"));
        QCOMPARE(contents(from.filePath("box/z.txt")), QByteArray("z"));
        QVERIFY(!QFileInfo::exists(other->filePath("box")));
        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(other->filePath("box/a.txt")), QByteArray("a"));
        QVERIFY(!QFileInfo::exists(from.filePath("box/a.txt")));
    }

    void undoAMoveAcrossDrivesWhoseOriginalsStayed()
    {
        // A folder that can be read but not changed is copied, its files
        // staying where they are. Undo sends those copies to the trash, so
        // the folders made for them can go too.
        if (geteuid() == 0)
            QSKIP("Root can change every folder.");
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        // The trash is on the drive the copies are on, as a USB stick's is.
        QTemporaryDir from;
        const auto restore = dataHomeAt(other->filePath(".data"));
        FileOps::forgetHistory();
        QDir(from.path()).mkpath("box/locked");
        write(from.filePath("box/a.txt"), "a");
        write(from.filePath("box/locked/f.txt"), "f");
        QVERIFY(QFile::setPermissions(from.filePath("box/locked"), QFile::ReadOwner | QFile::ExeOwner));
        const auto unlock = qScopeGuard([&] {
            QFile::setPermissions(from.filePath("box/locked"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        });
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.cut({from.filePath("box")});
        ops.paste(other->path());
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 1);
        QCOMPARE(contents(other->filePath("box/locked/f.txt")), QByteArray("f"));
        QCOMPARE(contents(from.filePath("box/locked/f.txt")), QByteArray("f"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 1);
        QCOMPARE(contents(from.filePath("box/a.txt")), QByteArray("a"));
        QCOMPARE(contents(from.filePath("box/locked/f.txt")), QByteArray("f"));
        QVERIFY(!QFileInfo::exists(other->filePath("box")));
        QCOMPARE(contents(other->filePath(".data/Trash/files/f.txt")), QByteArray("f"));
    }

    void undoStoppedAcrossDrivesCanBeDoneAgain()
    {
        // An undo stopped partway across drives has brought some back: the
        // next undo still brings back the rest.
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        QTemporaryDir data, from;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        QDir(from.path()).mkpath("box/sub");
        write(from.filePath("box/a.txt"), "a");
        write(from.filePath("box/sub/b.txt"), "b");
        write(from.filePath("box/z.txt"), "z");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.cut({from.filePath("box")});
        ops.paste(other->path());
        QTRY_VERIFY(ops.busy().isEmpty());
        const QByteArray pipe = QFile::encodeName(other->filePath("box/pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        ops.undo();
        int writer = -1;
        const auto finish = qScopeGuard([&] {
            if (writer >= 0)
                close(writer);
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        ops.cancel();
        QCOMPARE(::write(writer, "x", 1), 1);
        close(std::exchange(writer, -1));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(from.filePath("box/a.txt")), QByteArray("a"));
        QCOMPARE(contents(other->filePath("box/z.txt")), QByteArray("z"));
        QVERIFY(QFile::remove(other->filePath("box/pipe")));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(from.filePath("box/a.txt")), QByteArray("a"));
        QCOMPARE(contents(from.filePath("box/sub/b.txt")), QByteArray("b"));
        QCOMPARE(contents(from.filePath("box/z.txt")), QByteArray("z"));
        QVERIFY(!QFileInfo::exists(other->filePath("box")));
        QCOMPARE(ops.undoName(), QString());
        ops.redo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(other->filePath("box/a.txt")), QByteArray("a"));
        QVERIFY(!QFileInfo::exists(from.filePath("box")));
    }

    void undoStoppedAcrossDrivesFollowsWhatItMovesTwice()
    {
        // Undone again after a stop, what came back goes out and back in
        // once more, made again twice in one go: the rename before it
        // follows it to the last.
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        QTemporaryDir data, from;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        QDir(from.path()).mkdir("box");
        write(from.filePath("box/a.txt"), "a");
        write(from.filePath("box/z.txt"), "z");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        QCOMPARE(ops.rename(from.filePath("box/a.txt"), "b.txt"), QString());
        ops.cut({from.filePath("box")});
        ops.paste(other->path());
        QTRY_VERIFY(ops.busy().isEmpty());
        const QByteArray pipe = QFile::encodeName(other->filePath("box/pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        ops.undo();
        int writer = -1;
        const auto finish = qScopeGuard([&] {
            if (writer >= 0)
                close(writer);
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
        ops.cancel();
        QCOMPARE(::write(writer, "x", 1), 1);
        close(std::exchange(writer, -1));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(from.filePath("box/b.txt")), QByteArray("a"));
        QVERIFY(QFile::remove(other->filePath("box/pipe")));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(from.filePath("box/b.txt")), QByteArray("a"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(from.filePath("box/a.txt")), QByteArray("a"));
    }

    void undoAReplacingMoveThatCouldntRemoveItsOriginal()
    {
        // Cut from a folder that can't be changed, the file is copied but
        // stays: undo takes the copy away and brings back what it replaced.
        if (geteuid() == 0)
            QSKIP("Root can change every folder.");
        QTemporaryDir data, from, to;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        write(from.filePath("a.txt"), "new");
        write(to.filePath("a.txt"), "old");
        QVERIFY(QFile::setPermissions(from.path(), QFile::ReadOwner | QFile::ExeOwner));
        const auto unlock = qScopeGuard([&] {
            QFile::setPermissions(from.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        });
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.cut({from.filePath("a.txt")});
        ops.paste(to.path());
        ops.answerClash("replace", false);
        QTRY_COMPARE(failed.count(), 1);
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(to.filePath("a.txt")), QByteArray("new"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 1);
        QCOMPARE(contents(to.filePath("a.txt")), QByteArray("old"));
        QCOMPARE(contents(from.filePath("a.txt")), QByteArray("new"));
    }

    void undoFollowsAFolderMadeAgain()
    {
        // Undoing a merge makes the folder it removed again, under another
        // inode; the rename before it is still undone.
        QTemporaryDir data, from, to;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        QDir(from.path()).mkdir("photos");
        QDir(to.path()).mkdir("album");
        write(from.filePath("photos/a.jpg"), "a");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        QCOMPARE(ops.rename(from.filePath("photos"), "album"), QString());
        ops.cut({from.filePath("album")});
        ops.paste(to.path());
        ops.answerClash("replace", false);
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(!QFileInfo::exists(from.filePath("album")));
        for (int i = 0; i < 2; ++i) {
            ops.undo();
            QTRY_VERIFY(ops.busy().isEmpty());
        }
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(from.filePath("photos/a.jpg")), QByteArray("a"));
        for (int i = 0; i < 2; ++i) {
            ops.redo();
            QTRY_VERIFY(ops.busy().isEmpty());
        }
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(to.filePath("album/a.jpg")), QByteArray("a"));
    }

    void undoFollowsAMoveAcrossDrives()
    {
        // Moved across drives and back, a file is made again each time,
        // under another inode; what was done to it before is still undone.
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");
        QTemporaryDir data, dir;
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();
        QDir(dir.path()).mkdir("box");
        write(dir.filePath("box/a.txt"), "a");
        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        QCOMPARE(ops.rename(dir.filePath("box/a.txt"), "b.txt"), QString());
        ops.cut({dir.filePath("box")});
        ops.paste(other->path());
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(contents(other->filePath("box/b.txt")), QByteArray("a"));
        for (int i = 0; i < 2; ++i) {
            ops.undo();
            QTRY_VERIFY(ops.busy().isEmpty());
        }
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(dir.filePath("box/a.txt")), QByteArray("a"));
        for (int i = 0; i < 2; ++i) {
            ops.redo();
            QTRY_VERIFY(ops.busy().isEmpty());
        }
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(other->filePath("box/b.txt")), QByteArray("a"));
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        ops.undo();
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(contents(dir.filePath("box/a.txt")), QByteArray("a"));
    }

    void trashFindsWhatItJustTrashed()
    {
        // Trashed twice in one second from one place, the two tie on their
        // time: the one just trashed is the one that wasn't there before.
        QTemporaryDir data;
        const auto restore = dataHomeAt(data.path());
        const QString trash = data.filePath("Trash");
        QDir().mkpath(trash + "/files");
        QDir().mkpath(trash + "/info");
        const QString original = data.filePath("docs/a.txt");
        const QByteArray note = "[Trash Info]\nPath=" + QUrl::toPercentEncoding(original, "/")
                                + "\nDeletionDate=2026-11-10T12:00:00\n";
        write(trash + "/files/a.txt.2", "first");
        write(trash + "/info/a.txt.2.trashinfo", note);
        const QStringList before = FileOps::trashedFrom(original);
        QCOMPARE(before, QStringList({trash + "/files/a.txt.2"}));
        write(trash + "/files/a.txt.3", "second");
        write(trash + "/info/a.txt.3.trashinfo", note);
        QCOMPARE(FileOps::trashedSince(original, before), trash + "/files/a.txt.3");
    }

    void kindsFromMimeTypes()
    {
        QCOMPARE(FolderModel::kindForMime("application/pdf"), QString("pdf"));
        QCOMPARE(FolderModel::kindForMime("video/mp4"), QString("video"));
        QCOMPARE(FolderModel::kindForMime("audio/mp4"), QString("audio"));
        // Archives (without ISO disc images, JAR/webarchive, or static libs).
        for (const char *mime : {"application/zip", "application/x-tar", "application/x-compressed-tar",
                                 "application/x-xz-compressed-tar", "application/x-bzip2-compressed-tar",
                                 "application/x-zstd-compressed-tar", "application/x-7z-compressed",
                                 "application/vnd.rar", "application/gzip", "application/x-xz",
                                 "application/x-bzip2", "application/zstd", "application/x-lz4",
                                 "application/vnd.ms-cab-compressed", "application/x-cpio"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("archive"));
        for (const char *mime : {"application/java-archive", "application/x-webarchive", "application/x-archive"})
            QVERIFY(FolderModel::kindForMime(mime) != QString("archive"));
        // Optical discs and disk images.
        for (const char *mime : {"application/x-iso9660-image", "application/x-cd-image",
                                 "application/x-raw-disk-image", "application/vnd.efi.img",
                                 "application/vnd.efi.iso", "application/x-apple-diskimage",
                                 "application/x-qemu-disk", "application/x-vmdk-disk",
                                 "application/x-vhdx-disk", "application/x-vhd-disk",
                                 "application/x-nrg", "application/x-cue"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("disc"));
        // Source code, scripts, markup and structured config/data.
        for (const char *mime : {"text/x-python", "text/x-c++src", "text/x-csrc", "text/x-chdr",
                                 "text/rust", "text/javascript", "application/typescript",
                                 "application/x-ruby", "text/x-go", "text/x-shellscript",
                                 "application/x-shellscript", "application/json", "application/toml",
                                 "application/yaml", "application/x-yaml", "application/xml",
                                 "text/html", "text/css", "text/x-qml", "text/x-java", "text/x-lua",
                                 "application/x-php", "application/sql", "text/x-cmake", "text/x-nix",
                                 "application/javascript"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("code"));
        // Plain text and prose stay text.
        for (const char *mime : {"text/plain", "text/markdown", "text/x-log", "text/x-readme", "text/x-rst"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("text"));
        // Spreadsheets, presentations and rich documents.
        for (const char *mime : {"text/csv", "text/tab-separated-values",
                                 "application/vnd.oasis.opendocument.spreadsheet",
                                 "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet",
                                 "application/vnd.ms-excel", "application/vnd.apple.numbers",
                                 "application/x-gnumeric"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("spreadsheet"));
        for (const char *mime : {"application/vnd.oasis.opendocument.presentation",
                                 "application/vnd.openxmlformats-officedocument.presentationml.presentation",
                                 "application/vnd.ms-powerpoint", "application/vnd.apple.keynote"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("presentation"));
        for (const char *mime : {"application/vnd.oasis.opendocument.text",
                                 "application/vnd.openxmlformats-officedocument.wordprocessingml.document",
                                 "application/msword", "application/rtf", "application/epub+zip"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("document"));
        // Fonts, databases, packages and binaries.
        for (const char *mime : {"font/ttf", "font/otf", "font/woff", "font/woff2",
                                 "application/font-woff", "application/x-font-bdf",
                                 "application/x-font-pcf", "application/vnd.ms-fontobject"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("font"));
        for (const char *mime : {"application/vnd.sqlite3", "application/x-sqlite3",
                                 "application/x-sqlite2", "application/vnd.ms-access",
                                 "application/x-msaccess", "application/x-dbf"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("database"));
        for (const char *mime : {"application/vnd.debian.binary-package", "application/x-rpm",
                                 "application/vnd.appimage", "application/x-iso9660-appimage",
                                 "application/vnd.flatpak", "application/vnd.flatpak.ref",
                                 "application/vnd.android.package-archive", "application/x-msi",
                                 "application/vnd.snap"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("package"));
        for (const char *mime : {"application/x-executable", "application/x-pie-executable",
                                 "application/x-sharedlib", "application/x-ms-dos-executable",
                                 "application/vnd.microsoft.portable-executable",
                                 "application/x-mach-binary"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("executable"));
        // Binary text/x-* and +xml formats that do not inherit text/plain must stay "other".
        for (const char *mime : {"text/x-devicetree-binary", "text/x-gcode-gx",
                                 "application/vnd.ms-visio.drawing.main+xml"})
            QCOMPARE(FolderModel::kindForMime(mime), QString("other"));
        // Extension fallback when shared-mime-info returns octet-stream.
        QCOMPARE(FolderModel::kindForMime("application/octet-stream", "zig"), QString("code"));
        QCOMPARE(FolderModel::kindForMime("application/octet-stream", "sqlite"), QString("database"));
        QCOMPARE(FolderModel::kindForMime("application/octet-stream", "db"), QString("database"));
        QCOMPARE(FolderModel::kindForMime("application/octet-stream"), QString("other"));

        // End-to-end filename classification through FolderModel::entryFor.
        QTemporaryDir dir;
        const QMimeDatabase mimes;
        const QList<QPair<QString, QString>> files{
            {"bundle.zip", "archive"},     {"backup.tar.gz", "archive"}, {"ubuntu.iso", "disc"},
            {"raspios.img", "disc"},       {"script.py", "code"},        {"main.cpp", "code"},
            {"config.json", "code"},       {"main.zig", "code"},         {"table.csv", "spreadsheet"},
            {"budget.xlsx", "spreadsheet"},{"deck.pptx", "presentation"},{"essay.docx", "document"},
            {"mono.ttf", "font"},          {"app.sqlite3", "database"},  {"pkg.deb", "package"},
            {"tool.AppImage", "package"},  {"notes.txt", "text"},        {"readme.md", "text"},
        };
        for (const auto &[name, expected] : files) {
            write(dir.filePath(name), "x");
            const auto entry = FolderModel::entryFor(QFileInfo(dir.filePath(name)), mimes);
            QCOMPARE(entry.kind, expected);
        }
    }

    void backendKeepsHistoryAndCrumbs()
    {
        QTemporaryDir home;
        QDir(home.path()).mkpath("Pictures/Trip");
        Backend backend(home.path());
        backend.navigate(home.path());
        backend.navigate(home.filePath("Pictures/Trip"));
        QCOMPARE(backend.title(), QString("Trip"));
        const auto crumbs = backend.crumbs();
        QCOMPARE(crumbs.size(), 3);
        QCOMPARE(crumbs.first().toMap().value("name").toString(), QString("~"));

        backend.goUp();
        QCOMPARE(backend.path(), home.filePath("Pictures"));
        // Coming back up selects the folder we left.
        QCOMPARE(backend.takeSelection(), QString("Trip"));
        backend.back();
        QCOMPARE(backend.path(), home.filePath("Pictures/Trip"));
        QVERIFY(backend.canForward());
    }

    void backendStaysPutWhenTheHistoryIsGone()
    {
        QTemporaryDir home;
        QDir(home.path()).mkpath("Old");
        QDir(home.path()).mkpath("New");
        Backend backend(home.path());
        backend.navigate(home.filePath("Old"));
        backend.navigate(home.filePath("New"));
        QDir(home.filePath("Old")).removeRecursively();

        // Going back to a folder that's gone says so and leaves the history
        // on the folder shown, with what it was to select next untouched.
        backend.expectSelection("pasted.txt");
        backend.back();
        QCOMPARE(backend.path(), home.filePath("New"));
        QVERIFY(!backend.message().isEmpty());
        QVERIFY(backend.canBack());
        QVERIFY(!backend.canForward());
        QCOMPARE(backend.takeSelection(), QString("pasted.txt"));

        QDir(home.path()).mkpath("Old");
        backend.back();
        QCOMPARE(backend.path(), home.filePath("Old"));
        QVERIFY(backend.message().isEmpty());
        QDir(home.filePath("New")).removeRecursively();
        backend.forward();
        QCOMPARE(backend.path(), home.filePath("Old"));
        QVERIFY(!backend.message().isEmpty());
        QVERIFY(!backend.canBack());
        QVERIFY(backend.canForward());
    }

    void backendClearsErrorBannerWhenNavigating()
    {
        QTemporaryDir home;
        QDir(home.path()).mkpath("Work/Deep");
        QDir(home.path()).mkpath("Other");
        write(home.filePath("Work/note.txt"), "hello");
        Backend backend(home.path());
        backend.navigate(home.filePath("Work/Deep"));

        // Navigating away clears an error banner from the previous folder,
        // while leaving a timed notice alone.
        backend.showNotice("Moved to Trash.");
        backend.showMessage("Couldn't open broken.pdf.");
        QVERIFY(!backend.message().isEmpty());
        backend.goUp();
        QCOMPARE(backend.path(), home.filePath("Work"));
        QVERIFY(backend.message().isEmpty());
        QCOMPARE(backend.notice(), QString("Moved to Trash."));

        // Back and forward clear stale errors too.
        backend.showMessage("Couldn't open note.txt.");
        backend.back();
        QCOMPARE(backend.path(), home.filePath("Work/Deep"));
        QVERIFY(backend.message().isEmpty());

        backend.showMessage("Couldn't open photo.png.");
        backend.forward();
        QCOMPARE(backend.path(), home.filePath("Work"));
        QVERIFY(backend.message().isEmpty());

        // A failed navigation keeps its own error message; moving on via
        // navigate(), or re-entering the current folder / revealing a file
        // in it, clears it.
        QVERIFY(!backend.goTyped(home.filePath("Missing")));
        QVERIFY(!backend.message().isEmpty());
        backend.navigate(home.filePath("Other"));
        QCOMPARE(backend.path(), home.filePath("Other"));
        QVERIFY(backend.message().isEmpty());

        backend.navigate(home.filePath("Missing"));
        QCOMPARE(backend.path(), home.filePath("Other"));
        QVERIFY(!backend.message().isEmpty());
        backend.navigate(home.filePath("Other"));
        QVERIFY(backend.message().isEmpty());

        backend.navigate(home.filePath("Work"));
        QVERIFY(!backend.goTyped(home.filePath("Missing")));
        QVERIFY(!backend.message().isEmpty());
        QVERIFY(backend.goTyped(home.filePath("Work/note.txt")));
        QVERIFY(backend.message().isEmpty());
    }

    void backendCompletesTypedPaths()
    {
        QTemporaryDir home;
        for (const char *dir : {"Work/folio", "Work/forge", "Documents", ".config"})
            QDir(home.path()).mkpath(dir);
        const QString h = home.path();
        QCOMPARE(Backend::expandTyped("~/Work", h, h), h + "/Work");
        QCOMPARE(Backend::expandTyped("Work/folio", h, h), h + "/Work/folio");
        QCOMPARE(Backend::expandTyped("/etc", h, h), QString("/etc"));
        QCOMPARE(Backend::expandTyped("Work", h, "recent:"), h + "/Work");
        QCOMPARE(Backend::complete("~/Doc", h, h), QString("~/Documents/"));
        QCOMPARE(Backend::complete("~/Work/fo", h, h), QString("~/Work/fo"));   // folio or forge
        QCOMPARE(Backend::complete("~/Work/fol", h, h), QString("~/Work/folio/"));
        QCOMPARE(Backend::complete("~/.co", h, h), QString("~/.config/"));
        QCOMPARE(Backend::complete("~/c", h, h), QString("~/c"));               // hidden stays hidden
        QCOMPARE(Backend::complete("Wo", h, h), QString("Work/"));
        QCOMPARE(Backend::complete("Wo", h, "recent:"), QString("Work/"));
    }

    void backendKeepsTheWorkingDirectoryOnItsFolder()
    {
        const QString before = QDir::currentPath();
        const auto restore = qScopeGuard([before] { QDir::setCurrent(before); });
        QTemporaryDir home;
        QDir(home.path()).mkpath("Work");
        const QString work = QFileInfo(home.filePath("Work")).canonicalFilePath();
        Backend kept(home.path()), other(home.path());
        kept.navigate(work);
        QCOMPARE(QDir::currentPath(), before);   // Not until it's asked to.

        kept.keepWorkingDirectory();
        QCOMPARE(QDir::currentPath(), work);
        kept.navigate(home.path());
        QCOMPARE(QDir::currentPath(), QFileInfo(home.path()).canonicalFilePath());
        kept.navigate(work);
        // A view isn't a folder to work in: it stays where it was.
        kept.navigate(FolderModel::recentPath());
        QCOMPARE(QDir::currentPath(), work);
        // Only the pane used last moves it, until another one takes it.
        other.navigate(home.path());
        QCOMPARE(QDir::currentPath(), work);
        other.keepWorkingDirectory();
        QCOMPARE(QDir::currentPath(), QFileInfo(home.path()).canonicalFilePath());
        kept.navigate(work);
        QCOMPARE(QDir::currentPath(), QFileInfo(home.path()).canonicalFilePath());
    }

    void backendShowItemSelectsTheFile()
    {
        QTemporaryDir home;
        write(home.filePath("report.pdf"), "x");
        Backend backend(home.path());
        // As QML calls it, through the meta-object system.
        QVERIFY(QMetaObject::invokeMethod(&backend, "showItem", Q_ARG(QString, home.filePath("report.pdf"))));
        QCOMPARE(backend.path(), home.path());
        QCOMPARE(backend.takeSelection(), QString("report.pdf"));
    }

    void folderModelListsWhileOtherWorkIsStuck()
    {
        // Every thread of the global pool busy, and seven listings hung on dead mounts.
        QTemporaryDir dir;
        write(dir.filePath("a.txt"), "x");
        QThreadPool *pool = QThreadPool::globalInstance();
        pool->waitForDone();
        FolderModel::listingPool().waitForDone();
        std::atomic<bool> hold = true;
        const auto stuck = [&] {
            while (hold)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };
        for (int i = 0; i < pool->maxThreadCount(); ++i)
            pool->start(stuck);
        for (int i = 0; i < 7; ++i)
            FolderModel::listingPool().start(stuck);
        const auto release = qScopeGuard([&] {
            hold = false;
            pool->waitForDone();
            FolderModel::listingPool().waitForDone();
        });
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 1);
    }

    void fileManager1CanStartFolioOnTheFirstRequest()
    {
        // "Show in folder" must work before Folio is already running too:
        // D-Bus starts it and holds ShowItems until it owns the service name.
        const QString path = sourceFolder() + "/../share/org.freedesktop.FileManager1.service";
        QVERIFY2(QFileInfo::exists(path), qPrintable(path + " is missing"));
        const QSettings service(path, QSettings::IniFormat);
        QCOMPARE(service.value("D-BUS Service/Name").toString(), QString("org.freedesktop.FileManager1"));
        QCOMPARE(service.value("D-BUS Service/Exec").toString(), QString("/usr/bin/folio"));
    }

    void backendReadsDetailsOffTheUiThread()
    {
        // A picture's size and a text's opening lines are read in the
        // background: on a slow mount, reading them as the selection moves
        // would hold up the window.
        QTemporaryDir dir;
        const QString photo = dir.filePath("photo.png"), notes = dir.filePath("notes.txt");
        QVERIFY(QImage(40, 30, QImage::Format_RGB32).save(photo));
        write(notes, "hello");
        Backend backend(dir.path());
        backend.describe({{"path", photo}, {"kind", "image"}, {"mime", "image/png"}});
        QVERIFY(backend.details().isEmpty());
        QTRY_COMPARE(backend.details().value("width").toInt(), 40);
        QCOMPARE(backend.details().value("height").toInt(), 30);

        // The next item starts with nothing, and what was read for one left
        // behind is dropped.
        backend.describe({{"path", photo}, {"kind", "image"}, {"mime", "image/png"}});
        backend.describe({{"path", notes}, {"kind", "text"}, {"mime", "text/plain"}});
        QVERIFY(!backend.details().contains("width"));
        QTRY_COMPARE(backend.details().value("text").toString(), QString("hello"));
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
        QVERIFY(!backend.details().contains("width"));

        // A picture replaced by a folder of the same name doesn't keep the
        // picture's size.
        backend.describe({{"path", photo}, {"kind", "image"}, {"mime", "image/png"}});
        QTRY_VERIFY(backend.details().contains("width"));
        backend.describe({{"path", photo}, {"kind", "folder"}, {"mime", "inode/directory"}});
        QVERIFY(!backend.details().contains("width"));
    }

    void detailsNameAFileByWhatItHoldsWhenItsNameSaysNothing()
    {
        // The details pane names a PDF whose name gives no type as a PDF, from a reading made off the UI thread.
        QTemporaryDir dir;
        const QString pdf = dir.filePath("report.download"), claimed = dir.filePath("report.zip");
        write(pdf, "%PDF-1.4\n1 0 obj\n");
        write(claimed, "%PDF-1.4\n1 0 obj\n");
        const QMimeDatabase types;
        const QString unnamed = "application/octet-stream";
        const QString pdfName = types.mimeTypeForName("application/pdf").comment();
        QVERIFY(!pdfName.isEmpty() && pdfName != types.mimeTypeForName(unnamed).comment());
        Backend backend(dir.path());
        backend.describe({{"path", pdf}, {"kind", "other"}, {"mime", unnamed}});
        QVERIFY(backend.details().isEmpty());
        QTRY_COMPARE(backend.details().value("mime").toString(), QString("application/pdf"));
        QCOMPARE(backend.details().value("path").toString(), pdf);
        // A name that said a type is believed: the file isn't read for one, alone or with its text.
        backend.describe({{"path", claimed}, {"kind", "archive"}, {"mime", "application/zip"}});
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
        QVERIFY(!backend.details().contains("mime"));
        write(dir.filePath("notes.txt"), "hello");
        backend.describe({{"path", dir.filePath("notes.txt")}, {"kind", "text"}, {"mime", "text/plain"}});
        QTRY_COMPARE(backend.details().value("text").toString(), QString("hello"));
        QVERIFY(!backend.details().contains("mime"));

        Theme theme(dir.filePath("theme"));
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        engine.rootContext()->setContextProperty("places", QVariantMap{{"devices", QVariantList()}, {"home", dir.path()}});
        engine.rootContext()->setContextProperty("backend", &backend);
        QQmlComponent component(&engine);
        component.setData("import QtQuick\n"
                          "PreviewPane {\n"
                          "    width: 320; height: 640\n"
                          "    folderPane: QtObject {\n"
                          "        property var current: ({})\n"
                          "        property bool inTrash: false\n"
                          "        property var paneBackend: ({path: ''})\n"
                          "        property var paneFileOps: ({appsFor: path => [], defaultAppName: mime => mime === 'application/pdf' ? 'Reader' : ''})\n"
                          "    }\n"
                          "    function all(item) { return Array.from(item.children).reduce((found, child) => found.concat(all(child)), [item]) }\n"
                          "    function said() { return all(this).filter(item => item.text !== undefined && item.visible).map(item => item.text).join('\\n') }\n"
                          "}\n",
                          QUrl::fromLocalFile(sourceFolder() + "/PreviewPaneTypeTest.qml"));
        std::unique_ptr<QObject> pane(component.create());
        QVERIFY2(pane, qPrintable(component.errorString()));
        const auto said = [&] {
            QVariant result;
            QMetaObject::invokeMethod(pane.get(), "said", Q_RETURN_ARG(QVariant, result));
            return result.toString();
        };
        const auto select = [&](const QString &path, const QString &kind, const QString &mime) {
            pane->property("folderPane").value<QObject *>()->setProperty(
                "current", QVariantMap{{"path", path}, {"name", QFileInfo(path).fileName()}, {"isDir", false}, {"kind", kind},
                                       {"mime", mime}, {"size", QFileInfo(path).size()}, {"modified", QFileInfo(path).lastModified()}});
        };
        // The type's name and the app its button names both follow the reading.
        select(pdf, "other", unnamed);
        QTRY_VERIFY2(said().contains(pdfName), qPrintable(said()));
        QVERIFY2(said().contains("Open with Reader"), qPrintable(said()));
        // The next item is never named by the reading made for the last one, also before its own is asked for.
        select(claimed, "archive", "application/zip");
        QCOMPARE(backend.details().value("mime").toString(), QString("application/pdf"));
        QVERIFY2(!said().contains(pdfName) && !said().contains("Reader"), qPrintable(said()));
        QTRY_VERIFY2(said().contains(types.mimeTypeForName("application/zip").comment()), qPrintable(said()));
        QVERIFY2(!said().contains(pdfName) && !said().contains("Reader"), qPrintable(said()));
    }

    void backendShowsWhoMayReadWriteAndRun()
    {
        // Any file or folder's permissions, as ls writes them, read with
        // the rest of the details.
        QTemporaryDir dir;
        const QString report = dir.filePath("report.pdf"), tools = dir.filePath("tools");
        write(report, "x");
        QVERIFY(QDir().mkdir(tools));
        QCOMPARE(::chmod(QFile::encodeName(report).constData(), 0640), 0);
        QCOMPARE(::chmod(QFile::encodeName(tools).constData(), 01755), 0);
        Backend backend(dir.path());
        backend.describe({{"path", report}, {"kind", "pdf"}, {"mime", "application/pdf"}});
        QTRY_COMPARE(backend.details().value("permissions").toString(), QString("rw-r-----"));
        backend.describe({{"path", tools}, {"kind", "folder"}, {"mime", "inode/directory"}});
        QTRY_COMPARE(backend.details().value("permissions").toString(), QString("rwxr-xr-t"));
    }

    void backendReadsTrashNotesOffTheUiThread()
    {
        // Finding a trashed item's note looks over every mounted drive, so
        // it's read with the rest of the details.
        QTemporaryDir home;
        const auto restore = dataHomeAt(home.path());
        QDir().mkpath(home.filePath("Trash/files"));
        QDir().mkpath(home.filePath("Trash/info"));
        write(home.filePath("Trash/files/old.pdf"), "x");
        write(home.filePath("Trash/info/old.pdf.trashinfo"),
              "[Trash Info]\nPath=" + home.filePath("Docs/old.pdf").toUtf8() + "\nDeletionDate=2026-11-10T12:00:00\n");
        Backend backend(home.path());
        backend.describe({{"path", home.filePath("Trash/files/old.pdf")}, {"kind", "pdf"}, {"mime", "application/pdf"}}, true);
        QVERIFY(!backend.details().contains("origin"));
        QTRY_COMPARE(backend.details().value("origin").toString(), home.filePath("Docs/old.pdf"));
        QCOMPARE(backend.details().value("deleted").toDateTime(), QDateTime(QDate(2026, 11, 10), QTime(12, 0)));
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

    void trashFollowsXdgDataHome()
    {
        // g_file_trash puts things in $XDG_DATA_HOME/Trash, wherever that
        // is, so the sidebar's Trash opens there and is called "Trash".
        QTemporaryDir home, data;
        const auto restore = dataHomeAt(data.path());
        const QString trash = data.filePath("Trash/files");
        Places places(home.path());
        QCOMPARE(places.views().last().toMap().value("path").toString(), trash);
        Backend backend(home.path());
        backend.navigate(trash);
        QCOMPARE(backend.path(), trash);
        QCOMPARE(backend.title(), QString("Trash"));
    }

    void placesLeaveOutRecentsWhenTurnedOff()
    {
        // `recents=false` under [sidebar] in folio.conf takes Recents out of
        // the sidebar; the next refresh notices, without a restart.
        QTemporaryDir home;
        auto paths = [](const Places &p) {
            QStringList list;
            for (const auto &v : p.views()) list << v.toMap().value("path").toString();
            return list;
        };
        Places places(home.path());
        QVERIFY(paths(places).contains(FolderModel::recentPath()));

        const QString conf = home.filePath(".config/folio/folio.conf");
        QDir().mkpath(QFileInfo(conf).absolutePath());
        write(conf, "[General]\nviewMode=list\n\n[sidebar]\nrecents=false\n");
        QSignalSpy changed(&places, &Places::changed);
        places.refresh();
        QCOMPARE(changed.count(), 1);
        QVERIFY(!paths(places).contains(FolderModel::recentPath()));
        QCOMPARE(places.views().size(), 1);

        write(conf, "[sidebar]\nrecents=true\n");
        places.refresh();
        QVERIFY(paths(places).contains(FolderModel::recentPath()));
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

    void mountsAreFoundWhereGvfsPutsThem()
    {
        // GVfs names an SFTP mount by the URL's parts, in key order.
        QCOMPARE(Mounter::folderFor("sftp://studio.example.ts.net/"), Mounter::root() + "/sftp:host=studio.example.ts.net");
        QCOMPARE(Mounter::folderFor("sftp://me@nas:2222/srv"), Mounter::root() + "/sftp:host=nas,port=2222,user=me");
        QCOMPARE(Mounter::folderFor("smb://nas/share"), QString());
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

    void fileMenuDrawsNoLinesTogetherInTheTrash()
    {
        QTemporaryDir data, home;
        const auto restore = dataHomeAt(data.path());
        QVERIFY(QDir().mkpath(data.filePath("Trash/files/folder")));
        QVERIFY(QDir().mkpath(data.filePath("Trash/info")));
        write(data.filePath("Trash/files/notes.txt"), "x");
        Plugins plugins("en", {}, home.filePath("folio.conf"));
        Backend backend(home.path());
        backend.setPlugins(&plugins);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        Places places(home.path());
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        QQmlComponent component(&engine);
        // What shows, with a line as "-".
        component.setData("import QtQuick\n"
                          "Window {\n"
                          "    width: 800; height: 600; visible: true\n"
                          "    FileMenu { id: menu }\n"
                          "    function entries(target, folder) {\n"
                          "        menu.show(target, folder)\n"
                          "        const shown = []\n"
                          "        for (let i = 0; i < menu.count; ++i) {\n"
                          "            const entry = menu.itemAt(i)\n"
                          "            if (entry && entry.visible) shown.push(entry.text || (entry.subMenu ? entry.subMenu.title : '-'))\n"
                          "        }\n"
                          "        menu.close()\n"
                          "        return shown.join(' ')\n"
                          "    }\n"
                          "}\n",
                          QUrl::fromLocalFile(sourceFolder() + "/FileMenuTest.qml"));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        const QString trash = data.filePath("Trash/files");
        const auto entries = [&](const QString &name, bool isDir) {
            QVariant shown;
            const QVariant target = QVariantMap{{"path", trash + "/" + name}, {"name", name}, {"isDir", isDir}};
            QMetaObject::invokeMethod(window.get(), "entries", Q_RETURN_ARG(QVariant, shown),
                                      Q_ARG(QVariant, target), Q_ARG(QVariant, trash));
            return shown.toString();
        };
        // A file and a folder in the trash: one line before Delete…, and no terminal.
        for (const auto &[name, isDir] : {std::pair{QString("notes.txt"), false}, std::pair{QString("folder"), true}}) {
            const QString shown = entries(name, isDir);
            QVERIFY2(shown.endsWith("Copy Path - Delete…") && !shown.contains("- -"), qPrintable(shown));
            QVERIFY2(!shown.contains("Open Terminal Here"), qPrintable(shown));
        }
    }

    void fileMenuPutsPluginActionsBeforeShare()
    {
        QTemporaryDir home, folder;
        write(home.filePath("notes.txt"), "x");
        write(home.filePath("photo.png"), "x");
        writePlugin(folder.path(), "git", R"({"folio": 1, "actions": [
            {"id": "link", "label": "Copy Git Link", "types": ["text/plain"], "command": ["true"]},
            {"id": "mail", "label": "Mail", "menu": "share", "command": ["true"]}]})");
        writePlugin(folder.path(), "hosts", R"({"folio": 1, "poll": {"command": ["./poll"], "every": 86400},
            "actions": [{"id": "copy", "label": "Copy To", "to": "items", "command": ["true"]}]})",
                    {{"poll", "#!/bin/sh\necho '{\"items\": [{\"id\": \"nas\", \"name\": \"nas\"}]}'\n"}});
        Plugins plugins("en", {folder.path()}, home.filePath("folio.conf"));
        QTRY_COMPARE(plugins.actionsFor({home.filePath("notes.txt")}).size(), 3);
        Backend backend(home.path());
        backend.setPlugins(&plugins);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        QQmlComponent component(&engine);
        component.setData("import QtQuick\n"
                          "Window {\n"
                          "    width: 800; height: 600; visible: true\n"
                          "    FileMenu { id: menu }\n"
                          "    function entries(path, mime) {\n"
                          "        menu.show({ path: path, name: path.split('/').pop(), isDir: false, mime: mime },\n"
                          "                  path.replace(/\\/[^\\/]*$/, ''))\n"
                          "        const shown = []\n"
                          "        for (let i = 0; i < menu.count; ++i) {\n"
                          "            const entry = menu.itemAt(i)\n"
                          "            if (entry.visible && entry.text) shown.push(entry.text)\n"
                          "        }\n"
                          "        menu.close()\n"
                          "        return shown\n"
                          "    }\n"
                          "}\n",
                          QUrl::fromLocalFile(sourceFolder() + "/FileMenuTest.qml"));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        auto around = [&](const QString &name, const QString &mime) {
            QVariant shown;
            QMetaObject::invokeMethod(window.get(), "entries", Q_RETURN_ARG(QVariant, shown),
                                      Q_ARG(QVariant, home.filePath(name)), Q_ARG(QVariant, mime));
            // What comes between Compress and Share.
            const QStringList all = shown.toStringList();
            const qsizetype from = all.indexOf("Compress"), to = all.indexOf("Share");
            return from < 0 || to < from ? all : all.mid(from + 1, to - from - 1);
        };
        // Make Executable (they're our own files), then plain entries, then
        // submenus, together after Compress and before Share, and in that
        // order again however often the menu opens.
        QCOMPARE(around("notes.txt", "text/plain"), QStringList({"Make Executable", "Copy Git Link", "Copy To"}));
        QCOMPARE(around("photo.png", "image/png"), QStringList({"Make Executable", "Copy To"}));
        QCOMPARE(around("notes.txt", "text/plain"), QStringList({"Make Executable", "Copy Git Link", "Copy To"}));
    }

    void fileMenuFromKeyboardActsOnFullSelection()
    {
        QTemporaryDir home, plugins;
        QVERIFY(QDir(home.path()).mkdir("files"));
        write(home.filePath("files/alpha.txt"), "a");
        write(home.filePath("files/beta.txt"), "b");
        write(home.filePath("files/gamma.txt"), "c");
        Backend backend(home.path());
        Theme theme(home.filePath("theme"));
        Places places(home.path());
        FileOps fileOps;
        Plugins bundled("en", {plugins.path()}, home.filePath("folio.conf"));
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", &bundled);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("places", &places);
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import QtQuick.Controls
            ApplicationWindow {
                width: 900; height: 620; visible: true
                property string viewMode: "list"
                property real zoom: 1
                property bool split: false
                property bool helpVisible: false
                property var activePane: null
                function raise() {}
                function requestActivate() {}
                FolderPane { id: pane; anchors.fill: parent; focus: true }
                Component.onCompleted: activePane = pane
                readonly property var paneItem: pane
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/KeyboardMenuSelectionTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        auto *pane = root->property("paneItem").value<QObject *>();
        QVERIFY(pane);
        QVERIFY(QMetaObject::invokeMethod(pane, "focusView"));

        backend.navigate(home.filePath("files"));
        QTRY_COMPARE(backend.folder()->count(), 3);
        const QString alpha = home.filePath("files/alpha.txt");
        const QString beta = home.filePath("files/beta.txt");
        const QString gamma = home.filePath("files/gamma.txt");
        QTRY_COMPARE(pane->property("current").toMap().value("path").toString(), alpha);

        const auto findMenu = [&]() -> QObject * {
            for (QObject *child : pane->findChildren<QObject *>())
                if (child->metaObject()->indexOfProperty("forSelection") >= 0)
                    return child;
            return nullptr;
        };

        // Single-selected item: Alt+Return opens the menu for just that file.
        QCOMPARE(backend.folder()->selectedCount(), 1);
        QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = findMenu()) && menu->property("visible").toBool());
        QCOMPARE(menu->property("forSelection").toBool(), false);
        QCOMPARE(menu->property("paths").toStringList(), QStringList({alpha}));
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("visible").toBool());

        // Multi-select two files with Shift+Down, then press Alt+Return:
        // the menu must act on both selected files, not only the current item.
        QTest::keyClick(window, Qt::Key_Down, Qt::ShiftModifier);
        QTRY_COMPARE(backend.folder()->selectedCount(), 2);
        QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
        QTRY_VERIFY(menu->property("visible").toBool());
        QCOMPARE(menu->property("forSelection").toBool(), true);
        QCOMPARE(menu->property("paths").toStringList(), QStringList({alpha, beta}));
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("visible").toBool());

        // Extending the selection to a third file is picked up on the next Alt+Return.
        QTest::keyClick(window, Qt::Key_Down, Qt::ShiftModifier);
        QTRY_COMPARE(backend.folder()->selectedCount(), 3);
        QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
        QTRY_VERIFY(menu->property("visible").toBool());
        QCOMPARE(menu->property("forSelection").toBool(), true);
        QCOMPARE(menu->property("paths").toStringList(), QStringList({alpha, beta, gamma}));
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("visible").toBool());
    }

    void fileMenuKeepsItsParentAfterOpeningNearATransientItem()
    {
        QTemporaryDir home, pluginsDir;
        write(home.filePath("alpha.txt"), "a");
        Plugins plugins("en", {pluginsDir.path()}, home.filePath("folio.conf"));
        Backend backend(home.path());
        backend.setPlugins(&plugins);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Places places(home.path());
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                width: 800; height: 1000; visible: true
                Item {
                    id: menuHost
                    objectName: "menuHost"
                    FileMenu { id: menu; objectName: "menu" }
                }
                Loader {
                    id: delegateLoader
                    active: true
                    sourceComponent: Item {
                        objectName: "transientAnchor"
                        x: 40; y: 60; width: 300; height: 32
                    }
                }
                function openNear(target, folder) { menu.show(target, folder, delegateLoader.item, null) }
                function openAt(target, folder, x, y) { menu.show(target, folder, null, Qt.point(x, y)) }
                function destroyAnchor() { delegateLoader.active = false }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/FileMenuParentTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));

        auto *menuHost = root->findChild<QQuickItem *>("menuHost");
        auto *menu = root->findChild<QObject *>("menu");
        QPointer<QQuickItem> anchor = root->findChild<QQuickItem *>("transientAnchor");
        QVERIFY(menuHost && menu && anchor);
        QCOMPARE(menu->property("parent").value<QQuickItem *>(), menuHost);

        const QVariantMap target{
            {"path", home.filePath("alpha.txt")},
            {"name", "alpha.txt"},
            {"isDir", false},
            {"mime", "text/plain"},
        };

        // Opening near a transient item must not reparent the menu onto it.
        QVERIFY(QMetaObject::invokeMethod(root.get(), "openNear",
                                          Q_ARG(QVariant, target), Q_ARG(QVariant, home.path())));
        QTRY_VERIFY(menu->property("visible").toBool());
        QCOMPARE(menu->property("parent").value<QQuickItem *>(), menuHost);
        QCOMPARE(menu->property("x").toReal(), 160.0);
        QCOMPARE(menu->property("y").toReal(), 76.0);
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("visible").toBool());

        // Destroying the transient anchor leaves the menu's parent intact so a
        // later right-click open (`at`) still works cleanly.
        QVERIFY(QMetaObject::invokeMethod(root.get(), "destroyAnchor"));
        QTRY_VERIFY(anchor.isNull());
        QCOMPARE(menu->property("parent").value<QQuickItem *>(), menuHost);

        QVERIFY(QMetaObject::invokeMethod(root.get(), "openAt",
                                          Q_ARG(QVariant, target), Q_ARG(QVariant, home.path()),
                                          Q_ARG(QVariant, 200.0), Q_ARG(QVariant, 150.0)));
        QTRY_VERIFY(menu->property("visible").toBool());
        QCOMPARE(menu->property("parent").value<QQuickItem *>(), menuHost);
        QCOMPARE(menu->property("x").toReal(), 200.0);
        QCOMPARE(menu->property("y").toReal(), 150.0);
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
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
        // Offline machines and phones are left out; the rest go by name,
        // whatever their case.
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

    void placesListOnlyPhysicalDrives()
    {
        const QList<Places::Mount> mounts{
            {"/", "/dev/mapper/root", "btrfs", ""},
            {"/home", "/dev/mapper/root", "btrfs", ""},
            {"/.snapshots", "/dev/mapper/root", "btrfs", ""},
            {"/boot", "/dev/nvme0n1p1", "vfat", "EFI"},
            {"/tmp", "tmpfs", "tmpfs", ""},
            {"/var/lib/snapd/snap/core", "/dev/loop3", "squashfs", ""},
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

    void dialogsKeepTheKeyboard()
    {
        // Tab goes round a dialog's own buttons, never on to one behind
        // it, and Return presses the button Tab has reached.
        QTemporaryDir home;
        Theme theme(home.filePath("theme"));
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        QQmlComponent component(&engine);
        component.setData("import QtQuick\n"
                          "Window {\n"
                          "    width: 800; height: 600; visible: true\n"
                          "    property string answer\n"
                          "    PlainButton { text: 'Behind' }\n"
                          "    ConfirmDialog { id: dialog; anchors.fill: parent }\n"
                          "    function ask() { answer = ''; dialog.ask('Empty?', 'For good.', 'Empty', () => answer = 'emptied') }\n"
                          "    readonly property bool asking: dialog.visible\n"
                          "}\n",
                          QUrl::fromLocalFile(sourceFolder() + "/ConfirmDialogTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(window));
        const auto focused = [&] { return window->activeFocusItem() ? window->activeFocusItem()->property("text").toString() : QString(); };

        QMetaObject::invokeMethod(window, "ask");
        QCOMPARE(focused(), QString("Empty"));
        for (const QString next : {"Cancel", "Empty", "Cancel"}) {
            QTest::keyClick(window, Qt::Key_Tab);
            QCOMPARE(focused(), next);
        }
        QTest::keyClick(window, Qt::Key_Backtab, Qt::ShiftModifier);
        QCOMPARE(focused(), QString("Empty"));
        QTest::keyClick(window, Qt::Key_Tab);
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(!window->property("asking").toBool());
        QCOMPARE(window->property("answer").toString(), QString());

        QMetaObject::invokeMethod(window, "ask");
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(window->property("answer").toString(), QString("emptied"));

        QMetaObject::invokeMethod(window, "ask");
        QTest::keyClick(window, Qt::Key_Escape);
        QVERIFY(!window->property("asking").toBool());
        QCOMPARE(window->property("answer").toString(), QString());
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

    void thumbnailsFollowTheFreedesktopCache()
    {
        QTemporaryDir dir;
        QImage picture(800, 400, QImage::Format_RGB32);
        picture.fill(Qt::red);
        const QString file = dir.filePath("wide.png");
        QVERIFY(picture.save(file));

        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        QVERIFY(thumbnails.cached(file).isNull());
        QVERIFY(!QFile::exists(dir.filePath("cache")));
        const QImage thumb = thumbnails.load(file, "image/png", 256);
        QCOMPARE(thumb.size(), QSize(256, 128));

        // Cached under the spec's name, tagged so other apps trust it.
        const QString cached = dir.filePath("cache/large/" + Thumbnails::cacheKey(file));
        QVERIFY(QFile::exists(cached));
        const QImage stored(cached);
        QCOMPARE(stored.text("Thumb::URI"), QUrl::fromLocalFile(file).toString(QUrl::FullyEncoded));
        QVERIFY(!stored.text("Thumb::MTime").isEmpty());

        // A fresh cache entry is served as is: overwrite it with a marker
        // color and the next load must return the cached pixels.
        QImage marked = stored;
        marked.fill(Qt::blue);
        QVERIFY(marked.save(cached));
        QCOMPARE(thumbnails.cached(file).pixelColor(0, 0), QColor(Qt::blue));
        QCOMPARE(thumbnails.load(file, "image/png", 256).pixelColor(0, 0), QColor(Qt::blue));
        QCOMPARE(Thumbnails::bucketFor(128), QString("normal"));
        QCOMPARE(Thumbnails::bucketFor(512), QString("x-large"));
    }

    // The details' sharp pictures: a large one is made once at the size
    // asked for and kept, then read back from Folio's own cache until it
    // changes; a small one is read as it is.
    void thumbnailsKeepSharpPictures()
    {
        QTemporaryDir dir;
        const QString big = dir.filePath("big.png"), small = dir.filePath("small.png");
        QImage picture(3000, 2000, QImage::Format_RGB32);
        picture.fill(Qt::darkCyan);
        QVERIFY(picture.save(big));
        QVERIFY(picture.scaled(400, 300).save(small));
        Thumbnails thumbnails(dir.filePath("cache/thumbnails"), {dir.filePath("none")});

        bool fresh = false;
        QDateTime read;
        QImage image = thumbnails.sharp(big, "image/png", 1024, &fresh, &read);
        QVERIFY(fresh);
        QCOMPARE(image.size(), QSize(1024, 682));
        QCOMPARE(read, QFileInfo(big).lastModified());
        thumbnails.keep(image, big, 1024, read);
        const QString kept = dir.filePath("cache/folio/sharp/1024/") + Thumbnails::cacheKey(big).chopped(4) + ".jpg";
        QVERIFY2(QFileInfo::exists(kept), qPrintable(kept));
        // Only its owner may read it, and the folders it's in.
        QCOMPARE(QFileInfo(kept).permissions() & (QFile::ReadGroup | QFile::ReadOther), QFileDevice::Permissions());
        QCOMPARE(QFileInfo(QFileInfo(kept).absolutePath()).permissions() & (QFile::ReadOther | QFile::ExeOther), QFileDevice::Permissions());
        // Kept under the time it was read at, not the file's time now: one
        // saved over while it was read is made again.
        QCOMPARE(QFileInfo(kept).lastModified(), read);
        image = thumbnails.sharp(big, "image/png", 1024, &fresh, &read);
        QVERIFY(!fresh);
        QCOMPARE(image.size(), QSize(1024, 682));

        // Changed, it's made again.
        {
            QFile file(big);
            QVERIFY(file.open(QIODevice::ReadWrite));
            QVERIFY(file.setFileTime(QDateTime::currentDateTime().addSecs(60), QFileDevice::FileModificationTime));
        }
        thumbnails.sharp(big, "image/png", 1024, &fresh, &read);
        QVERIFY(fresh);

        image = thumbnails.sharp(small, "image/png", 1024, &fresh, &read);
        QVERIFY(!fresh);
        QCOMPARE(image.size(), QSize(400, 300));
    }

    void thumbnailsFollowAPictureSavedOver()
    {
        // Qt keeps the images it has shown by their URL, and a re-read makes
        // new tiles that ask again, so a picture saved over must ask with a
        // URL of its own, and the cache must make it anew.
        QTemporaryDir dir;
        const QString file = dir.filePath("photo.png");
        QVERIFY(QImage(64, 32, QImage::Format_RGB32).save(file));
        const QDateTime then = QFileInfo(file).lastModified();

        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent tile(&engine);
        tile.setData("import QtQuick\nimport \"Format.js\" as Format\n"
                     "Image { required property string path; required property var modified\n"
                     "        asynchronous: true; source: Format.thumb(path, \"image/png\", 128, modified) }",
                     QUrl::fromLocalFile(QFINDTESTDATA("../src/Format.js")));
        auto shownWidth = [&](const QDateTime &modified) {
            std::unique_ptr<QObject> image(tile.createWithInitialProperties({{"path", file}, {"modified", modified}}));
            const bool shown = image && QTest::qWaitFor([&] { return image->property("implicitWidth").toInt() > 0; }, 5000);
            return shown ? image->property("implicitWidth").toInt() : -1;
        };
        QCOMPARE(shownWidth(then), 64);

        // Saved over twice within one second, as an editor's quick saves
        // can be: the spec's whole seconds can't tell them apart.
        const QDateTime second = QDateTime::fromSecsSinceEpoch(then.toSecsSinceEpoch() + 60);
        auto saveAt = [&](const QSize &size, const QDateTime &when) {
            QVERIFY(QImage(size, QImage::Format_RGB32).save(file));
            QFile saved(file);
            QVERIFY(saved.open(QIODevice::ReadWrite));
            QVERIFY(saved.setFileTime(when, QFileDevice::FileModificationTime));
        };
        saveAt({32, 64}, second.addMSecs(100));
        QCOMPARE(shownWidth(second.addMSecs(100)), 32);
        saveAt({64, 32}, second.addMSecs(600));
        QCOMPARE(shownWidth(second.addMSecs(600)), 64);
    }

    void thumbnailsReadInstalledThumbnailers()
    {
        QTemporaryDir dir;
        write(dir.filePath("demo.thumbnailer"),
              "[Thumbnailer Entry]\nTryExec=/bin/sh\nExec=/bin/sh -c \"exit 1\" %i %o %s\nMimeType=video/mp4;video/webm;\n");
        // One left behind by a program since removed is no thumbnailer.
        write(dir.filePath("gone.thumbnailer"),
              "[Thumbnailer Entry]\nExec=" + dir.filePath("no-such-program").toUtf8() + " %i %o\nMimeType=video/ogg;\n");
        Thumbnails thumbnails(dir.filePath("cache"), {dir.path()});
        QVERIFY(thumbnails.thumbnailerFor("video/webm").startsWith("/bin/sh"));
        QVERIFY(thumbnails.thumbnailerFor("video/ogg").isEmpty());

        // A thumbnailer that fails leaves a failure marker, so it isn't retried.
        write(dir.filePath("clip.mp4"), "not a video");
        QVERIFY(thumbnails.load(dir.filePath("clip.mp4"), "video/mp4", 128).isNull());
        QVERIFY(QFile::exists(dir.filePath("cache/fail/folio/" + Thumbnails::cacheKey(dir.filePath("clip.mp4")))));
    }

    void thumbnailsStopAThumbnailerWithWhatItStarted()
    {
        QTemporaryDir dir;
        // The thumbnailer starts a helper of its own, notes the helper's number beside itself, and never ends.
        const QString script = dir.filePath("hang.sh"), clip = dir.filePath("clip.mp4");
        write(script, "sleep 300 &\necho $! > \"$0.helper\"\nwait\n");
        write(dir.filePath("demo.thumbnailer"),
              "[Thumbnailer Entry]\nExec=/bin/sh \"" + script.toUtf8() + "\" %i %o\nMimeType=video/mp4;\n");
        write(clip, "not a video");
        const Thumbnails thumbnails(dir.filePath("cache"), {dir.path()}, {}, 1000);
        QVERIFY(thumbnails.load(clip, "video/mp4", 128).isNull());

        // Past its time the helper is stopped as well.
        QFile noted(script + ".helper");
        QVERIFY(noted.open(QIODevice::ReadOnly));
        const QString helper = QString::fromLatin1(noted.readAll()).trimmed();
        QVERIFY(helper.toInt() > 0);
        QTRY_VERIFY(ended(helper.toInt()));
        // A file its thumbnailer hangs on is held back like any other it fails on.
        QVERIFY(QFile::exists(dir.filePath("cache/fail/folio/" + Thumbnails::cacheKey(clip))));
    }

    void thumbnailsHandAThumbnailerANameThatHoldsACode()
    {
        QTemporaryDir dir;
        // The thumbnailer copies its input out and notes the third argument it was given beside itself.
        const QString script = dir.filePath("copy.sh");
        write(script, "cp \"$1\" \"$2\" && printf %s \"$3\" > \"$0.said\"\n");
        write(dir.filePath("demo.thumbnailer"), "[Thumbnailer Entry]\nExec=/bin/sh \"" + script.toUtf8()
              + "\" %i %o \"--size=%s,%s 100%% %u\"\nMimeType=video/mp4;\n");
        Thumbnails thumbnails(dir.filePath("cache"), {dir.path()});

        // A name with every code in it is still one file to the thumbnailer, by path and by URI.
        const QString clip = dir.filePath("50%off %sale %up %in 100%%.mp4");
        QVERIFY(QImage(10, 20, QImage::Format_RGB32).save(clip, "PNG"));
        QCOMPARE(thumbnails.load(clip, "video/mp4", 128).size(), QSize(10, 20));
        QFile said(script + ".said");
        QVERIFY(said.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(said.readAll()),
                 "--size=128,128 100% " + QUrl::fromLocalFile(clip).toString(QUrl::FullyEncoded));
    }

    void thumbnailsRememberOnlyWhatFailed()
    {
        QTemporaryDir dir;
        QImage frame(64, 32, QImage::Format_RGB32);
        frame.fill(Qt::green);
        QVERIFY(frame.save(dir.filePath("frame.png")));
        write(dir.filePath("heif.thumbnailer"),
              "[Thumbnailer Entry]\nExec=/bin/cp \"" + dir.filePath("frame.png").toUtf8() + "\" %o\nMimeType=image/heif;\n");
        Thumbnails thumbnails(dir.filePath("cache"), {dir.path()});

        // Nothing could make one, so nothing failed: a thumbnailer installed
        // later still gets its turn.
        write(dir.filePath("bundle.zip"), "not a zip");
        QVERIFY(thumbnails.load(dir.filePath("bundle.zip"), "application/zip", 128).isNull());
        QVERIFY(!QFile::exists(dir.filePath("cache/fail/folio/" + Thumbnails::cacheKey(dir.filePath("bundle.zip")))));

        // A folder's peek asks for any picture, and gets the thumbnailer for
        // the one it names.
        write(dir.filePath("photo.heic"), "not a real heic");
        QCOMPARE(thumbnails.load(dir.filePath("photo.heic"), "image/*", 128).size(), QSize(64, 32));

        // What failed is remembered with the round it failed in, and one
        // remembered from before a fix (files on other machines) is tried
        // again.
        write(dir.filePath("broken.thumbnailer"), "[Thumbnailer Entry]\nExec=/bin/false %o\nMimeType=image/x-broken;\n");
        Thumbnails withBroken(dir.filePath("cache"), {dir.path()});
        write(dir.filePath("never.broken"), "x");
        QVERIFY(withBroken.load(dir.filePath("never.broken"), "image/x-broken", 128).isNull());
        const QImage marker(dir.filePath("cache/fail/folio/" + Thumbnails::cacheKey(dir.filePath("never.broken"))));
        QCOMPARE(marker.text("X-Folio::Round"), QString("3"));
        // A marker from round 2, for a picture that can be made.
        const QFileInfo picture(dir.filePath("frame.png"));
        QImage old(1, 1, QImage::Format_ARGB32);
        old.setText("Thumb::MTime", QString::number(picture.lastModified().toSecsSinceEpoch()));
        old.setText("X-Folio::MTime", QString::number(picture.lastModified().toMSecsSinceEpoch()));
        old.setText("X-Folio::Round", "2");
        QVERIFY(old.save(dir.filePath("cache/fail/folio/" + Thumbnails::cacheKey(picture.filePath()))));
        QVERIFY(!withBroken.load(picture.filePath(), "image/png", 128).isNull());
    }

    // A file on another machine goes to a thumbnailer given a URI by a link
    // to it, a file:// one with its extension: GIO would turn the mount's
    // own path back into sftp://, which most thumbnailers can't open. The
    // thumbnail is still kept under the file's own path.
    void thumbnailsReachOtherMachinesByALink()
    {
        QTemporaryDir dir;
        QImage frame(64, 32, QImage::Format_RGB32);
        frame.fill(Qt::green);
        QVERIFY(frame.save(dir.filePath("frame.png")));
        // Says what it was given, and makes the frame its thumbnail.
        write(dir.filePath("record"), "#!/bin/sh\necho \"$1\" > \"" + dir.filePath("given").toUtf8()
              + "\"\ncp \"" + dir.filePath("frame.png").toUtf8() + "\" \"$2\"\n");
        QVERIFY(QFile::setPermissions(dir.filePath("record"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        write(dir.filePath("record.thumbnailer"),
              "[Thumbnailer Entry]\nExec=" + dir.filePath("record").toUtf8() + " %u %o\nMimeType=application/pdf;\n");
        QDir(dir.path()).mkpath("gvfs/sftp:host=far/home");
        const QString remote = dir.filePath("gvfs/sftp:host=far/home/Order 42.pdf");
        write(remote, "%PDF");
        Thumbnails thumbnails(dir.filePath("cache"), {dir.path()}, dir.filePath("gvfs"));

        QVERIFY(!thumbnails.load(remote, "application/pdf", 128).isNull());
        QFile given(dir.filePath("given"));
        QVERIFY(given.open(QIODevice::ReadOnly));
        const QUrl url(QString::fromUtf8(given.readAll()).trimmed());
        QCOMPARE(url.scheme(), QString("file"));
        QVERIFY2(!url.toLocalFile().startsWith(dir.filePath("gvfs")), qPrintable(url.toString()));
        QCOMPARE(QFileInfo(url.toLocalFile()).fileName(), QString("input.pdf"));
        QVERIFY(QFile::exists(dir.filePath("cache/normal/" + Thumbnails::cacheKey(remote))));

        // A file here goes as it is.
        const QString local = dir.filePath("Order 43.pdf");
        write(local, "%PDF");
        QVERIFY(!thumbnails.load(local, "application/pdf", 128).isNull());
        given.close();
        QVERIFY(given.open(QIODevice::ReadOnly));
        QCOMPARE(QUrl(QString::fromUtf8(given.readAll()).trimmed()).toLocalFile(), local);
    }

    void thumbnailsSetTextOnAPage()
    {
        QTemporaryDir dir;
        write(dir.filePath("notes.md"), "# Packing\n\n- passport\n- charger\n");
        const QImage page = Thumbnails::textPage(dir.filePath("notes.md"), 256, QColor("#fafaf7"), QColor("#303034"));
        QCOMPARE(page.size(), QSize(218, 256));
        // Dark ink near the top left, where the first line is; plain paper
        // at the bottom right.
        bool ink = false;
        for (int y = 0; y < 40 && !ink; ++y)
            for (int x = 0; x < 120 && !ink; ++x)
                ink = qGray(page.pixel(x, y)) < 128;
        QVERIFY(ink);
        QVERIFY(qGray(page.pixel(214, 252)) > 240);

        // A FIFO named like text is never opened: reading it would block.
        const QString fifo = dir.filePath("events.txt");
        QCOMPARE(mkfifo(QFile::encodeName(fifo).constData(), 0600), 0);
        QVERIFY(Thumbnails::textPage(fifo, 256, Qt::white, Qt::black).isNull());

        // Binary that claims to be text gets the stand-in.
        write(dir.filePath("blob.txt"), QByteArray("abc\0def", 7));
        QVERIFY(Thumbnails::textPage(dir.filePath("blob.txt"), 256, Qt::white, Qt::black).isNull());
    }

    void thumbnailsDrawAPdfsFirstPage()
    {
        if (QStandardPaths::findExecutable("pdftoppm").isEmpty())
            QSKIP("pdftoppm (Poppler) isn't installed");
        QTemporaryDir dir;
        {
            QPdfWriter pdf(dir.filePath("itinerary.pdf"));
            pdf.setPageSize(QPageSize(QPageSize::A4));
            QPainter painter(&pdf);
            painter.fillRect(QRect(0, 0, 2000, 2000), Qt::black);
        }
        Thumbnails thumbnails(dir.filePath("cache"), {dir.path()});
        const QImage page = thumbnails.load(dir.filePath("itinerary.pdf"), "application/pdf", 256);
        QCOMPARE(page.height(), 256);
        QVERIFY(page.width() > 150 && page.width() < 200);
        QVERIFY(qGray(page.pixel(5, 5)) < 64);
        QVERIFY(qGray(page.pixel(page.width() - 3, page.height() - 3)) > 200);
    }

    void thumbnailsKeepSmallRastersNativeAndRenderSvgsSharp()
    {
        QTemporaryDir dir;
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});

        // A small raster PNG must not be upscaled past its native dimensions.
        QImage small(32, 16, QImage::Format_RGB32);
        small.fill(Qt::green);
        const QString smallPng = dir.filePath("small.png");
        QVERIFY(small.save(smallPng));
        const QImage smallThumb = thumbnails.load(smallPng, "image/png", 256);
        QCOMPARE(smallThumb.size(), QSize(32, 16));
        QCOMPARE(smallThumb.pixelColor(0, 0), QColor(Qt::green));

        // A large raster PNG is still downscaled to fit the target bucket.
        QImage large(400, 200, QImage::Format_RGB32);
        large.fill(Qt::blue);
        const QString largePng = dir.filePath("large.png");
        QVERIFY(large.save(largePng));
        QCOMPARE(thumbnails.load(largePng, "image/png", 128).size(), QSize(128, 64));

        // A small vector SVG still rasterizes crisp at the requested target size.
        if (QImageReader::supportedImageFormats().contains("svg")) {
            const QString smallSvg = dir.filePath("icon.svg");
            write(smallSvg,
                  "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"12\" viewBox=\"0 0 24 12\">"
                  "<rect width=\"24\" height=\"12\" fill=\"#ff0000\"/></svg>");
            const QImage svgThumb = thumbnails.load(smallSvg, "image/svg+xml", 256);
            QCOMPARE(svgThumb.size(), QSize(256, 128));
            QCOMPARE(svgThumb.pixelColor(10, 10), QColor(Qt::red));
        }
    }

    void thumbnailsPdfPageDoesNotDeadlockOnLargeStderr()
    {
        QTemporaryDir dir;
        QImage frame(48, 64, QImage::Format_RGB32);
        frame.fill(Qt::darkGreen);
        const QString framePath = dir.filePath("frame.png");
        QVERIFY(frame.save(framePath));

        const QString binDir = dir.filePath("bin");
        QDir().mkpath(binDir);
        const QString fdsFile = dir.filePath("pdftoppm_fds.txt");
        const QString fakePdftoppm = binDir + "/pdftoppm";
        // Verify stdin/stdout/stderr are redirected to /dev/null (avoiding
        // unbounded buffering or pipe deadlock) and large writes succeed.
        write(fakePdftoppm,
              "#!/bin/sh\n"
              "fd0=$(readlink /proc/$$/fd/0)\n"
              "fd1=$(readlink /proc/$$/fd/1)\n"
              "fd2=$(readlink /proc/$$/fd/2)\n"
              "printf '%s\\n%s\\n%s\\n' \"$fd0\" \"$fd1\" \"$fd2\" > \"" + fdsFile.toUtf8() + "\"\n"
              "head -c 131072 /dev/zero | tr '\\0' 'e' >&2\n"
              "head -c 131072 /dev/zero | tr '\\0' 'o'\n"
              "for out; do :; done\n"
              "cp \"" + framePath.toUtf8() + "\" \"${out}.png\"\n");
        QVERIFY(QFile::setPermissions(fakePdftoppm, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        const QString pdf = dir.filePath("noisy.pdf");
        write(pdf, "%PDF-1.4\n");

        const auto restorePath = pathAt(binDir + ":" + QString::fromLocal8Bit(qgetenv("PATH")));
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")}, {}, 2000);
        QElapsedTimer timer;
        timer.start();
        const QImage page = thumbnails.load(pdf, "application/pdf", 128);
        QVERIFY2(timer.elapsed() < 1500, qPrintable(QString("pdftoppm stalled for %1 ms").arg(timer.elapsed())));
        QCOMPARE(page.size(), QSize(48, 64));
        QCOMPARE(page.pixelColor(4, 4), QColor(Qt::darkGreen));
        const QStringList fds = QString::fromUtf8(contents(fdsFile)).split('\n', Qt::SkipEmptyParts);
        QCOMPARE(fds, QStringList({"/dev/null", "/dev/null", "/dev/null"}));
    }

    void thumbnailsFollowWhatAFileHoldsWhenItsNameSaysNothing()
    {
        // A picture or a PDF whose name gives no type is thumbnailed as what it holds, and a name that gives one is believed.
        QTemporaryDir dir;
        QImage picture(64, 32, QImage::Format_RGB32);
        picture.fill(Qt::green);
        const QString bare = dir.filePath("holiday"), odd = dir.filePath("holiday.oxQCuj"), zip = dir.filePath("holiday.zip");
        for (const QString &copy : {bare, odd, zip})
            QVERIFY(picture.save(copy, "PNG"));
        QImage frame(40, 20, QImage::Format_RGB32);
        frame.fill(Qt::blue);
        QVERIFY(frame.save(dir.filePath("frame.png")));
        write(dir.filePath("pdf.thumbnailer"),
              "[Thumbnailer Entry]\nExec=/bin/cp \"" + dir.filePath("frame.png").toUtf8() + "\" %o\nMimeType=application/pdf;\n");
        write(dir.filePath("report.download"), "%PDF-1.4\n1 0 obj\n");
        write(dir.filePath("blob"), QByteArray("\0\1\2\3", 4));
        Thumbnails thumbnails(dir.filePath("cache"), {dir.path()});
        const QString unnamed = "application/octet-stream";

        // Qt's own reader keeps small raster pictures at their native size; the thumbnailer's frame comes as it was made.
        QCOMPARE(thumbnails.load(bare, unnamed, 128).size(), QSize(64, 32));
        QCOMPARE(thumbnails.load(odd, unnamed, 128).size(), QSize(64, 32));
        QCOMPARE(thumbnails.load(dir.filePath("report.download"), unnamed, 128).size(), QSize(40, 20));
        // The name said a type: the file isn't read to doubt it.
        QVERIFY(thumbnails.load(zip, "application/zip", 128).isNull());
        // Nothing can draw these bytes, so nothing failed.
        QVERIFY(thumbnails.load(dir.filePath("blob"), unnamed, 128).isNull());
        QVERIFY(!QFile::exists(dir.filePath("cache/fail/folio/" + Thumbnails::cacheKey(dir.filePath("blob")))));
        // A pipe is told by its kind and never opened: with nobody writing, the open would wait for good.
        const QString pipe = dir.filePath("events");
        QCOMPARE(mkfifo(QFile::encodeName(pipe).constData(), 0600), 0);
        QCOMPARE(FolderModel::typeByContent(pipe, unnamed), QString("inode/fifo"));
    }

    void thumbnailsMatchATypeNamedByItsAlias()
    {
        QTemporaryDir dir;
        QImage page(64, 96, QImage::Format_RGB32);
        page.fill(Qt::green);
        QVERIFY(page.save(dir.filePath("page.png")));
        QVERIFY(QDir(dir.path()).mkdir("system") && QDir(dir.path()).mkdir("user"));
        // Like evince, the user's .thumbnailer file names comic books and icons only by an alias.
        write(dir.filePath("user/comics.thumbnailer"),
              "[Thumbnailer Entry]\nExec=/bin/cp \"" + dir.filePath("page.png").toUtf8() + "\" %o\n"
              "MimeType=application/x-cbz;image/x-icon;application/x-nothing-here;application/x-cbr;\n");
        write(dir.filePath("user/rar.thumbnailer"), "[Thumbnailer Entry]\nExec=/bin/true %i\nMimeType=application/vnd.comicbook-rar;\n");
        write(dir.filePath("system/icons.thumbnailer"), "[Thumbnailer Entry]\nExec=/bin/false %i\nMimeType=image/vnd.microsoft.icon;\n");
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("system"), dir.filePath("user")});

        write(dir.filePath("issue.cbz"), "not really a zip");
        const QImage thumb = thumbnails.load(dir.filePath("issue.cbz"), "application/vnd.comicbook+zip", 128);
        QCOMPARE(thumb.pixelColor(0, 0), QColor(Qt::green));
        // The later directory still wins when its file names the type by an alias.
        QVERIFY(thumbnails.thumbnailerFor("image/vnd.microsoft.icon").startsWith("/bin/cp"));
        // Within one directory the file that names the type itself wins, whichever file is read first.
        QCOMPARE(QMimeDatabase().mimeTypeForName("application/x-cbr").name(), QString("application/vnd.comicbook-rar"));
        QVERIFY(thumbnails.thumbnailerFor("application/vnd.comicbook-rar").startsWith("/bin/true"));
        // A type the MIME database doesn't know is matched by the name the file gives, and by no other.
        QVERIFY(thumbnails.thumbnailerFor("application/x-nothing-here").startsWith("/bin/cp"));
        QVERIFY(thumbnails.thumbnailerFor("").isEmpty());
    }

    void thumbnailsCancelRunningHelpersAndAvoidFailureMarker()
    {
        QTemporaryDir dir;
        const QString script = dir.filePath("hang.sh");
        write(script, "sleep 300 &\necho $! > \"$1.helper\"\nwait\n");
        write(dir.filePath("slow.thumbnailer"),
              "[Thumbnailer Entry]\nExec=/bin/sh \"" + script.toUtf8() + "\" %i %o\nMimeType=application/x-slow-cancel;\n");

        QStringList clips;
        for (int i = 0; i < 6; ++i) {
            const QString clip = dir.filePath(QString("clip_%1.bin").arg(i));
            write(clip, "x");
            clips << clip;
        }
        const QString picture = dir.filePath("fast.png");
        QImage img(64, 64, QImage::Format_RGB32);
        img.fill(Qt::red);
        QVERIFY(img.save(picture, "PNG"));

        Thumbnails thumbnails(dir.filePath("cache"), {dir.path()}, {}, 10000);
        ThumbnailProvider provider(&thumbnails);
        QList<QQuickImageResponse *> busy;
        QList<int> finished(clips.size(), 0);
        for (int i = 0; i < clips.size(); ++i) {
            const QString id = "128/1/application%2Fx-slow-cancel/"
                               + QString::fromUtf8(QUrl::toPercentEncoding(clips[i]));
            auto *r = provider.requestImageResponse(id, {});
            QObject::connect(r, &QQuickImageResponse::finished, r, [&, i] { finished[i] = 1; });
            busy << r;
        }
        // Wait for at least one helper process to start and record its child PID.
        QTRY_VERIFY(QFile::exists(clips[0] + ".helper"));
        QFile noted(clips[0] + ".helper");
        QVERIFY(noted.open(QIODevice::ReadOnly));
        const int childPid = QString::fromLatin1(noted.readAll()).trimmed().toInt();
        QVERIFY(childPid > 0);

        QElapsedTimer timer;
        timer.start();
        for (auto *r : busy)
            r->cancel();

        const QString fastId = "128/1/image%2Fpng/" + QString::fromUtf8(QUrl::toPercentEncoding(picture));
        auto *fast = provider.requestImageResponse(fastId, {});
        QSignalSpy fastDone(fast, &QQuickImageResponse::finished);
        QVERIFY(fastDone.wait(1500));
        QVERIFY2(timer.elapsed() < 1500, qPrintable(QString("took %1 ms").arg(timer.elapsed())));
        QVERIFY(fast->errorString().isEmpty());
        fast->deleteLater();

        QTRY_VERIFY(std::all_of(finished.begin(), finished.end(), [](int v) { return v == 1; }));
        for (auto *r : busy)
            r->deleteLater();
        QTRY_VERIFY(ended(childPid));
        // Cancelled work must not leave failure markers behind.
        for (const QString &clip : clips)
            QVERIFY(!QFile::exists(dir.filePath("cache/fail/folio/" + Thumbnails::cacheKey(clip))));

        // A thumbnailer executable removed after discovery must return immediately
        // instead of waiting out the full patience timeout.
        const QString goneScript = dir.filePath("gone.sh");
        write(goneScript, "#!/bin/sh\nexit 0\n");
        QFile::setPermissions(goneScript, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        write(dir.filePath("gone.thumbnailer"),
              "[Thumbnailer Entry]\nExec=\"" + goneScript.toUtf8() + "\" %i %o\nMimeType=application/x-gone-helper;\n");
        Thumbnails withGone(dir.filePath("cache_gone"), {dir.path()}, {}, 10000);
        QVERIFY(!withGone.thumbnailerFor("application/x-gone-helper").isEmpty());
        QVERIFY(QFile::remove(goneScript));
        const QString sample = dir.filePath("sample.gone");
        write(sample, "x");
        QElapsedTimer goneTimer;
        goneTimer.start();
        QVERIFY(withGone.load(sample, "application/x-gone-helper", 128).isNull());
        QVERIFY2(goneTimer.elapsed() < 1000, qPrintable(QString("missing helper waited %1 ms").arg(goneTimer.elapsed())));
    }

    void thumbnailsServeCachedImagesWhileGeneratorsAreBusy()
    {
        QTemporaryDir dir;
        const QString started = dir.filePath("started");
        const QString script = dir.filePath("hang.sh");
        write(script, "echo . >> \"" + started.toUtf8() + "\"\nsleep 30\n");
        write(dir.filePath("slow.thumbnailer"),
              "[Thumbnailer Entry]\nExec=/bin/sh \"" + script.toUtf8() + "\" %i %o\nMimeType=application/x-slow-busy;\n");

        const QString cached = dir.filePath("ready.png");
        QImage img(64, 64, QImage::Format_RGB32);
        img.fill(Qt::cyan);
        QVERIFY(img.save(cached, "PNG"));

        Thumbnails thumbnails(dir.filePath("cache"), {dir.path()}, {}, 10000);
        QVERIFY(!thumbnails.load(cached, "image/png", 128).isNull());

        ThumbnailProvider provider(&thumbnails);
        QList<QQuickImageResponse *> busy;
        const auto cancelBusy = qScopeGuard([&] {
            // Cancel slow jobs on any exit so teardown finishes immediately.
            for (auto *r : busy) {
                r->cancel();
                QObject::connect(r, &QQuickImageResponse::finished, r, &QObject::deleteLater);
            }
        });
        for (int i = 0; i < 6; ++i) {
            const QString clip = dir.filePath(QString("busy_%1.bin").arg(i));
            write(clip, "x");
            const QString id = "128/1/application%2Fx-slow-busy/"
                               + QString::fromUtf8(QUrl::toPercentEncoding(clip));
            busy << provider.requestImageResponse(id, {});
        }
        const int poolSlots = qBound(2, QThread::idealThreadCount() / 2, 6);
        QTRY_VERIFY(contents(started).count('\n') >= poolSlots);

        QElapsedTimer timer;
        timer.start();
        const QString cachedId = "128/1/image%2Fpng/" + QString::fromUtf8(QUrl::toPercentEncoding(cached));
        auto *hit = provider.requestImageResponse(cachedId, {});
        QSignalSpy hitDone(hit, &QQuickImageResponse::finished);
        QVERIFY(hitDone.wait(500));
        QVERIFY2(timer.elapsed() < 500, qPrintable(QString("cached hit took %1 ms").arg(timer.elapsed())));
        QVERIFY(hit->errorString().isEmpty());
        hit->deleteLater();
    }

    void previewerPicksAViewerForEachType()
    {
        QCOMPARE(Previewer::viewerFor("image/png", false), QString("image"));
        QCOMPARE(Previewer::viewerFor("image/gif", false), QString("animated"));
        QCOMPARE(Previewer::viewerFor("image/x-canon-cr2", false), QString("thumbnail"));
        QCOMPARE(Previewer::viewerFor("video/mp4", false), QString("video"));
        QCOMPARE(Previewer::viewerFor("audio/mpeg", false), QString("audio"));
        QCOMPARE(Previewer::viewerFor("application/pdf", false), QString("pdf"));
        QCOMPARE(Previewer::viewerFor("text/markdown", false), QString("markdown"));
        QCOMPARE(Previewer::viewerFor("text/x-c++src", false), QString("text"));
        QCOMPARE(Previewer::viewerFor("application/x-shellscript", false), QString("text"));
        QCOMPARE(Previewer::viewerFor("application/zip", false), QString("archive"));
        QCOMPARE(Previewer::viewerFor("application/x-compressed-tar", false), QString("archive"));
        QCOMPARE(Previewer::viewerFor("application/x-xz-compressed-tar", false), QString("archive"));
        QCOMPARE(Previewer::viewerFor("application/x-lzma-compressed-tar", false), QString("archive"));
        QCOMPARE(Previewer::viewerFor("application/x-lzip-compressed-tar", false), QString("archive"));
        QCOMPARE(Previewer::viewerFor("application/x-iso9660-image", false), QString("archive"));
        // bsdtar can't list a lone compressed file, so it stays as 0.2.0 showed it.
        QCOMPARE(Previewer::viewerFor("application/gzip", false), QString("other"));
        QCOMPARE(Previewer::viewerFor("application/zstd", false), QString("other"));
        QCOMPARE(Previewer::viewerFor("application/x-xz", false), QString("other"));
        QCOMPARE(Previewer::viewerFor("application/x-sharedlib", false), QString("other"));
        QCOMPARE(Previewer::viewerFor("inode/directory", true), QString("folder"));
    }

    void previewerReadsTextButNotBinaries()
    {
        QTemporaryDir dir;
        write(dir.filePath("notes.txt"), "hello\nworld\n");
        write(dir.filePath("blob.txt"), QByteArray("abc\0def", 7));
        QCOMPARE(Previewer::readText(dir.filePath("notes.txt")), QString("hello\nworld\n"));
        QVERIFY(Previewer::readText(dir.filePath("blob.txt")).isEmpty());
        QCOMPARE(Previewer::readText(dir.filePath("notes.txt"), 5), QString("hello"));

        // A binary with a text name falls back to the plain file view.
        Previewer previewer;
        previewer.start(dir.filePath("blob.txt"), false, "name");
        QTRY_COMPARE(previewer.viewer(), QString("other"));
    }

    // The preview window loads as the app loads it, its shortcuts with it.
    void previewWindowLoads()
    {
        QTemporaryDir dir;
        write(dir.filePath("notes.txt"), "hello\n");
        Theme theme(dir.filePath("theme"));
        Translator translator(dir.filePath("language"), dir.path());
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        Previewer previewer;
        previewer.start(dir.filePath("notes.txt"), false, "name");
        QQmlApplicationEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("previewer", &previewer);
        QStringList problems;
        QObject::connect(&engine, &QQmlApplicationEngine::warnings, [&](const QList<QQmlError> &warnings) {
            for (const QQmlError &warning : warnings)
                problems << warning.toString();
        });
        engine.load(QUrl("qrc:/FolioUI/PreviewWindow.qml"));
        QVERIFY2(!engine.rootObjects().isEmpty(), qPrintable(problems.join("\n")));
        QObject *window = engine.rootObjects().first();
        window->setProperty("helpVisible", true);
        QCoreApplication::processEvents();
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join("\n")));
    }

    void previewClosesWhenItsFileIsOpened()
    {
        // Enter and the Open button hand the file to its app, and the preview closes: it stays only when nothing opened.
        QTemporaryDir home;
        write(home.filePath("notes.txt"), "hello\n");
        QStringList asked;
        QString problem;
        Previewer previewer([&](const QString &path) { asked << path; return problem; });
        QSignalSpy opened(&previewer, &Previewer::opened);

        // With nothing shown yet there is nothing to open.
        previewer.open();
        QCOMPARE(asked, QStringList());
        QCOMPARE(opened.count(), 0);

        previewer.start(home.filePath("notes.txt"), false, "name");
        QTRY_COMPARE(previewer.viewer(), QString("text"));
        Theme theme(home.filePath("theme"));
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        QQmlEngine engine;
        QSignalSpy quit(&engine, &QQmlEngine::quit);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        engine.rootContext()->setContextProperty("previewer", &previewer);
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine, QUrl::fromLocalFile(sourceFolder() + "/PreviewWindow.qml"));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        // An app that could not be started leaves the preview where it was.
        problem = "No app is set up to open notes.txt.";
        QTest::ignoreMessage(QtWarningMsg, "No app is set up to open notes.txt.");
        previewer.open();
        QCOMPARE(asked, QStringList{home.filePath("notes.txt")});
        QCOMPARE(opened.count(), 0);
        QCOMPARE(quit.count(), 0);

        problem.clear();
        previewer.open();
        QCOMPARE(asked.size(), 2);
        QCOMPARE(opened.count(), 1);
        QCOMPARE(quit.count(), 1);
    }

    void previewerNamesAFileByWhatItHoldsWhenItsNameSaysNothing()
    {
        // A PDF or a text whose name gives no type is shown as what it holds, read off the UI thread like a text's opening.
        QTemporaryDir dir;
        const QString pdf = dir.filePath("report.download"), notes = dir.filePath("notes"), blob = dir.filePath("blob");
        const QString claimed = dir.filePath("report.zip"), download = dir.filePath("paper.oxQCuj");
        write(pdf, "%PDF-1.4\n1 0 obj\n");
        write(notes, "hello\nworld\n");
        write(download, "");
        write(blob, QByteArray("\0\1\2\3", 4));
        write(claimed, "%PDF-1.4\n1 0 obj\n");
        Previewer previewer;
        previewer.start(pdf, false, "name");
        QCOMPARE(previewer.viewer(), QString("other"));
        QTRY_COMPARE(previewer.viewer(), QString("pdf"));
        QCOMPARE(previewer.item().value("mime").toString(), QString("application/pdf"));
        QCOMPARE(previewer.item().value("kind").toString(), QString("pdf"));
        QCOMPARE(previewer.type(), QMimeDatabase().mimeTypeForName("application/pdf").comment());

        // What it holds is text: its opening is read too.
        previewer.show(notes);
        QTRY_COMPARE(previewer.text(), QString("hello\nworld\n"));
        QCOMPARE(previewer.viewer(), QString("text"));

        // A file shown while still empty and filled since is read again at its next showing.
        previewer.show(download);
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
        QCOMPARE(previewer.viewer(), QString("other"));
        previewer.show(notes);
        write(download, "%PDF-1.4\n1 0 obj\n");
        previewer.show(download);
        QTRY_COMPARE(previewer.viewer(), QString("pdf"));

        // Bytes nothing knows stay a plain file, and a name that said a type is believed.
        for (const QString &plain : {blob, claimed}) {
            previewer.show(plain);
            QThreadPool::globalInstance()->waitForDone();
            QCoreApplication::processEvents();
            QCOMPARE(previewer.viewer(), QString(plain == blob ? "other" : "archive"));
        }
        QCOMPARE(previewer.item().value("mime").toString(), QString("application/zip"));
    }

    // A file with no preview is named, and its extension shown, as written,
    // however much they look like markup.
    void previewWindowDrawsNamesAsPlainText()
    {
        QTemporaryDir dir;
        write(dir.filePath("x.<b>ty"), QByteArray("abc\0def", 7));
        Theme theme(dir.filePath("theme"));
        Translator translator(dir.filePath("language"), dir.path());
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        Previewer previewer;
        previewer.start(dir.filePath("x.<b>ty"), false, "name");
        QQmlApplicationEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("previewer", &previewer);
        engine.load(QUrl("qrc:/FolioUI/PreviewWindow.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QTRY_COMPARE(previewer.viewer(), QString("other"));
        const auto formatOf = [&](const QString &text) {
            int format = -1;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (item->property("text").toString() == text && item->property("textFormat").isValid())
                    format = item->property("textFormat").toInt();
                for (auto *child : item->childItems())
                    walk(child);
            };
            walk(window->contentItem());
            return format;
        };
        QTRY_COMPARE(formatOf("x.<b>ty"), int(Qt::PlainText));
        QTRY_COMPARE(formatOf("<B>TY"), int(Qt::PlainText));
    }

    void previewerShowsOnlyWhatLaysOutQuickly()
    {
        // The preview lays out all it's given on its UI thread, about a
        // third of a millisecond per KB: a long log is cut to its opening
        // part, at the end of a line.
        QTemporaryDir dir;
        QByteArray log;
        for (int i = 0; log.size() < 300 * 1024; ++i)
            log += "line " + QByteArray::number(i) + " of the log\n";
        write(dir.filePath("big.log"), log);
        const QString opening = Previewer::readText(dir.filePath("big.log"));
        QVERIFY(opening.size() <= 128 * 1024);
        QVERIFY(opening.size() > 100 * 1024);
        QVERIFY(opening.endsWith("of the log\n"));

        // Markdown tables cost far more: 16 KB of one kept the preview
        // frozen for 150 ms, and a few MB for many seconds. The text stops
        // at the row where its tables pass 600 cells; prose, and a lone
        // line of | that isn't a table, are left alone.
        QByteArray table = "# Rows\n\n| a | b | c |\n|---|---|---|\n";
        for (int i = 0; i < 5000; ++i)
            table += "| " + QByteArray::number(i) + " | x | y |\n";
        write(dir.filePath("rows.md"), table);
        Previewer previewer;
        previewer.start(dir.filePath("rows.md"), false, "name");
        QTRY_VERIFY(!previewer.text().isEmpty());
        QCOMPARE(previewer.viewer(), QString("markdown"));
        QVERIFY(previewer.text().startsWith("# Rows\n\n| a | b | c |\n|---|---|---|\n| 0 | x | y |\n"));
        QVERIFY(previewer.text().count('|') <= 600);
        QVERIFY(previewer.text().count('|') > 500);
        QVERIFY(previewer.text().endsWith(" | x | y |\n"));
        const QString prose = QString("Words, words.\n").repeated(2000);
        QCOMPARE(Previewer::markdownOpening(prose), prose);
        const QString pipes = QString("|").repeated(2000) + "\nafter\n";
        QCOMPARE(Previewer::markdownOpening(pipes), QString("|").repeated(2000) + "\n");

        // A code example full of | isn't a table: what follows it stays.
        QString code = "# Usage\n\n```\n";
        for (int i = 0; i < 400; ++i)
            code += "a | b | c\n";
        code += "```\n\nThe end.\n";
        QCOMPARE(Previewer::markdownOpening(code, 600), code);

        // Four spaces before ``` make indented code, not a fence, and ~~~
        // doesn't close a ``` fence: the table after either still counts.
        QString rows;
        for (int i = 0; i < 400; ++i)
            rows += "| a | b |\n";
        for (const QString &example : {QString("    ```\n\n"), QString("```\n~~~\n```\n\n")})
            QVERIFY(Previewer::markdownOpening(example + rows, 600).count('|') <= 600);

        // A single line of three-byte characters is cut between characters,
        // never inside one.
        QTemporaryDir unicode;
        write(unicode.filePath("one-line.txt"), QString(50000, QChar(0x20AC)).toUtf8());
        const QString read = Previewer::readText(unicode.filePath("one-line.txt"), 131072);
        QVERIFY(!read.contains(QChar::ReplacementCharacter));
        QCOMPARE(read.size(), 131072 / 3);

        // A longer fence holds shorter ones as code, and only its own length
        // closes it: the table after it still counts.
        QString longFence = "````\n```\nnot a close\n````\n\n";
        for (int i = 0; i < 400; ++i)
            longFence += "| a | b | c |\n";
        QVERIFY(Previewer::markdownOpening(longFence, 600).count('|') <= 600 + 4);
    }

    void previewSharesAnInFlightDecodeAcrossReloads()
    {
        // A window learning its final display scale makes the picture ask
        // for its pixels again while the first decode is still running.
        // That reload must join the decode in flight, not start a second.
        struct GatedImages : QQuickImageProvider {
            GatedImages() : QQuickImageProvider(QQuickImageProvider::Image) {}
            std::atomic<int> reads{0};
            QSemaphore release;
            QImage requestImage(const QString &, QSize *size, const QSize &) override
            {
                if (reads.fetch_add(1) == 0)
                    release.acquire();
                QImage image(200, 100, QImage::Format_RGB32);
                image.fill(Qt::darkCyan);
                *size = image.size();
                return image;
            }
        };
        QTemporaryDir home;
        const QString path = home.filePath("picture.png");
        QImage picture(200, 100, QImage::Format_RGB32);
        picture.fill(Qt::red);
        QVERIFY(picture.save(path));
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        QCOMPARE(thumbnails.load(path, "image/png", 256).size(), QSize(200, 100));
        Theme theme(home.filePath("theme"));
        QQmlEngine engine;
        auto *images = new GatedImages;
        engine.addImageProvider("gated", images);
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        const auto unblock = qScopeGuard([&] { images->release.release(); });
        QQmlComponent stand(&engine);
        stand.setData("import QtQml\n"
                      "QtObject {\n"
                      "    signal changed\n"
                      "    signal opened\n"
                      "    property var item\n"
                      "    property string viewer: 'image'\n"
                      "    property string url: 'image://gated/picture'\n"
                      "    property int count: 1\n"
                      "    property int index: 0\n"
                      "    property string type: 'PNG'\n"
                      "    property string text\n"
                      "}\n",
                      QUrl());
        std::unique_ptr<QObject> preview(stand.create());
        QVERIFY2(preview, qPrintable(stand.errorString()));
        QVERIFY(preview->setProperty("item", QVariantMap{
            {"name", "Picture"}, {"path", path}, {"mime", "image/png"},
            {"size", QFileInfo(path).size()}, {"modified", QFileInfo(path).lastModified()}
        }));
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        engine.rootContext()->setContextProperty("previewer", preview.get());
        QQmlComponent component(&engine, QUrl("qrc:/FolioUI/PreviewWindow.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *view = root->property("view").value<QQuickItem *>();
        QVERIFY(view);
        auto *image = view->property("source").value<QObject *>();
        auto *thumbnail = view->findChild<QQuickItem *>("previewThumbnail");
        QVERIFY(image);
        QVERIFY(thumbnail);
        QTRY_COMPARE(images->reads.load(), 1);
        QTRY_VERIFY(thumbnail->isVisible());
        QCOMPARE(view->property("natural").toSize(), picture.size());
        QCOMPARE(thumbnail->size(), QSizeF(picture.size()));
        // Turning the cache off and on drops and re-requests the image as a
        // scale change does, while leaving its source alone.
        QVERIFY(image->setProperty("cache", false));
        QVERIFY(image->setProperty("cache", true));
        images->release.release();
        QTRY_COMPARE(image->property("status").toInt(), 1);
        QCOMPARE(images->reads.load(), 1);
        QVERIFY(!thumbnail->isVisible());
        QVERIFY(thumbnail->property("source").toUrl().isEmpty());
        QCOMPARE(view->property("natural").toSize(), picture.size());
        QVERIFY(!QFile::exists(home.filePath("cache/normal/" + Thumbnails::cacheKey(path))));
    }

    void previewerStepsThroughTheFolder()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("album");
        write(dir.filePath("a.md"), "# A");
        write(dir.filePath("b.txt"), "b");
        write(dir.filePath("c.pdf"), "%PDF");
        write(dir.filePath(".hidden"), "h");

        Previewer previewer;
        QSignalSpy changed(&previewer, &Previewer::changed);
        previewer.start(dir.filePath("b.txt"), false, "name");
        // Shown at once, before the folder is listed.
        QCOMPARE(previewer.item().value("name").toString(), QString("b.txt"));
        QTRY_COMPARE(previewer.text(), QString("b"));

        // The listing moves the index without touching what's shown, which
        // would restart a playing video.
        const int shown = changed.count();
        QTRY_COMPARE(previewer.count(), 4);
        QCOMPARE(previewer.index(), 2);
        QCOMPARE(changed.count(), shown);
        previewer.previous();
        QCOMPARE(previewer.viewer(), QString("markdown"));
        previewer.previous();
        QCOMPARE(previewer.viewer(), QString("folder"));
        QTRY_COMPARE(previewer.item().value("itemCount").toInt(), 0);
        previewer.previous();
        QCOMPARE(previewer.index(), 0);
        previewer.next();
        previewer.next();
        previewer.next();
        QCOMPARE(previewer.viewer(), QString("pdf"));
        previewer.next();
        QCOMPARE(previewer.index(), 3);

        // Folio pointing at a sibling keeps the list; another folder starts over.
        previewer.show(dir.filePath("a.md"));
        QCOMPARE(previewer.index(), 1);
        QCOMPARE(previewer.count(), 4);
        QTemporaryDir other;
        write(other.filePath("x.txt"), "x");
        write(other.filePath("y.txt"), "y");
        previewer.show(other.filePath("y.txt"));
        QCOMPARE(previewer.count(), 1);
        QCOMPARE(previewer.index(), 0);
        QTRY_COMPARE(previewer.count(), 2);
        QCOMPARE(previewer.index(), 1);
        QVERIFY(changed.count() > 0);
    }

    void previewerReadsOffTheUiThread()
    {
        // A big folder, or any file on a slow mount, would hold up the
        // window for as long as reading it takes, so an item shows at once
        // and its text, or a folder's count and first pictures, follow.
        QTemporaryDir dir;
        write(dir.filePath("notes.txt"), "hello");
        QDir(dir.path()).mkdir("album");
        write(dir.filePath("album/a.jpg"), "x");
        Previewer previewer;
        previewer.start(dir.filePath("notes.txt"), false, "name");
        QCOMPARE(previewer.text(), QString());
        QTRY_COMPARE(previewer.text(), QString("hello"));
        previewer.show(dir.filePath("album"));
        QCOMPARE(previewer.item().value("itemCount").toInt(), -1);
        QTRY_COMPARE(previewer.item().value("itemCount").toInt(), 1);

        // What's read for an item left behind is dropped.
        previewer.show(dir.filePath("notes.txt"));
        previewer.show(dir.filePath("album"));
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
        QCOMPARE(previewer.text(), QString());
    }

    void previewerCountsHiddenFilesWhenTheyShow()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("dots");
        write(dir.filePath("dots/.config"), "c");

        // The first folder shown counts what Folio's tile counts.
        Previewer previewer;
        previewer.start(dir.filePath("dots"), true, "name");
        QTRY_COMPARE(previewer.item().value("itemCount").toInt(), 1);
    }

    void previewerPeeksIntoFolders()
    {
        // A folder's first pictures are for the preview window, so its item
        // has them and the folder model's (which never fills them) doesn't.
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("album");
        write(dir.filePath("album/a.jpg"), "x");
        Previewer previewer;
        previewer.start(dir.filePath("album"), false, "name");
        QTRY_COMPARE(previewer.item().value("peek").toStringList(), QStringList({dir.filePath("album/a.jpg")}));
        QVERIFY(!FolderModel::toMap(FolderModel::Entry()).contains("peek"));
    }

    void folderKeyboardScrolls_data()
    {
        QTest::addColumn<QString>("viewType");
        QTest::newRow("grid") << QString("FolderGrid");
        QTest::newRow("list") << QString("FolderList");
        QTest::newRow("columns") << QString("FolderColumns");
    }

    void folderKeyboardScrolls()
    {
        QFETCH(QString, viewType);
        QTemporaryDir home;
        QVERIFY(QDir(home.path()).mkdir("files"));
        QVERIFY(QDir(home.path()).mkdir("empty"));
        for (int i = 0; i < 80; ++i)
            write(home.filePath(QString("files/file-%1.txt").arg(i, 2, 10, QLatin1Char('0'))), "x");
        Backend backend(home.path());
        backend.navigate(home.filePath("files"));
        QTRY_COMPARE(backend.folder()->rowCount(), 80);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(QString(R"(
            import QtQuick
            Window {
                width: 600; height: 480; visible: true
                property alias cursor: folderView.currentIndex
                %1 { id: folderView; anchors.fill: parent; Component.onCompleted: focusView() }
                function letGo() { folderView.letGo() }
                function cursorInView() {
                    const item = folderView.menuAnchor()
                    const y = item ? item.mapToItem(null, 0, 0).y : -1
                    return y >= 0 && y + item.height <= height
                }
            }
        )").arg(viewType).toUtf8(), QUrl::fromLocalFile(sourceFolder() + "/KeyboardScrollTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        const auto cursorInView = [&] {
            QVariant inView;
            QMetaObject::invokeMethod(root.get(), "cursorInView", Q_RETURN_ARG(QVariant, inView));
            return inView.toBool();
        };
        // Thirty presses take the cursor well past the fold in every view.
        for (int i = 0; i < 30; ++i) {
            QTest::keyClick(window, Qt::Key_Down);
            QTRY_VERIFY(cursorInView());
        }
        QVERIFY(root->property("cursor").toInt() >= 29);

        // Page Down moves a screenful (more than one row, keeping the
        // cursor in sight), Page Up as far back, and both stop at the ends.
        root->setProperty("cursor", 0);
        QTRY_VERIFY(cursorInView());
        const int before = 0;
        QTest::keyClick(window, Qt::Key_PageDown);
        const int paged = root->property("cursor").toInt() - before;
        QVERIFY2(paged > 1, qPrintable(QString::number(paged)));
        QTRY_VERIFY(cursorInView());
        QCOMPARE(backend.folder()->selectedCount(), 1);
        QTest::keyClick(window, Qt::Key_PageUp);
        QCOMPARE(root->property("cursor").toInt(), before);
        QTRY_VERIFY(cursorInView());
        for (int i = 0; i < 80; ++i)
            QTest::keyClick(window, Qt::Key_PageDown);
        QCOMPARE(root->property("cursor").toInt(), 79);
        // With Shift, it selects the way there.
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ShiftModifier);
        QCOMPARE(backend.folder()->selectedCount(), paged + 1);
        for (int i = 0; i < 80; ++i)
            QTest::keyClick(window, Qt::Key_PageUp);
        QCOMPARE(root->property("cursor").toInt(), 0);
        QTRY_VERIFY(cursorInView());

        // Let go of (a click on empty space), Shift+Page Down selects from
        // the first item on, and again keeps what it selected.
        QMetaObject::invokeMethod(root.get(), "letGo");
        QCOMPARE(root->property("cursor").toInt(), -1);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ShiftModifier);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ShiftModifier);
        QCOMPARE(root->property("cursor").toInt(), 2 * paged);
        QCOMPARE(backend.folder()->selectedCount(), 2 * paged + 1);

        // Home and End jump to the first and last items; with Shift they extend
        // the selection from the anchor.
        FolderModel *folder = backend.folder();
        QTest::keyClick(window, Qt::Key_End);
        QCOMPARE(root->property("cursor").toInt(), 79);
        QCOMPARE(folder->selectedCount(), 1);
        QVERIFY(folder->isSelected(79));
        QTRY_VERIFY(cursorInView());

        QTest::keyClick(window, Qt::Key_Home);
        QCOMPARE(root->property("cursor").toInt(), 0);
        QCOMPARE(folder->selectedCount(), 1);
        QVERIFY(folder->isSelected(0));
        QTRY_VERIFY(cursorInView());

        root->setProperty("cursor", 10);
        QTest::keyClick(window, Qt::Key_End, Qt::ShiftModifier);
        QCOMPARE(root->property("cursor").toInt(), 79);
        QCOMPARE(folder->selectedCount(), 70);
        QVERIFY(!folder->isSelected(9));
        QVERIFY(folder->isSelected(10));
        QVERIFY(folder->isSelected(79));
        QTRY_VERIFY(cursorInView());

        QTest::keyClick(window, Qt::Key_Home, Qt::ShiftModifier);
        QCOMPARE(root->property("cursor").toInt(), 0);
        QCOMPARE(folder->selectedCount(), 11);
        QVERIFY(folder->isSelected(0));
        QVERIFY(folder->isSelected(10));
        QVERIFY(!folder->isSelected(11));
        QTRY_VERIFY(cursorInView());

        // Already at 0 with a range selected, Home collapses the selection to 0.
        QTest::keyClick(window, Qt::Key_Home);
        QCOMPARE(root->property("cursor").toInt(), 0);
        QCOMPARE(folder->selectedCount(), 1);
        QVERIFY(folder->isSelected(0));
        QTRY_VERIFY(cursorInView());

        // With no cursor, Shift+End selects from the first item to the last.
        QMetaObject::invokeMethod(root.get(), "letGo");
        QTest::keyClick(window, Qt::Key_End, Qt::ShiftModifier);
        QCOMPARE(root->property("cursor").toInt(), 79);
        QCOMPARE(folder->selectedCount(), 80);

        // Modified Home/End (Ctrl+Home, Ctrl+End) are left alone.
        root->setProperty("cursor", 10);
        QTest::keyClick(window, Qt::Key_Home, Qt::ControlModifier);
        QCOMPARE(root->property("cursor").toInt(), 10);
        QTest::keyClick(window, Qt::Key_End, Qt::ControlModifier);
        QCOMPARE(root->property("cursor").toInt(), 10);

        // Empty folder: Home and End stay harmless.
        backend.navigate(home.filePath("empty"));
        QTRY_COMPARE(folder->rowCount(), 0);
        QMetaObject::invokeMethod(root.get(), "letGo");
        QTest::keyClick(window, Qt::Key_Home);
        QTest::keyClick(window, Qt::Key_End);
        QTest::keyClick(window, Qt::Key_Home, Qt::ShiftModifier);
        QTest::keyClick(window, Qt::Key_End, Qt::ShiftModifier);
        QCOMPARE(root->property("cursor").toInt(), -1);
        QCOMPARE(folder->selectedCount(), 0);
    }

    void altHomeStillGoesHomeInFolderPane_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::newRow("columns") << QString("columns");
        QTest::newRow("list") << QString("list");
        QTest::newRow("grid") << QString("grid");
    }

    void altHomeStillGoesHomeInFolderPane()
    {
        QFETCH(QString, mode);
        QTemporaryDir home, plugins;
        QVERIFY(QDir(home.path()).mkdir("sub"));
        for (int i = 0; i < 10; ++i)
            write(home.filePath(QString("sub/item-%1.txt").arg(i)), "x");
        Backend backend(home.path());
        Theme theme(home.filePath("theme"));
        Places places(home.path());
        FileOps fileOps;
        Plugins bundled("en", {plugins.path()}, home.filePath("folio.conf"));
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", &bundled);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("places", &places);
        QQmlComponent component(&engine);
        component.setData(QString(R"(
            import QtQuick
            import QtQuick.Controls
            ApplicationWindow {
                width: 900; height: 620; visible: true
                property string viewMode: "%1"
                property real zoom: 1
                property bool split: false
                property bool helpVisible: false
                property var activePane: null
                function raise() {}
                function requestActivate() {}
                FolderPane { id: pane; anchors.fill: parent; focus: true }
                Component.onCompleted: activePane = pane
                readonly property var paneItem: pane
            }
        )").arg(mode).toUtf8(), QUrl::fromLocalFile(sourceFolder() + "/AltHomeTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        auto *pane = root->property("paneItem").value<QObject *>();
        backend.navigate(home.filePath("sub"));
        QTRY_COMPARE(backend.folder()->count(), 10);
        QVERIFY(QMetaObject::invokeMethod(pane, "focusView"));

        QTest::keyClick(window, Qt::Key_End);
        QCOMPARE(pane->property("currentIndex").toInt(), 9);

        // Alt+Home must still trigger FolderPane's Go Home shortcut.
        QTest::keyClick(window, Qt::Key_Home, Qt::AltModifier);
        QTRY_COMPARE(backend.path(), home.path());
    }

    // The list's keys for its tree, as the Finder's: → opens a folder in
    // place, then steps into it; ← steps back out to the folder, closes it,
    // and from the top goes up a folder. A click on a folder's arrow opens
    // or closes it.
    void listWalksItsTree()
    {
        QTemporaryDir home;
        QDir(home.path()).mkpath("files/alpha");
        write(home.filePath("files/alpha/inside.txt"), "x");
        write(home.filePath("files/beside.txt"), "x");
        Backend backend(home.path());
        backend.navigate(home.filePath("files"));
        QTRY_COMPARE(backend.folder()->rowCount(), 2);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                width: 700; height: 300; visible: true
                property alias cursor: folderView.currentIndex
                FolderList { id: folderView; anchors.fill: parent; Component.onCompleted: focusView() }
                function clickRow(row, modifiers) { folderView.itemAtIndex(row).clicked(modifiers) }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ListTreeTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        FolderModel *folder = backend.folder();
        root->setProperty("cursor", 0);

        QTest::keyClick(window, Qt::Key_Right);
        QTRY_COMPARE(folder->rowCount(), 3);
        QVERIFY(folder->isExpanded(0));
        QCOMPARE(root->property("cursor").toInt(), 0);
        QTest::keyClick(window, Qt::Key_Right);
        QCOMPARE(root->property("cursor").toInt(), 1);
        QCOMPARE(folder->get(1).value("name").toString(), QString("inside.txt"));
        QTest::keyClick(window, Qt::Key_Left);
        QCOMPARE(root->property("cursor").toInt(), 0);
        QTest::keyClick(window, Qt::Key_Left);
        QCOMPARE(folder->rowCount(), 2);
        QVERIFY(!folder->isExpanded(0));
        QCOMPARE(backend.path(), home.filePath("files"));

        // The arrow, at the row's start, opens it too, without moving into it.
        QTest::mouseClick(window, Qt::LeftButton, {}, QPoint(13, 16));
        QTRY_COMPARE(folder->rowCount(), 3);
        QCOMPARE(backend.path(), home.filePath("files"));
        QTest::mouseClick(window, Qt::LeftButton, {}, QPoint(13, 16));
        QTRY_COMPARE(folder->rowCount(), 2);

        // From the top, ← goes up a folder, as before.
        QTest::keyClick(window, Qt::Key_Left);
        QTRY_COMPARE(backend.path(), home.path());

        // Rows a folder opening lists above the cursor move its row, not
        // the cursor: what's selected stays selected.
        backend.navigate(home.filePath("files"));
        QTRY_COMPARE(folder->rowCount(), 2);
        root->setProperty("cursor", 1);
        folder->selectRange(0, 1, false);
        QCOMPARE(folder->selectedCount(), 2);
        folder->setExpanded(0, true);
        QTRY_COMPARE(folder->rowCount(), 3);
        QCOMPARE(root->property("cursor").toInt(), 2);
        QCOMPARE(folder->get(2).value("name").toString(), QString("beside.txt"));
        QCOMPARE(folder->selectedCount(), 2);

        // The range's start keeps to its own item too, though the folder
        // opened between it and the cursor: a Shift-click then selects from
        // it, not from where its row was.
        folder->setExpanded(0, false);
        QCOMPARE(folder->rowCount(), 2);
        QDir(home.path()).mkpath("files/beta");
        write(home.filePath("files/beta/in-beta.txt"), "x");
        QTRY_COMPARE(folder->rowCount(), 3);
        // alpha, beta, beside.txt: start on alpha, Shift-click beside.txt.
        QMetaObject::invokeMethod(root.get(), "clickRow", Q_ARG(QVariant, 0), Q_ARG(QVariant, 0));
        QMetaObject::invokeMethod(root.get(), "clickRow", Q_ARG(QVariant, 2), Q_ARG(QVariant, int(Qt::ShiftModifier)));
        QCOMPARE(folder->selectedCount(), 3);
        folder->setExpanded(1, true);
        QTRY_COMPARE(folder->rowCount(), 4);
        // alpha, beta, in-beta.txt, beside.txt: Shift-click in-beta.txt
        // selects alpha through it.
        QMetaObject::invokeMethod(root.get(), "clickRow", Q_ARG(QVariant, 2), Q_ARG(QVariant, int(Qt::ShiftModifier)));
        QCOMPARE(folder->selectedCount(), 3);
        QVERIFY(folder->isSelected(0));
        QVERIFY(!folder->isSelected(3));
    }

    // Renamed inside a folder opened in the list's tree, an item stays
    // selected under its new name, wherever that sorts it.
    // Ctrl+= and Ctrl+-, Ctrl+scroll and Ctrl+0 size the list's rows as
    // they do the grid's tiles: one size step for the pane, both views.
    void listRowsFollowTheSizeStep()
    {
        QTemporaryDir home, plugins;
        QDir(home.path()).mkpath("files");
        for (const char *name : {"a.txt", "b.txt", "c.txt"})
            write(home.filePath(QString("files/") + name), "x");
        Backend backend(home.path());
        Theme theme(home.filePath("theme"));
        Places places(home.path());
        FileOps fileOps;
        Plugins bundled("en", {plugins.path()}, home.filePath("folio.conf"));
        Translator translator(home.filePath("language"), home.path());
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", &bundled);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("places", &places);
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import QtQuick.Controls
            ApplicationWindow {
                width: 900; height: 620; visible: true
                property string viewMode: "list"
                property real zoom: 1
                property bool split: false
                property bool helpVisible: false
                property var activePane: null
                function raise() {}
                function requestActivate() {}
                FolderPane { id: pane; anchors.fill: parent; focus: true }
                Component.onCompleted: activePane = pane
                readonly property var paneItem: pane
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ListSizeTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *pane = root->property("paneItem").value<QObject *>();
        backend.navigate(home.filePath("files"));
        QTRY_COMPARE(backend.folder()->count(), 3);
        QVERIFY(QMetaObject::invokeMethod(pane, "focusView"));
        QTest::keyClick(window, Qt::Key_Down);
        QQuickItem *list = nullptr;
        for (auto *item : root->findChildren<QQuickItem *>())
            if (item->metaObject()->indexOfProperty("rowHeight") >= 0)
                list = item;
        QVERIFY(list);
        const auto rowHeight = [&] {
            auto *row = list->property("currentItem").value<QQuickItem *>();
            return row ? row->height() : 0.0;
        };
        QTRY_COMPARE(rowHeight(), 32.0);

        QTest::keyClick(window, Qt::Key_Equal, Qt::ControlModifier);
        QTRY_COMPARE(rowHeight(), 40.0);
        const QPointF middle(list->width() / 2, list->height() / 2);
        QWheelEvent up(list->mapToScene(middle), list->mapToScene(middle), QPoint(), QPoint(0, 240), Qt::NoButton,
                       Qt::ControlModifier, Qt::NoScrollPhase, false);
        QGuiApplication::sendEvent(window, &up);
        QTRY_COMPARE(rowHeight(), 64.0);
        QCOMPARE(root->property("zoom").toReal(), 2.0);
        // The biggest step is the last.
        QTest::keyClick(window, Qt::Key_Equal, Qt::ControlModifier);
        QCOMPARE(root->property("zoom").toReal(), 2.0);
        QTest::keyClick(window, Qt::Key_0, Qt::ControlModifier);
        QTRY_COMPARE(rowHeight(), 32.0);
        QTest::keyClick(window, Qt::Key_Minus, Qt::ControlModifier);
        QTRY_COMPARE(rowHeight(), 24.0);
    }

    void listKeepsARenamedNestedItemSelected()
    {
        QTemporaryDir home, plugins;
        QDir(home.path()).mkpath("files/alpha");
        for (const char *name : {"a.txt", "b.txt", "c.txt"})
            write(home.filePath(QString("files/alpha/") + name), "x");
        Backend backend(home.path());
        Theme theme(home.filePath("theme"));
        Places places(home.path());
        FileOps fileOps;
        Plugins bundled("en", {plugins.path()}, home.filePath("folio.conf"));
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("plugins", &bundled);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("places", &places);
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import QtQuick.Controls
            ApplicationWindow {
                width: 900; height: 620; visible: true
                property string viewMode: "list"
                property real zoom: 1
                property bool split: false
                property bool helpVisible: false
                property var activePane: null
                function raise() {}
                function requestActivate() {}
                FolderPane { id: pane; anchors.fill: parent; focus: true }
                Component.onCompleted: activePane = pane
                readonly property var paneItem: pane
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/RenameNestedTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *pane = root->property("paneItem").value<QObject *>();
        QVERIFY(pane);
        QVERIFY(QMetaObject::invokeMethod(pane, "focusView"));
        FolderModel *folder = backend.folder();
        backend.navigate(home.filePath("files"));
        QTRY_COMPARE(folder->count(), 1);
        folder->setExpanded(0, true);
        QTRY_COMPARE(folder->count(), 4);
        const auto cursor = [&] { return pane->property("current").toMap().value("path").toString(); };
        QVERIFY(QMetaObject::invokeMethod(pane, "focusView"));
        QTest::keyClick(window, Qt::Key_Down);
        QTRY_COMPARE(cursor(), home.filePath("files/alpha/a.txt"));

        // a.txt renamed to z.txt sorts last: the cursor goes with it.
        QCOMPARE(fileOps.rename(home.filePath("files/alpha/a.txt"), "z.txt"), QString());
        QTRY_COMPARE_WITH_TIMEOUT(cursor(), home.filePath("files/alpha/z.txt"), 3000);
        QCOMPARE(folder->get(folder->indexOfPath(home.filePath("files/alpha/z.txt"))).value("selected").toBool(), true);
        QCOMPARE(folder->selectedCount(), 1);

        // The preview stepping to a file in the opened folder moves the
        // cursor to its row, so ↑ and ↓ step from there; one outside the
        // folder shown leaves it be.
        backend.previewSaid(home.filePath("files/alpha/b.txt"));
        QTRY_COMPARE(cursor(), home.filePath("files/alpha/b.txt"));
        backend.previewSaid(home.filePath("elsewhere/x.txt"));
        QCOMPARE(cursor(), home.filePath("files/alpha/b.txt"));
    }

    // Right-click selects the item under the pointer in a scrolled view too,
    // not one as far further on as the view is scrolled (#129): the menu
    // acted on another file.
    void rightClickPicksTheItemUnderItWhenScrolled_data()
    {
        QTest::addColumn<QString>("viewType");
        QTest::newRow("grid") << QString("FolderGrid");
        QTest::newRow("list") << QString("FolderList");
        QTest::newRow("columns") << QString("FolderColumns");
    }

    void rightClickPicksTheItemUnderItWhenScrolled()
    {
        QFETCH(QString, viewType);
        QTemporaryDir home;
        QVERIFY(QDir(home.path()).mkdir("files"));
        for (int i = 0; i < 80; ++i)
            write(home.filePath(QString("files/file-%1.txt").arg(i, 2, 10, QLatin1Char('0'))), "x");
        Backend backend(home.path());
        backend.navigate(home.filePath("files"));
        QTRY_COMPARE(backend.folder()->rowCount(), 80);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(QString(R"(
            import QtQuick
            Window {
                width: 600; height: 400; visible: true
                property alias cursor: folderView.currentIndex
                property string menuFor: ""
                %1 { id: folderView; anchors.fill: parent; Component.onCompleted: focusView()
                     onContextMenu: (item, folder, at) => menuFor = item ? item.name : "" }
                // The item drawn at a point of the window.
                function nameAt(x, y) {
                    const views = []
                    const walk = (item) => {
                        if (item.model === backend.folder && item.indexAt !== undefined) views.push(item)
                        for (const child of item.children) walk(child)
                    }
                    walk(folderView)
                    const view = views[0]
                    const p = view.mapFromItem(null, x, y)
                    const index = view.indexAt(p.x + view.contentX, p.y + view.contentY)
                    return index >= 0 ? backend.folder.get(index).name : ""
                }
            }
        )").arg(viewType).toUtf8(), QUrl::fromLocalFile(sourceFolder() + "/RightClickTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        // Scrolled well down, by putting the cursor far on.
        root->setProperty("cursor", 60);
        // In the columns, in the column of the folder shown, after its parent's.
        const QPoint at(viewType == "FolderColumns" ? 390 : 200, window->height() / 2);
        QVariant expected;
        // Once the view has scrolled to the cursor and drawn what's there.
        QTRY_VERIFY((QMetaObject::invokeMethod(root.get(), "nameAt", Q_RETURN_ARG(QVariant, expected), Q_ARG(QVariant, at.x()), Q_ARG(QVariant, at.y())),
                     !expected.toString().isEmpty()));
        QTest::mouseClick(window, Qt::RightButton, {}, at);
        QTRY_COMPARE(root->property("menuFor").toString(), expected.toString());
    }

    // The columns' own right-click handlers, for a folder on the way here
    // and for what's inside the selected folder, pick what's under the
    // pointer in a scrolled column too, and say the folder it's in.
    void columnsRightClickPicksTheItemUnderItWhenScrolled()
    {
        QTemporaryDir home;
        for (int i = 0; i < 60; ++i)
            QDir(home.path()).mkpath(QString("many/d%1").arg(i, 2, 10, QLatin1Char('0')));
        QDir(home.path()).mkpath("many/d50/inner");
        for (int i = 0; i < 60; ++i)
            write(home.filePath(QString("many/d50/inner/file-%1.txt").arg(i, 2, 10, QLatin1Char('0'))), "x");
        Backend backend(home.path());
        backend.navigate(home.filePath("many/d50"));
        QTRY_COMPARE(backend.folder()->rowCount(), 1);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                width: 1000; height: 400; visible: true
                property alias cursor: folderView.currentIndex
                property string menuFor: ""
                FolderColumns { id: folderView; anchors.fill: parent; Component.onCompleted: focusView()
                     onContextMenu: (item, folder, at) => menuFor = (item ? item.name : "") + " in " + folder }
                // The columns, by the folder each shows.
                function views() {
                    const found = []
                    const walk = (item) => {
                        if (item.indexAt !== undefined && item.model && item.model.path !== undefined) found.push(item)
                        for (const child of item.children) walk(child)
                    }
                    walk(folderView)
                    return found
                }
                // Whether the columns of these folders have read their rows.
                function loaded(suffixes) {
                    return suffixes.every(suffix => views().some(view =>
                        view.model.path.endsWith(suffix) && !view.model.loading && view.count > 0))
                }
                function scroll(suffix, y) {
                    for (const view of views())
                        if (view.model.path.endsWith(suffix)) view.contentY = y
                }
                // What's drawn at a point of the window, and in which folder.
                function nameAt(x, y) {
                    for (const view of views()) {
                        const p = view.mapFromItem(null, x, y)
                        if (p.x < 0 || p.y < 0 || p.x >= view.width || p.y >= view.height || !view.visible)
                            continue
                        const index = view.indexAt(p.x + view.contentX, p.y + view.contentY)
                        return index >= 0 ? view.model.get(index).name + " in " + view.model.path : ""
                    }
                    return ""
                }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ColumnsRightClickTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        // Inner selected: many's column, scrolled to d50, then d50's, then
        // inner's, scrolled down too.
        root->setProperty("cursor", 0);
        // Each column reads its folder on its own: both are waited for.
        const auto loaded = [&] {
            QVariant done;
            QMetaObject::invokeMethod(root.get(), "loaded", Q_RETURN_ARG(QVariant, done),
                                      Q_ARG(QVariant, QStringList({"/many", "/inner"})));
            return done.toBool();
        };
        QTRY_VERIFY(loaded());
        QMetaObject::invokeMethod(root.get(), "scroll", Q_ARG(QVariant, "/inner"), Q_ARG(QVariant, 600));
        const auto nameAt = [&](const QPoint &at) {
            QVariant name;
            QMetaObject::invokeMethod(root.get(), "nameAt", Q_RETURN_ARG(QVariant, name), Q_ARG(QVariant, at.x()), Q_ARG(QVariant, at.y()));
            return name.toString();
        };
        // A folder on the way here (many, column 2 after home's) and what's
        // inside the selected folder (the last column).
        for (const QPoint at : {QPoint(390, 200), QPoint(910, 200)}) {
            QTRY_VERIFY(!nameAt(at).isEmpty());
            const QString expected = nameAt(at);
            root->setProperty("menuFor", QString());
            QTest::mouseClick(window, Qt::RightButton, {}, at);
            QTRY_COMPARE(root->property("menuFor").toString(), expected);
        }
    }

    void gridBandHitsTheTilesBothWays()
    {
        // The rubber band's hit areas sit where the grid put the tiles, also
        // mirrored with a width the columns don't divide evenly.
        QTemporaryDir home;
        for (const char *name : {"a", "b", "c", "d", "e", "f", "g"})
            write(home.filePath(name), "x");
        Backend backend(home.path());
        backend.navigate(home.path());
        QTRY_COMPARE(backend.folder()->rowCount(), 7);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData("import QtQuick\n"
                          "Window {\n"
                          "    property bool mirrored\n"
                          "    width: 1003; height: 600; visible: true\n"
                          "    Item { anchors.fill: parent\n"
                          "        LayoutMirroring.enabled: mirrored; LayoutMirroring.childrenInherit: true\n"
                          "        FolderGrid { id: grid; anchors.fill: parent } }\n"
                          "    function misplaced() {\n"
                          "        grid.forceLayout()\n"
                          "        const band = Array.from(grid.children).concat(Array.from(grid.contentItem.children))\n"
                          "                          .find(child => child.rectOf !== undefined)\n"
                          "        const off = []\n"
                          "        for (let i = 0; i < grid.count; ++i) {\n"
                          "            if (!grid.itemAtIndex(i)) return 'no tile ' + i\n"
                          "            const at = grid.itemAtIndex(i).mapToItem(band, 14, 12)\n"
                          "            if (band.rectOf(i).x !== at.x || band.rectOf(i).y !== at.y)\n"
                          "                off.push(i + ': ' + band.rectOf(i).x + ',' + band.rectOf(i).y + ' not ' + at.x + ',' + at.y)\n"
                          "        }\n"
                          "        return grid.count + (off.length ? ' ' + off.join('; ') : '')\n"
                          "    }\n"
                          "}\n",
                          QUrl::fromLocalFile(sourceFolder() + "/GridBandTest.qml"));
        for (const bool mirrored : {false, true}) {
            std::unique_ptr<QObject> window(component.createWithInitialProperties({{"mirrored", mirrored}}));
            QVERIFY2(window, qPrintable(component.errorString()));
            auto misplaced = [&] {
                QVariant result;
                QMetaObject::invokeMethod(window.get(), "misplaced", Q_RETURN_ARG(QVariant, result));
                return result.toString();
            };
            QTRY_COMPARE(misplaced(), QString("7"));
        }
    }

    void gridBandStartsBetweenTiles()
    {
        // A band can start in the padding between two tiles, not only past
        // the last one: in a full folder that's all the empty space there is.
        QTemporaryDir home;
        for (const char *name : {"a", "b", "c", "d", "e", "f", "g"})
            write(home.filePath(name), "x");
        Backend backend(home.path());
        backend.navigate(home.path());
        QTRY_COMPARE(backend.folder()->rowCount(), 7);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        // Five columns of 200 by 192, each tile drawn at 14..186 across.
        component.setData("import QtQuick\n"
                          "Window { width: 1000; height: 600; visible: true\n"
                          "    FolderGrid { anchors.fill: parent } }\n",
                          QUrl::fromLocalFile(sourceFolder() + "/GridBandStartTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));

        // From between a and b, over b, c and g below b.
        QTest::mousePress(window, Qt::LeftButton, {}, QPoint(200, 100));
        for (int step = 1; step <= 10; ++step)
            QTest::mouseMove(window, QPoint(200 + step * 30, 100 + step * 15));
        QTest::mouseRelease(window, Qt::LeftButton, {}, QPoint(500, 250));
        QStringList names;
        for (const QString &path : backend.folder()->selectedPaths())
            names << QFileInfo(path).fileName();
        names.sort();
        QCOMPARE(names, QStringList({"b", "c", "g"}));

        // A click on a tile's picture still picks that tile.
        QTest::mouseClick(window, Qt::LeftButton, {}, QPoint(100, 60));
        QTRY_COMPARE(backend.folder()->selectedPaths(), QStringList({home.filePath("a")}));
    }

    void folderViewsKeepNoCacheBuffer_data()
    {
        QTest::addColumn<QString>("pane");
        QTest::newRow("grid") << QString("FolderGrid");
        QTest::newRow("list") << QString("FolderList");
        QTest::newRow("columns") << QString("FolderColumns");
    }

    void folderViewsKeepNoCacheBuffer()
    {
        // An idle window draws no frames offscreen, so this checks the cause
        // instead: Qt's pause before filling a cache buffer can leave it drawing.
        QFETCH(QString, pane);
        QTemporaryDir home;
        QVERIFY(QDir(home.path()).mkpath("a/b"));
        Backend backend(home.path());
        backend.navigate(home.filePath("a"));
        QTRY_COMPARE(backend.folder()->rowCount(), 1);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData(QString(R"(
            import QtQuick
            Window {
                width: 800; height: 300; visible: true
                %1 { id: pane; anchors.fill: parent }
                function buffersIn(item) {
                    const own = item instanceof ListView || item instanceof GridView ? [item.cacheBuffer] : []
                    return own.concat(...Array.from(item.children, child => buffersIn(child)))
                }
                function buffers() { return buffersIn(pane) }
            }
        )").arg(pane).toUtf8(), QUrl::fromLocalFile(sourceFolder() + "/CacheBufferTest.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        const auto buffers = [&] {
            QVariant found;
            QMetaObject::invokeMethod(root.get(), "buffers", Q_RETURN_ARG(QVariant, found));
            return found.toList();
        };
        QTRY_COMPARE(buffers().size(), pane == "FolderColumns" ? 3 : 1);
        QCOMPARE(buffers(), QVariantList(buffers().size(), 0));
    }

    void previewerStepsByRowOnItsOwn()
    {
        QTemporaryDir dir;
        write(dir.filePath("a.png"), "a");
        write(dir.filePath("b.png"), "b");
        write(dir.filePath("c.png"), "c");

        // Without a Folio window to ask for the row above or below, ↑ and ↓
        // fall back to the previous and next file.
        Previewer previewer;
        previewer.start(dir.filePath("b.png"), false, "name");
        QTRY_COMPARE(previewer.count(), 3);
        QCOMPARE(previewer.index(), 1);
        previewer.stepRow(1);
        QCOMPARE(previewer.index(), 2);
        previewer.stepRow(1);
        QCOMPARE(previewer.index(), 2);
        previewer.stepRow(-1);
        previewer.stepRow(-1);
        QCOMPARE(previewer.index(), 0);
    }

    void previewerLetsArrowsGoUntilFolioHasStepped()
    {
        QTemporaryDir dir;
        for (const char *name : {"a.png", "b.png", "c.png", "d.png"})
            write(dir.filePath(name), "x");

        Previewer previewer;
        previewer.connectToFolio(false);
        QSignalSpy reported(&previewer, &Previewer::reported);
        previewer.start(dir.filePath("a.png"), false, "name");
        QTRY_COMPARE(previewer.count(), 4);

        // ↓ then → and ↓ before Folio answers: they're let go, rather than
        // taken from a.png (undoing the move) or replayed past c.png before
        // it's been looked at.
        previewer.stepRow(1);
        previewer.next();
        previewer.stepRow(1);
        QCOMPARE(reported.count(), 1);
        QCOMPARE(reported.at(0).at(0).toString(), QString("step 1"));
        previewer.receive(dir.filePath("c.png"));
        previewer.receive("stepped");
        QCOMPARE(previewer.index(), 2);
        QCOMPARE(reported.count(), 1);
        // Once it has, the arrows are taken from where Folio moved to.
        previewer.next();
        QCOMPARE(previewer.index(), 3);
        QCOMPARE(reported.count(), 2);
        QCOMPARE(reported.at(1).at(0).toString(), QFileInfo(dir.filePath("d.png")).absoluteFilePath());

        // At the last row Folio doesn't move, and only says it has stepped.
        previewer.stepRow(1);
        previewer.receive("stepped");
        QCOMPARE(previewer.index(), 3);
        previewer.previous();
        QCOMPARE(previewer.index(), 2);

        // A reply that never comes stills the arrows for a moment only.
        previewer.stepRow(-1);
        previewer.previous();
        QCOMPARE(previewer.index(), 2);
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            if (previewer.index() == 2)
                previewer.previous();
            return previewer.index() == 1;
        }()), 2500);
    }

    void previewerSaysWhileItReadsText()
    {
        QTemporaryDir dir;
        write(dir.filePath("long.txt"), QByteArray(4096, 'x'));
        write(dir.filePath("b.png"), "b");

        Previewer previewer;
        previewer.start(dir.filePath("long.txt"), false, "name");
        QVERIFY(previewer.readingText());
        QTRY_VERIFY(!previewer.readingText());
        QCOMPARE(previewer.text().size(), 4096);
        previewer.show(dir.filePath("b.png"));
        QVERIFY(!previewer.readingText());

        // A file its name gives no type might be a long text too, until
        // what it holds has been read.
        write(dir.filePath("NOTES"), QByteArray(4096, 'x'));
        previewer.show(dir.filePath("NOTES"));
        QVERIFY(previewer.readingText());
        QTRY_VERIFY(!previewer.readingText());
        QCOMPARE(previewer.viewer(), QString("text"));
    }

    void archivesListTheirNames()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("files/sub dir");
        write(dir.filePath("files/sub dir/a b.txt"), "x");
        // bsdtar escapes a backslash in what it lists (a zip would take it for a folder).
        write(dir.filePath("files/café \\ two.txt"), "x");
        QCOMPARE(QProcess::execute("bsdtar", {"-cf", dir.filePath("project.tar"), "-C", dir.filePath("files"), "sub dir", "café \\ two.txt"}), 0);
        const QString names = "sub dir/\nsub dir/a b.txt\ncafé \\ two.txt";

        Backend backend(dir.path());
        backend.describe({{"path", dir.filePath("project.tar")}, {"kind", "archive"}, {"mime", "application/x-tar"}});
        QTRY_COMPARE(backend.details().value("text").toString(), names);
        Previewer previewer;
        previewer.start(dir.filePath("project.tar"), false, "name");
        QCOMPARE(previewer.viewer(), QString("archive"));
        QTRY_COMPARE(previewer.text(), names);

        // Past 500 names the rest aren't read.
        QDir(dir.path()).mkpath("many");
        for (int i = 0; i < 600; ++i)
            write(dir.filePath(QString("many/%1.txt").arg(i)), "x");
        QCOMPARE(QProcess::execute("bsdtar", {"-cf", dir.filePath("many.tar"), "-C", dir.filePath("many"), "."}), 0);
        const QStringList shown = Previewer::archiveNames(dir.filePath("many.tar")).split('\n');
        QCOMPARE(shown.size(), 501);
        QCOMPARE(shown.last(), QString("…"));
    }

    void archivesThatCantBeListedSaySo()
    {
        // bsdtar reads a text file as a list of names, then fails.
        QTemporaryDir dir;
        write(dir.filePath("notes.zip"), "hello\n");
        const QString sentence = "Couldn't list this archive.";

        Backend backend(dir.path());
        backend.describe({{"path", dir.filePath("notes.zip")}, {"kind", "archive"}, {"mime", "application/zip"}});
        QTRY_COMPARE(backend.details().value("text").toString(), sentence);
        Previewer previewer;
        previewer.start(dir.filePath("notes.zip"), false, "name");
        QTRY_COMPARE(previewer.text(), sentence);
    }

    void archiveNamesCancelsDrainsStderrAndPassesPassphrase()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("src");
        write(dir.filePath("src/a.txt"), "hello");
        const QString tar = dir.filePath("ok.tar");
        QCOMPARE(QProcess::execute("bsdtar", {"-cf", tar, "-C", dir.filePath("src"), "a.txt"}), 0);

        // Preserve `ok` semantics for valid, invalid, encrypted, and pre-cancelled calls.
        bool ok = false;
        QCOMPARE(Previewer::archiveNames(tar, 500, &ok), QString("a.txt"));
        QVERIFY(ok);

        const QString encZip = dir.filePath("enc.zip");
        QCOMPARE(QProcess::execute("bsdtar", {"--options", "zip:encryption=aes256", "--passphrase", "secret",
                                              "-acf", encZip, "-C", dir.filePath("src"), "a.txt"}), 0);
        ok = false;
        QCOMPARE(Previewer::archiveNames(encZip, 500, &ok), QString("a.txt"));
        QVERIFY(ok);

        const QString bad = dir.filePath("bad.zip");
        write(bad, "not an archive\n");
        ok = true;
        QCOMPARE(Previewer::archiveNames(bad, 500, &ok), QString("Couldn't list this archive."));
        QVERIFY(!ok);

        ok = true;
        QCOMPARE(Previewer::archiveNames(tar, 500, &ok, [] { return true; }), QString());
        QVERIFY(!ok);

        // Verify stdin/stderr are redirected to /dev/null (avoiding unbounded
        // buffering or pipe deadlock), large stderr writes succeed, and
        // --passphrase is passed so encrypted archives never prompt on /dev/tty.
        const QString noisyBin = dir.filePath("noisy_bin");
        QDir().mkpath(noisyBin);
        const QString argsFile = dir.filePath("bsdtar_args.txt");
        const QString fdsFile = dir.filePath("bsdtar_fds.txt");
        const QString noisyTar = noisyBin + "/bsdtar";
        write(noisyTar,
              "#!/bin/sh\n"
              "fd0=$(readlink /proc/$$/fd/0)\n"
              "fd2=$(readlink /proc/$$/fd/2)\n"
              "printf '%s\\n%s\\n' \"$fd0\" \"$fd2\" > \"" + fdsFile.toUtf8() + "\"\n"
              "printf '%s\\n' \"$@\" > \"" + argsFile.toUtf8() + "\"\n"
              "head -c 131072 /dev/zero | tr '\\0' 'w' >&2\n"
              "printf 'alpha.txt\\nbeta.txt\\n'\n");
        QVERIFY(QFile::setPermissions(noisyTar, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        {
            const auto restorePath = pathAt(noisyBin + ":" + QString::fromLocal8Bit(qgetenv("PATH")));
            QElapsedTimer timer;
            timer.start();
            ok = false;
            const QString listed = Previewer::archiveNames(tar, 500, &ok);
            QVERIFY2(timer.elapsed() < 2000, qPrintable(QString("bsdtar stalled for %1 ms").arg(timer.elapsed())));
            QVERIFY(ok);
            QCOMPARE(listed, QString("alpha.txt\nbeta.txt"));
            const QStringList args = QString::fromUtf8(contents(argsFile)).split('\n', Qt::SkipEmptyParts);
            QVERIFY2(args.contains("--passphrase"), qPrintable(args.join(' ')));
            const QStringList fds = QString::fromUtf8(contents(fdsFile)).split('\n', Qt::SkipEmptyParts);
            QCOMPARE(fds, QStringList({"/dev/null", "/dev/null"}));
        }

        // Mid-flight cancellation kills the running bsdtar process promptly.
        const QString hangBin = dir.filePath("hang_bin");
        QDir().mkpath(hangBin);
        const QString pidFile = dir.filePath("bsdtar.pid");
        const QString hangTar = hangBin + "/bsdtar";
        write(hangTar,
              "#!/bin/sh\n"
              "sleep 300 &\n"
              "echo $! > \"" + pidFile.toUtf8() + "\"\n"
              "wait\n");
        QVERIFY(QFile::setPermissions(hangTar, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        {
            const auto restorePath = pathAt(hangBin + ":" + QString::fromLocal8Bit(qgetenv("PATH")));
            std::atomic<bool> cancel{false};
            bool cancelOk = true;
            QString cancelResult;
            QElapsedTimer stopTimer;
            std::thread worker([&] {
                cancelResult = Previewer::archiveNames(tar, 500, &cancelOk, [&] { return cancel.load(); });
            });
            const auto joinWorker = qScopeGuard([&] {
                cancel.store(true);
                if (worker.joinable())
                    worker.join();
            });
            QTRY_VERIFY(QFile::exists(pidFile) && !contents(pidFile).trimmed().isEmpty());
            const int childPid = QString::fromLatin1(contents(pidFile)).trimmed().toInt();
            QVERIFY(childPid > 0);
            stopTimer.start();
            cancel.store(true);
            worker.join();
            QVERIFY2(stopTimer.elapsed() < 1500, qPrintable(QString("cancel took %1 ms").arg(stopTimer.elapsed())));
            QVERIFY(!cancelOk);
            QVERIFY(cancelResult.isEmpty());
            QTRY_VERIFY(ended(childPid));
        }
    }

    void previewStepsPastAOnePagePdf()
    {
        QTemporaryDir dir;
        for (const char *name : {"one.pdf", "two.pdf"}) {
            QPdfWriter pdf(dir.filePath(name));
            QPainter painter(&pdf);
            if (QByteArray(name) == "two.pdf")
                pdf.newPage();
        }
        write(dir.filePath("z.png"), "z");

        Previewer previewer;
        previewer.connectToFolio(false);
        QSignalSpy reported(&previewer, &Previewer::reported);
        previewer.start(dir.filePath("two.pdf"), false, "name");
        Theme theme(dir.filePath("theme"));
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        engine.rootContext()->setContextProperty("previewer", &previewer);
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent pdf(&engine);
        pdf.setData("import QtQuick.Pdf\nPdfDocument {}\n", QUrl());
        if (pdf.isError())
            QSKIP("Qt PDF isn't installed");
        QQmlComponent component(&engine, QUrl("qrc:/FolioUI/PreviewWindow.qml"));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        const auto pages = [&]() -> int {
            auto *view = window->property("view").value<QObject *>();
            for (QObject *child : view ? view->children() : QObjectList())
                if (child->property("pageCount").isValid())
                    return child->property("pageCount").toInt();
            return -1;
        };
        const auto steps = [&] {
            int n = 0;
            for (const QList<QVariant> &line : reported)
                n += line.at(0).toString().startsWith("step ");
            return n;
        };
        // Pages to turn take ↑ and ↓; a single page lets them move on.
        QTRY_COMPARE(pages(), 2);
        QMetaObject::invokeMethod(window.get(), "upDown", Q_ARG(QVariant, 1));
        QCOMPARE(steps(), 0);
        previewer.show(dir.filePath("one.pdf"));
        QTRY_COMPARE(pages(), 1);
        QMetaObject::invokeMethod(window.get(), "upDown", Q_ARG(QVariant, 1));
        QCOMPARE(steps(), 1);
    }

    void cutItemsFadeTheirPictures()
    {
        // A cut folder's card and a cut file's picture fade, in the grid and the list, until pasted.
        QTemporaryDir home;
        QVERIFY(QDir(home.path()).mkpath("nightly"));
        const QString folder = home.filePath("nightly");
        Theme theme(home.filePath("theme"));
        Backend backend(home.path());
        FileOps fileOps;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        const QVariantMap item{{"index", 0}, {"name", "nightly"}, {"path", folder}, {"isDir", true}, {"kind", "folder"},
                               {"mime", "inode/directory"}, {"extension", QString()}, {"itemCount", 0}, {"icon", QString()},
                               {"size", 0}, {"modified", QDateTime::currentDateTime()}, {"selected", false},
                               {"depth", 0}, {"expanded", false}};
        for (const QString &view : {QString("FileTile"), QString("FileRow")}) {
            QQmlComponent component(&engine);
            component.setData(("import QtQuick\n" + view + " { width: 168; height: 192 }\n").toUtf8(),
                              QUrl::fromLocalFile(sourceFolder() + "/CutFadeTest.qml"));
            QVariantMap properties = item;
            if (view == "FileTile")
                properties.remove("depth"), properties.remove("expanded");
            std::unique_ptr<QObject> shown(component.createWithInitialProperties(properties));
            QVERIFY2(shown, qPrintable(component.errorString()));
            QObject *picture = shown->findChild<QObject *>("picture");
            QVERIFY(picture);
            QCOMPARE(picture->property("opacity").toReal(), 1.0);
            fileOps.cut({folder});
            QTRY_COMPARE(picture->property("opacity").toReal(), 0.4);
            fileOps.copy({folder});
            QTRY_COMPARE(picture->property("opacity").toReal(), 1.0);
        }
    }

    void tileMakesItsPlayMarkOnlyForAVideoWithAFrame()
    {
        // The play mark is made for a video whose frame is shown, and no other tile carries its items.
        QTemporaryDir home;
        const QString clip = home.filePath("clip.mp4"), bare = home.filePath("bare.mp4");
        const QString photo = home.filePath("photo.png"), other = home.filePath("notes.bin");
        for (const QString &file : {clip, bare, other})
            write(file, "x");
        QVERIFY(QImage(64, 32, QImage::Format_RGB32).save(photo));
        // A frame another program left in the cache: nothing here makes one from a video.
        QImage frame(256, 144, QImage::Format_RGB32);
        frame.fill(Qt::blue);
        frame.setText("Thumb::MTime", QString::number(QFileInfo(clip).lastModified().toSecsSinceEpoch()));
        QVERIFY(QDir().mkpath(home.filePath("cache/large")));
        QVERIFY(frame.save(home.filePath("cache/large/" + Thumbnails::cacheKey(clip))));

        Theme theme(home.filePath("theme"));
        Backend backend(home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine);
        component.setData("import QtQuick\n"
                          "FileTile {\n"
                          "    width: 168; height: 192\n"
                          "    function all(item) { return Array.from(item.children).reduce((found, child) => found.concat(all(child)), [item]) }\n"
                          "    function picture() { return all(this).find(item => item.asynchronous === true).status }\n"
                          "    function marks() {\n"
                          "        const glyphs = all(this).filter(item => item.name === 'play' && item.size === 16)\n"
                          "        if (glyphs.length !== 1) return String(glyphs.length)\n"
                          "        const mark = glyphs[0].parent, middle = mark.mapToItem(this, mark.width / 2, mark.height / 2)\n"
                          "        return '1 ' + mark.width + 'x' + mark.height + ' at ' + middle.x + ',' + middle.y + (mark.visible ? '' : ' hidden')\n"
                          "    }\n"
                          "}\n",
                          QUrl::fromLocalFile(sourceFolder() + "/TilePlayMarkTest.qml"));
        const auto tileOf = [&](const QString &path, const QString &kind, const QString &mime) {
            return std::unique_ptr<QObject>(component.createWithInitialProperties(
                {{"index", 0}, {"name", QFileInfo(path).fileName()}, {"path", path}, {"isDir", false}, {"kind", kind},
                 {"mime", mime}, {"extension", QFileInfo(path).suffix().toUpper()}, {"itemCount", -1}, {"icon", QString()},
                 {"size", 1}, {"modified", QFileInfo(path).lastModified()}, {"selected", false}}));
        };
        const auto said = [](QObject *tile, const char *function) {
            QVariant result;
            QMetaObject::invokeMethod(tile, function, Q_RETURN_ARG(QVariant, result));
            return result;
        };
        // The art is 128 by 92, 18 down from the tile's top and centered in its 168: the mark sits in the art's middle.
        const QString shown = "1 30x30 at 84,64";
        struct Case { QString path, kind, mime; int status; QString marks; };
        const QList<Case> cases{{clip, "video", "video/mp4", 1, shown}, {bare, "video", "video/mp4", 3, "0"},
                                {photo, "image", "image/png", 1, "0"}, {other, "other", "application/octet-stream", 3, "0"}};
        for (const Case &c : cases) {
            const auto tile = tileOf(c.path, c.kind, c.mime);
            QVERIFY2(tile, qPrintable(component.errorString()));
            // Image.Ready is 1 and Image.Error 3: the picture is shown, or there is none to show.
            QTRY_COMPARE_WITH_TIMEOUT(said(tile.get(), "picture").toInt(), c.status, 5000);
            QTRY_COMPARE(said(tile.get(), "marks").toString(), c.marks);
        }
    }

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
        QCOMPARE(Theme::textScaleFor(40), 1.5);
        QCOMPARE(Theme::textScaleFor(4), 0.75);
        QCOMPARE(Theme::textScaleFor(-1), 1.0);

        QTemporaryDir config;
        const QByteArray was = qgetenv("XDG_CONFIG_HOME");
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(config.path()));
        const QFont appFont = QGuiApplication::font();
        const auto restore = qScopeGuard([&] {
            if (was.isEmpty())
                qunsetenv("XDG_CONFIG_HOME");
            else
                qputenv("XDG_CONFIG_HOME", was);
            QGuiApplication::setFont(appFont);
        });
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
    // ~/.config/omarchy/shell.toml (12px = 1.0) via atomic rename and updates
    // the desktop portal's text-scaling-factor alongside it without touching
    // qtengine's fixed font size. Folio follows both live without double-scaling.
    void themeFollowsOmarchyTextSize()
    {
        QTemporaryDir config;
        const QByteArray was = qgetenv("XDG_CONFIG_HOME");
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(config.path()));
        const QFont appFont = QGuiApplication::font();
        const auto restore = qScopeGuard([&] {
            if (was.isEmpty())
                qunsetenv("XDG_CONFIG_HOME");
            else
                qputenv("XDG_CONFIG_HOME", was);
            QGuiApplication::setFont(appFont);
        });

        // Parser coverage: sections, comments, clamping, missing/reset.
        QCOMPARE(Theme::shellTextScale(config.filePath("missing.toml")), 0.0);
        const QString probe = config.filePath("probe.toml");
        write(probe, "[bar]\nbase-size = 18\n");
        QCOMPARE(Theme::shellTextScale(probe), 0.0);
        write(probe, "[font] # omarchy\n# base-size = 20\nbase-size = 15 # bigger\n");
        QCOMPARE(Theme::shellTextScale(probe), 1.25);
        write(probe, "[font]\nbase-size = 9\n");
        QCOMPARE(Theme::shellTextScale(probe), 0.75);
        write(probe, "[font]\nbase-size = 20\n");
        QCOMPARE(Theme::shellTextScale(probe), 1.5);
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

        // Portal text-scaling-factor must not double-scale while shell.toml sets base-size.
        theme.portalSettingChanged("org.gnome.desktop.interface", "text-scaling-factor", QDBusVariant(1.25));
        // Negative invariant: wait past Theme's 80 ms m_fontDebounce timer.
        QTest::qWait(150);
        QCOMPARE(theme.textScale(), 0.75);

        // Removing both user and theme base-size falls back to the portal scale.
        QFile::remove(themeDir + "/theme/shell.toml");
        write(tmp, "[font]\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        const qreal expectedPortal = Theme::textScaleFor((basePoints > 0 ? basePoints : 11.0) * 1.25);
        QTRY_VERIFY_WITH_TIMEOUT(qFuzzyCompare(theme.textScale(), expectedPortal), 2000);

        // Double-wrapped QDBusVariant (as Settings.Read returns) and reset to 1.0.
        theme.portalSettingChanged("org.gnome.desktop.interface", "text-scaling-factor",
                                   QDBusVariant(QVariant::fromValue(QDBusVariant(1.0))));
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

    void translatorFallsBackToEnglish()
    {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Open").isNull());
    }

    void translatorPicksPluralForms()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "ru\n");
        write(dir.path() + "/en.json", R"({"%Ln items": {"one": "%Ln item", "other": "%Ln items"}})");
        write(dir.path() + "/ru.json", R"({"%Ln items": {"one": "%Ln элемент", "few": "%Ln элемента", "many": "%Ln элементов", "other": "%Ln элемента"}})");
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%Ln items", nullptr, 21), QString("%Ln элемент"));
        QCOMPARE(translator.translate("Main", "%Ln items", nullptr, 25), QString("%Ln элементов"));
    }

    void translatorCountsEnglishFormsTheEnglishWay()
    {
        // A string no catalog has translated yet falls back to English, and
        // its English forms follow English's rule, not the language's:
        // Russian's "one" for 21 and Japanese's lone "other" would read
        // "21 item" and "1 items".
        QTemporaryDir dir;
        write(dir.path() + "/en.json", R"({"%Ln items": {"one": "%Ln item", "other": "%Ln items"}})");
        write(dir.path() + "/language", "ru\n");
        Translator russian(dir.path() + "/language", dir.path());
        QCOMPARE(russian.translate("Main", "%Ln items", nullptr, 21), QString("%Ln items"));
        write(dir.path() + "/language", "ja\n");
        Translator japanese(dir.path() + "/language", dir.path());
        QCOMPARE(japanese.translate("Main", "%Ln items", nullptr, 1), QString("%Ln item"));
    }

    void translatorWritesCountsInTheLanguagesDigits()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "fa\n");
        write(dir.path() + "/en.json", R"({"%Ln items": {"one": "%Ln item", "other": "%Ln items"}})");
        Translator translator(dir.path() + "/language", dir.path());
        QCoreApplication::installTranslator(&translator);
        const QString text = QCoreApplication::translate("Main", "%Ln items", nullptr, 1200);
        QCoreApplication::removeTranslator(&translator);
        QCOMPARE(text, QString("۱۲۰۰ items"));
    }

    void formatLeavesUnitsAndSeparatorsToTheLanguage()
    {
        // A size is one string with its number, and a file's summary keeps
        // the separator in the catalog, as a folder's already does.
        QTemporaryDir dir;
        write(dir.path() + "/language", "fr\n");
        write(dir.path() + "/fr.json", R"({"%1 · %2": "%1 ・ %2", "%1 KB": "%1\u00a0Ko"})");
        Translator translator(dir.path() + "/language", dir.path());
        QCoreApplication::installTranslator(&translator);
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport \"Format.js\" as Format\n"
                          "QtObject { property string summary: Format.summary({ path: \"/x\", size: 1500 }, \"Texte\") }",
                          QUrl::fromLocalFile(QFINDTESTDATA("../src/Format.js")));
        std::unique_ptr<QObject> object(component.create());
        QCoreApplication::removeTranslator(&translator);
        QVERIFY2(object, qPrintable(component.errorString()));
        QCOMPARE(object->property("summary").toString(), QString("Texte ・ 1,5\u00a0Ko"));
    }

    void englishCatalogMatchesTheSources()
    {
        // en.json is the source translators work from: every text the
        // sources translate is in it, as itself or (when a count is
        // passed) as its English plural forms, and nothing else is.
        QStringList problems;
        const QMap<QString, bool> used = translatables(sourceFolder(), &problems);
        QVERIFY(used.size() > 100);
        QVERIFY(used.value("%Ln items"));
        const QJsonObject english = readCatalog(sourceFolder() + "/i18n/en.json", &problems);
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne()
    {
        const QStringList problems = catalogProblems(sourceFolder() + "/i18n");
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void bundledPluginsCatalogTheirText()
    {
        // Each plugin that comes with Folio has an en.json for translators
        // to work from: its manifest's text is in it, everything in it shows
        // somewhere in the plugin (a script's printf writes %1 as %%1), and
        // its other catalogs match it, as Folio's own do.
        QStringList problems;
        for (const QString &id : QDir(bundled()).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString dir = bundled() + "/" + id;
            const QJsonObject english = readCatalog(dir + "/i18n/en.json", &problems);
            QString files;
            for (const QFileInfo &info : QDir(dir).entryInfoList(QDir::Files)) {
                QFile file(info.filePath());
                if (file.open(QIODevice::ReadOnly))
                    files += QString::fromUtf8(file.readAll()).replace("%%", "%").replace("'\\''", "'");
            }
            const QJsonObject manifest = readCatalog(dir + "/manifest.json", &problems);
            const QJsonObject view = manifest.value("view").toObject();
            QStringList shown{manifest.value("section").toObject().value("title").toString(),
                              view.value("title").toString(), view.value("label").toString(),
                              view.value("empty").toString()};
            for (const QJsonValue &action : manifest.value("actions").toArray())
                shown << action.toObject().value("label").toString() << action.toObject().value("busy").toString();
            for (const QString &text : std::as_const(shown))
                if (!text.isEmpty() && !english.contains(text))
                    problems << id + ": missing from en.json: " + text;
            for (auto it = english.begin(); it != english.end(); ++it) {
                if (it.value().toString() != it.key())
                    problems << id + ": should be itself: " + it.key();
                if (!files.contains(it.key()))
                    problems << id + ": in en.json but the plugin never shows it: " + it.key();
            }
            problems << catalogProblems(dir + "/i18n");
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogChecksCatchBrokenTranslations()
    {
        QTemporaryDir dir;
        write(dir.filePath("en.json"), R"({"Open": "Open", "Open %1": "Open %1",
                                          "%Ln items": {"one": "%Ln item", "other": "%Ln items"},
                                          "%Ln items in %1": {"one": "%Ln item in %1", "other": "%Ln items in %1"}})");
        // Polish needs one, few, many and other; a form may say "one" in
        // words, but not drop the folder.
        write(dir.filePath("pl.json"), R"({"Open": "Otwórz", "Open %1": "Otwórz",
                                          "%Ln items": {"one": "jeden element", "few": "%Ln elementy", "other": "%Ln elementu"},
                                          "%Ln items in %1": {"one": "jeden element", "few": "%Ln elementy w %1",
                                                              "many": "%Ln elementów w %1", "other": "%Ln elementu w %1"}})");
        write(dir.filePath("da.json"), R"({"Open": "Åbn", "Open %1": "Åbn %1",
                                          "%Ln items": {"one": "ét element", "other": "%Ln elementer"},
                                          "%Ln items in %1": {"one": "%Ln element i %1", "other": "%Ln elementer i %1"}})");
        // German hasn't caught up yet: one string still to translate and
        // one the English has since dropped.
        write(dir.filePath("de.json"), R"({"Open": "Öffnen", "Opened": "Geöffnet"})");
        write(dir.filePath("xx.json"), "{}");
        QStringList problems = catalogProblems(dir.path());
        problems.sort();
        QCOMPARE(problems, QStringList({"pl: %Ln items in %1: one has other placeholders than the English",
                                        "pl: %Ln items: needs exactly the plural forms few, many, one, other",
                                        "pl: Open %1: has other placeholders than the English",
                                        "xx.json: not one of Omarchy's language codes"}));
    }

    void everyCatalogIsCompiledIn()
    {
        QFile resources(sourceFolder() + "/resources.qrc");
        QVERIFY(resources.open(QIODevice::ReadOnly));
        const QString listed = QString::fromUtf8(resources.readAll());
        QStringList left;
        for (const QString &name : QDir(sourceFolder() + "/i18n").entryList({"*.json"}, QDir::Files))
            if (!listed.contains("<file>i18n/" + name + "</file>"))
                left << name;
        QVERIFY2(left.isEmpty(), qPrintable("not in resources.qrc: " + left.join(", ")));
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

        // Folders: the one shown, since the cursor always rests on one inside
        // it; only several picked at once are a choice of their own.
        request.directory = true;
        QCOMPARE(request.answer(here, {a, sub, dir.filePath("sub/deeper")}, {}), QStringList({sub, dir.filePath("sub/deeper")}));
        QCOMPARE(request.answer(here, {sub}, {}), QStringList({here}));
        request.multiple = false;
        QCOMPARE(request.answer(here, {a, sub, dir.filePath("sub/deeper")}, {}), QStringList({here}));
        QCOMPARE(request.answer(here, {sub}, {}), QStringList({here}));
        QCOMPARE(request.answer(here, {a}, {}), QStringList({here}));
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
        QTRY_COMPARE(listed(), QStringList({"sub", "a.png", "b.PNG"}));
        model.setFilter({"image/jpeg", "text/plain"});
        QTRY_COMPARE(listed(), QStringList({"sub", "c.txt", "d.jpg"}));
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
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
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
        QTRY_COMPARE(listed(window), QStringList({"sub", "b.png", "c.png"}));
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
        // On the folder, there's what's inside it instead.
        QVERIFY(!column());
        QTest::keyClick(window, Qt::Key_Down);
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
        QTRY_COMPARE(listed(window), QStringList({"sub", "b.png", "c.png"}));
        QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        // Return went to the menu, not to the bar's answer.
        QVERIFY(replies.isEmpty());
        QTRY_COMPARE(listed(window), QStringList({"sub", "a.txt"}));
        // From a path being typed too: the menu, not the files, takes the
        // arrows and Return.
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(window->activeFocusItem() && window->activeFocusItem()->property("placeholderText").toString().startsWith("A folder"));
        QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(replies.isEmpty());
        QTRY_COMPARE(listed(window), QStringList({"sub", "b.png", "c.png"}));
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
        QTRY_COMPARE(listed(window), QStringList({"sub", "a.txt"}));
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

    void translatorTakesDatesFromAnExplicitTimeLocale()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "en\n");
        const QByteArray all = qgetenv("LC_ALL"), time = qgetenv("LC_TIME");
        const auto restore = qScopeGuard([&] {
            all.isNull() ? qunsetenv("LC_ALL") : qputenv("LC_ALL", all);
            time.isNull() ? qunsetenv("LC_TIME") : qputenv("LC_TIME", time);
        });
        const auto dates = [&](const char *lcAll, const char *lcTime) {
            qputenv("LC_ALL", lcAll);
            qputenv("LC_TIME", lcTime);
            return Translator(dir.path() + "/language", dir.path()).dateLocale();
        };
        // Without either, dates follow the language.
        const QString language = dates("", "");
        QCOMPARE(language, QLocale().bcp47Name());
        // LC_TIME sets them apart from it (#72), LC_ALL over that, and a script is kept.
        QCOMPARE(dates("", "pt_PT.UTF-8"), QLocale("pt_PT").bcp47Name());
        QCOMPARE(dates("de_DE.UTF-8", "pt_PT.UTF-8"), QLocale("de_DE").bcp47Name());
        QCOMPARE(QLocale(dates("", "sr_Latn_RS")).script(), QLocale::LatinScript);
        QCOMPARE(dates("", "C.UTF-8"), QString("C"));
        // One Qt doesn't know is no override, and LC_ALL still comes first.
        QCOMPARE(dates("not_a_locale", "pt_PT.UTF-8"), language);
        // Numbers still follow the language.
        QCOMPARE(QLocale().toString(1.5, 'f', 1), QString("1.5"));
    }

    void translatorLeavesNumbersUngrouped()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "de\n");
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(QLocale().toString(12345), QString("12345"));
        QCOMPARE(QLocale().toString(1.5, 'f', 1), QString("1,5"));
    }

    void previewWindowClipsViewerUnderTitleBar()
    {
        QTemporaryDir dir;
        write(dir.filePath("note.txt"), "hello\n");
        Translator translator(dir.filePath("language"), dir.path());
        Theme theme(dir.filePath("theme"));
        Thumbnails thumbnails(dir.filePath("cache"));
        Previewer previewer;
        previewer.start(dir.filePath("note.txt"), false, "name");
        QQmlApplicationEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("previewer", &previewer);
        engine.load(QUrl("qrc:/FolioUI/PreviewWindow.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        // The viewer container holding inlineView and externalView must clip so
        // PDFs and media cannot paint over the top bar (#171).
        auto *view = window->property("view").value<QQuickItem *>();
        QVERIFY(view);
        QQuickItem *loader = view->parentItem();
        QVERIFY(loader);
        QQuickItem *container = loader->parentItem();
        QVERIFY(container);
        QVERIFY(container->clip());
    }

    void renameDialogShieldsTilesUnderneathFromMouseDrag()
    {
        QTemporaryDir dir;
        for (int i = 0; i < 12; ++i)
            write(dir.filePath(QString("file_%1.txt").arg(i, 2, 10, QLatin1Char('0'))), "x");
        Translator translator(dir.filePath("language"), dir.path());
        Theme theme(dir.filePath("theme"));
        Places places(dir.path());
        Thumbnails thumbnails(dir.filePath("cache"));
        Plugins plugins(QStringLiteral("en"), {});
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        Windows windows(&engine, &plugins);
        Backend *backend = windows.open(dir.path());
        QVERIFY(backend);
        QTRY_COMPARE(backend->folder()->count(), 12);
        auto *window = qobject_cast<QQuickWindow *>(windows.findChildren<QQuickWindow *>().isEmpty()
                                                    ? QGuiApplication::topLevelWindows().last()
                                                    : windows.findChildren<QQuickWindow *>().first());
        QVERIFY(window);
        window->setProperty("settled", true);
        window->setProperty("viewMode", "grid");
        window->resize(900, 640);
        window->show();
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QVERIFY(QTest::qWaitForWindowActive(window));
        QCoreApplication::processEvents();

        auto *pane = window->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        QMetaObject::invokeMethod(pane, "openRename", Q_ARG(QVariant, backend->folder()->get(0)));
        QTRY_VERIFY(pane->property("asking").toBool());
        // The folder view behind the dialog must be disabled so tiles' TapHandler
        // and DragHandler cannot steal clicks or text-highlight drags (#130).
        QQuickItem *field = window->activeFocusItem();
        QVERIFY(field);
        QCOMPARE(field->property("text").toString(), QString("file_00.txt"));
        QQuickItem *gridView = nullptr;
        for (QQuickItem *item : pane->findChildren<QQuickItem *>()) {
            if (item->inherits("QQuickGridView")) {
                gridView = item;
                break;
            }
        }
        QVERIFY(gridView);
        QVERIFY(!gridView->isEnabled());

        // Drag across the text field; it must select text rather than picking a tile underneath.
        const QPoint from = field->mapToScene(QPointF(10, field->height() / 2)).toPoint();
        const QPoint to = field->mapToScene(QPointF(80, field->height() / 2)).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, from);
        QTest::mouseMove(window, to);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, to);
        QCoreApplication::processEvents();
        QCOMPARE(backend->folder()->selectedPaths(), QStringList{dir.filePath("file_00.txt")});

        // Closing the dialog re-enables the view and returns keyboard focus to it.
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!pane->property("asking").toBool());
        QVERIFY(gridView->isEnabled());
        QTRY_VERIFY(gridView->hasActiveFocus());
        closeAndFlush(window);
    }

    void fileManager1ServiceAndShowItemWhileLoading()
    {
        // D-Bus activation file must exist so cold "Show in folder" activates
        // Folio and delivers ShowItems with the target filename intact (#127).
        QFile service(QFileInfo(sourceFolder()).absolutePath() + "/share/org.freedesktop.FileManager1.service");
        QVERIFY(service.open(QIODevice::ReadOnly));
        const QString body = QString::fromUtf8(service.readAll());
        QVERIFY(body.contains("Name=org.freedesktop.FileManager1"));
        QVERIFY(body.contains("Exec=/usr/bin/folio"));

        // ShowItems arriving for a file inside the folder currently loading
        // (e.g. cold launch on Home) must keep the pending selection until loaded.
        QTemporaryDir dir;
        write(dir.filePath("alpha.txt"), "x");
        write(dir.filePath("report.txt"), "x");
        write(dir.filePath("zeta.txt"), "x");
        Backend backend(dir.path());
        backend.navigate(dir.path());
        QVERIFY(backend.folder()->loading());
        backend.showItem(dir.filePath("report.txt"));
        QTRY_VERIFY(!backend.folder()->loading());
        QCOMPARE(backend.takeSelection(), QString("report.txt"));

        // ShowItems for a newly created file not yet in the already-loaded model
        // triggers a reload and selects it once listed.
        write(dir.filePath("fresh.txt"), "x");
        backend.showItem(dir.filePath("fresh.txt"));
        QTRY_VERIFY(backend.folder()->indexOf("fresh.txt") >= 0);
        QCOMPARE(backend.takeSelection(), QString("fresh.txt"));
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

    void kineticScrollCoastsOnTouchpadEndAndAnimatesMouseWheel()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import Folio 1.0
            Window {
                width: 300; height: 200; visible: true
                Flickable {
                    id: flick
                    objectName: "flick"
                    property int ctrlWheels: 0
                    anchors.fill: parent
                    contentWidth: width
                    contentHeight: 2000
                    boundsBehavior: Flickable.StopAtBounds
                    flickDeceleration: 1800
                    maximumFlickVelocity: 5000
                    KineticScroll { target: flick }
                    WheelHandler {
                        acceptedModifiers: Qt.ControlModifier
                        onWheel: flick.ctrlWheels += 1
                    }
                }
            }
        )", QUrl("file:///KineticScrollTest.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY(root);
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *flick = window->findChild<QQuickItem *>("flick");
        QVERIFY(flick);

        const QPointF center(150, 100);
        const QPointingDevice *pad = QPointingDevice::primaryPointingDevice();
        const auto sendWheel = [&](QPoint pixelDelta, QPoint angleDelta, Qt::ScrollPhase phase,
                                   Qt::KeyboardModifiers mods, quint64 ts) {
            QWheelEvent ev(center, window->mapToGlobal(center), pixelDelta, angleDelta,
                           Qt::NoButton, mods, phase, false, Qt::MouseEventNotSynthesized, pad);
            ev.setTimestamp(ts);
            QCoreApplication::sendEvent(window, &ev);
        };

        // 1) Touchpad swipe followed by ScrollEnd triggers kinetic coasting (#170).
        flick->setProperty("contentY", 500);
        sendWheel(QPoint(0, -30), QPoint(0, -30), Qt::ScrollBegin, Qt::NoModifier, 100);
        sendWheel(QPoint(0, -30), QPoint(0, -30), Qt::ScrollUpdate, Qt::NoModifier, 116);
        sendWheel(QPoint(0, -30), QPoint(0, -30), Qt::ScrollUpdate, Qt::NoModifier, 132);
        const qreal beforeLift = flick->property("contentY").toReal();
        sendWheel(QPoint(0, 0), QPoint(0, 0), Qt::ScrollEnd, Qt::NoModifier, 140);
        QTRY_VERIFY(flick->property("contentY").toReal() > beforeLift + 80);

        // 2) ScrollMomentum clears the velocity buffer so OS momentum never double-coasts.
        QMetaObject::invokeMethod(flick, "cancelFlick");
        flick->setProperty("contentY", 500);
        sendWheel(QPoint(0, -25), QPoint(0, -25), Qt::ScrollBegin, Qt::NoModifier, 300);
        sendWheel(QPoint(0, -25), QPoint(0, -25), Qt::ScrollUpdate, Qt::NoModifier, 316);
        sendWheel(QPoint(0, -10), QPoint(0, -10), Qt::ScrollMomentum, Qt::NoModifier, 332);
        sendWheel(QPoint(0, 0), QPoint(0, 0), Qt::ScrollEnd, Qt::NoModifier, 348);
        QVERIFY(!flick->property("flicking").toBool());

        // 3) Discrete mouse wheel scrolls smoothly via animation and leaves Ctrl+wheel to WheelHandler.
        flick->setProperty("contentY", 0);
        sendWheel(QPoint(), QPoint(0, -120), Qt::NoScrollPhase, Qt::ControlModifier, 500);
        QTRY_COMPARE(flick->property("ctrlWheels").toInt(), 1);
        // Negative invariant: wait past kWheelDurationMs (110 ms) to confirm Ctrl+wheel starts no scroll animation.
        QTest::qWait(150);
        QCOMPARE(flick->property("contentY").toReal(), 0.0);

        sendWheel(QPoint(), QPoint(0, -120), Qt::NoScrollPhase, Qt::NoModifier, 600);
        QTRY_VERIFY(flick->property("contentY").toReal() >= 90.0);

        // 4) Reversing wheel direction mid-animation scrolls immediately in the new direction.
        flick->setProperty("contentY", 500);
        sendWheel(QPoint(), QPoint(0, -120), Qt::NoScrollPhase, Qt::NoModifier, 700);
        sendWheel(QPoint(), QPoint(0, -120), Qt::NoScrollPhase, Qt::NoModifier, 705);
        sendWheel(QPoint(), QPoint(0, -120), Qt::NoScrollPhase, Qt::NoModifier, 710);
        const qreal beforeReverse = flick->property("contentY").toReal();
        sendWheel(QPoint(), QPoint(0, 120), Qt::NoScrollPhase, Qt::NoModifier, 715);
        QTRY_VERIFY(flick->property("contentY").toReal() < beforeReverse - 80.0);

        // 5) Shrinking contentHeight mid-animation clamps to the new bottom instead of overshooting.
        flick->setProperty("contentY", 1500);
        sendWheel(QPoint(), QPoint(0, -240), Qt::NoScrollPhase, Qt::NoModifier, 800);
        flick->setProperty("contentHeight", 1700);
        // Negative invariant: wait past kWheelDurationMs (110 ms) to confirm animation never overshoots clamped bottom.
        QTest::qWait(150);
        QVERIFY(flick->property("contentY").toReal() <= 1500.0 + 0.5);
    }

    void columnsBandSelectsFromEmptySpaceWithoutNegativeScroll()
    {
        QTemporaryDir dir;
        write(dir.filePath("a.txt"), "x");
        write(dir.filePath("b.txt"), "x");
        write(dir.filePath("c.txt"), "x");
        Translator translator(dir.filePath("language"), dir.path());
        Theme theme(dir.filePath("theme"));
        Places places(dir.path());
        Thumbnails thumbnails(dir.filePath("cache"));
        Plugins plugins(QStringLiteral("en"), {});
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        Windows windows(&engine, &plugins);
        Backend *backend = windows.open(dir.path());
        QVERIFY(backend);
        QTRY_COMPARE(backend->folder()->count(), 3);
        auto *window = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
        QVERIFY(window);
        window->setProperty("settled", true);
        window->setProperty("viewMode", "columns");
        window->resize(900, 500);
        window->show();
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QVERIFY(QTest::qWaitForWindowActive(window));
        QCoreApplication::processEvents();

        auto *pane = window->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        // Find the active column ListView (model == backend->folder()).
        QQuickItem *here = nullptr;
        for (QQuickItem *item : pane->findChildren<QQuickItem *>()) {
            if (item->inherits("QQuickListView")
                && item->property("model").value<QObject *>() == backend->folder()) {
                here = item;
                break;
            }
        }
        QVERIFY(here);
        // Drag upward from empty space near the bottom of a short folder (#126):
        // must select items and never push contentY negative.
        const QPoint bottom = here->mapToScene(QPointF(here->width() / 2, here->height() - 10)).toPoint();
        const QPoint up = here->mapToScene(QPointF(here->width() / 2, 16)).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, bottom);
        QTest::mouseMove(window, bottom - QPoint(0, 10));
        QTest::mouseMove(window, up);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, up);
        QCoreApplication::processEvents();
        QCOMPARE(backend->folder()->selectedCount(), 3);
        QVERIFY(here->property("contentY").toReal() >= 0.0);

        // Plain click in empty space clears selection without error.
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, bottom);
        QCoreApplication::processEvents();
        QCOMPARE(backend->folder()->selectedCount(), 0);
        closeAndFlush(window);
    }

    void previewPaneSwapsImagesWithoutBlankFlashOrLayoutJump()
    {
        QTemporaryDir dir;
        const QString a = dir.filePath("a.png"), b = dir.filePath("b.png");
        QImage imgA(320, 240, QImage::Format_RGB32);
        imgA.fill(Qt::red);
        QVERIFY(imgA.save(a, "PNG"));
        QImage imgB(400, 300, QImage::Format_RGB32);
        imgB.fill(Qt::blue);
        QVERIFY(imgB.save(b, "PNG"));

        const auto makeItem = [](const QString &p) {
            const QFileInfo info(p);
            return QVariantMap{{"path", p}, {"name", info.fileName()}, {"isDir", false}, {"kind", "image"},
                               {"mime", "image/png"}, {"size", info.size()}, {"modified", info.lastModified()}};
        };

        // Backend::describe() caches recent file metadata so revisiting an image
        // never flashes an empty details map.
        Backend backend(dir.path());
        const QVariantMap itemA = makeItem(a), itemB = makeItem(b);
        backend.describe(itemA);
        QVERIFY(backend.describing());
        QTRY_COMPARE(backend.details().value("width").toInt(), 320);
        QVERIFY(!backend.describing());

        backend.describe(itemB);
        QTRY_COMPARE(backend.details().value("width").toInt(), 400);

        // Switching back to A populates dimensions synchronously from cache.
        backend.describe(itemA);
        QCOMPARE(backend.details().value("width").toInt(), 320);
        QCOMPARE(backend.details().value("height").toInt(), 240);
        QVERIFY(!backend.describing());

        // Switching between A and B in PreviewPane keeps a sharp image visible
        // (no blank flash) and keeps the Open button inside the pane bounds.
        Theme theme(dir.filePath("theme"));
        Thumbnails thumbnails(dir.filePath("cache"));
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}, {"dateLocale", ""}});
        engine.rootContext()->setContextProperty("places", QVariantMap{{"devices", QVariantList()}, {"home", dir.path()}});
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        QQmlComponent component(&engine, QUrl("qrc:/FolioUI/PreviewPane.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));

        QQmlComponent hostComp(&engine);
        hostComp.setData(R"(
            import QtQuick
            Window {
                id: win
                width: 500; height: 700; visible: true
                property var currentItem: ({})
                QtObject {
                    id: mockPane
                    property var current: win.currentItem
                    property bool inTrash: false
                    property int currentIndex: 0
                    property var paneBackend: backend
                    property var paneFileOps: QtObject {
                        signal modesChanged(var paths)
                        function appsFor() { return [{ name: "Viewer", id: "v", isDefault: true }, { name: "Other", id: "o", isDefault: false }] }
                        function defaultAppName() { return "Viewer" }
                    }
                }
                Loader {
                    id: loader
                    objectName: "loader"
                    anchors.fill: parent
                    source: "qrc:/FolioUI/PreviewPane.qml"
                    onLoaded: item.folderPane = mockPane
                }
            }
        )", QUrl("file:///PreviewPaneSwapTest.qml"));
        QVERIFY2(hostComp.isReady(), qPrintable(hostComp.errorString()));
        std::unique_ptr<QObject> root(hostComp.create());
        QVERIFY(root);
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *loader = window->findChild<QQuickItem *>("loader");
        QVERIFY(loader);
        auto *pane = loader->property("item").value<QQuickItem *>();
        QVERIFY(pane);

        root->setProperty("currentItem", itemA);
        const auto visibleSharpSources = [&] {
            QStringList sources;
            for (QQuickItem *child : pane->findChildren<QQuickItem *>()) {
                if (child->inherits("QQuickImage") && child->isVisible()
                    && child->property("source").toUrl().toString().contains("/sharp/"))
                    sources << child->property("source").toUrl().toString();
            }
            return sources;
        };
        QQuickItem *openBtn = nullptr;
        for (QQuickItem *child : pane->findChildren<QQuickItem *>()) {
            if (child->inherits("QQuickAbstractButton") && child->property("text").toString().contains("Viewer")) {
                openBtn = child;
                break;
            }
        }
        QVERIFY(openBtn);
        const auto buttonY = [&] { return openBtn->mapToItem(pane, QPointF(0, 0)).y(); };

        QTRY_VERIFY(visibleSharpSources().size() == 1 && visibleSharpSources().first().contains("a.png"));
        QTRY_COMPARE(backend.details().value("width").toInt(), 320);
        const qreal settledButtonY = buttonY();

        // Switch to B, verify B's own sharp image actually appears and the Open
        // button doesn't jump vertically while details update.
        root->setProperty("currentItem", itemB);
        QTRY_VERIFY(visibleSharpSources().size() == 1 && visibleSharpSources().first().contains("b.png"));
        QTRY_COMPARE(backend.details().value("width").toInt(), 400);
        QCOMPARE(buttonY(), settledButtonY);

        // Switch back to A: A's sharp image swaps in synchronously (0-frame
        // swap, no blank flash) and the Open button stays in place inside bounds.
        root->setProperty("currentItem", itemA);
        QCOMPARE(visibleSharpSources().size(), 1);
        QVERIFY(visibleSharpSources().first().contains("a.png"));
        QCOMPARE(buttonY(), settledButtonY);
        const QPointF bottomRight = openBtn->mapToItem(pane, QPointF(openBtn->width(), openBtn->height()));
        QVERIFY2(bottomRight.y() <= pane->height(),
                 qPrintable(QString("openButton bottom %1 exceeds pane height %2").arg(bottomRight.y()).arg(pane->height())));
    }

    void expandedFileTypeGlyphsAreDistinctAndCrisp()
    {
        QTemporaryDir dir;
        // Fake hyprctl that reports configurable corner rounding so we verify
        // both square (radius 0) and rounded (radius > 0) glyph paths.
        const QString hyprctl = dir.filePath("hyprctl");
        const auto runWithRadius = [&](int radius, QHash<QString, QString> &paths) {
            write(hyprctl, QString("#!/bin/sh\nprintf '{\"int\":%1}\\n'\n").arg(radius).toUtf8());
            QVERIFY(QFile::setPermissions(hyprctl, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
            Theme theme(dir.filePath("theme"), nullptr, hyprctl);
            if (radius > 0)
                QTRY_COMPARE(theme.radius(), radius);
            QQmlEngine engine;
            engine.rootContext()->setContextProperty("theme", &theme);
            QQmlComponent comp(&engine, QUrl("qrc:/FolioUI/Glyph.qml"));
            QVERIFY2(comp.isReady(), qPrintable(comp.errorString()));
            const auto pathFor = [&](const QString &name) -> QString {
                std::unique_ptr<QObject> obj(comp.createWithInitialProperties({{"name", name}}));
                if (!obj)
                    return {};
                return obj->property("path").toString();
            };
            const QString fallback = pathFor("file");
            QVERIFY(!fallback.isEmpty());
            const QStringList expanded{"archive", "disc", "code", "spreadsheet", "presentation",
                                       "font", "database", "package", "executable"};
            for (const QString &name : expanded) {
                const QString path = pathFor(name);
                QVERIFY2(!path.isEmpty(), qPrintable(name));
                QVERIFY2(path != fallback, qPrintable(name + " fell back to file path"));
                QVERIFY2(!paths.values().contains(path), qPrintable(name + " duplicated another glyph path"));
                paths.insert(name, path);
            }
        };
        QHash<QString, QString> square, rounded;
        runWithRadius(0, square);
        runWithRadius(8, rounded);
        QVERIFY(!QTest::currentTestFailed());
        // Box-based glyphs round their corners with the theme.
        for (const char *boxed : {"archive", "spreadsheet", "presentation", "executable"})
            QVERIFY2(square.value(boxed) != rounded.value(boxed), qPrintable(QString(boxed) + " did not follow theme.radius"));
    }

    void viewsResolveExpandedFileTypeIconsAndCodePreviews()
    {
        QTemporaryDir dir;
        const QString pyFile = dir.filePath("app.py");
        const QString csvFile = dir.filePath("data.csv");
        const QString isoFile = dir.filePath("ubuntu.iso");
        const QString zipFile = dir.filePath("bundle.zip");
        const QString debFile = dir.filePath("pkg.deb");
        const QString ttfFile = dir.filePath("mono.ttf");
        const QString dbFile = dir.filePath("store.sqlite3");
        const QString pptxFile = dir.filePath("deck.pptx");
        const QString xlsxFile = dir.filePath("sheet.xlsx");
        const QString docxFile = dir.filePath("doc.docx");
        const QString binFile = dir.filePath("tool");
        write(pyFile, "def hello():\n    return 'world'\n");
        write(csvFile, "name,value\nalpha,42\n");
        for (const QString &f : {isoFile, zipFile, debFile, ttfFile, dbFile, pptxFile, xlsxFile, docxFile, binFile})
            write(f, "x");

        // ISO still burns and lists as an archive, without offering Extract on open.
        FileOps fileOps;
        QVERIFY(fileOps.canBurn(isoFile));
        QVERIFY(!fileOps.canExtract({isoFile}));
        QVERIFY(Previewer::listsArchive("application/vnd.efi.iso"));
        QVERIFY(Previewer::listsArchive("application/x-iso9660-image"));
        QCOMPARE(Previewer::viewerFor("application/vnd.efi.iso", false), QString("archive"));
        QCOMPARE(Previewer::viewerFor("text/x-python", false), QString("text"));
        QCOMPARE(Previewer::viewerFor("text/csv", false), QString("text"));

        Theme theme(dir.filePath("theme"));
        Backend backend(dir.path());
        Places places(dir.path());
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("chooser", false);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}, {"dateLocale", "en_US"}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));

        // 1. FileRow resolves the right glyph for every expanded kind and skips thumbnails for code.
        QQmlComponent rowComp(&engine);
        rowComp.setData("import QtQuick\nFileRow { width: 400; height: 32 }\n",
                        QUrl::fromLocalFile(sourceFolder() + "/RowIconTest.qml"));
        QVERIFY2(rowComp.isReady(), qPrintable(rowComp.errorString()));
        struct Case { QString path, kind, mime, ext, glyph; bool symbolCard; bool textPage; bool listed; };
        const QList<Case> cases{
            {zipFile,  "archive",      "application/zip", "ZIP", "archive", true, false, true},
            {isoFile,  "disc",         "application/vnd.efi.iso", "ISO", "disc", false, false, true},
            {pyFile,   "code",         "text/x-python", "PY", "code", false, true, true},
            {csvFile,  "spreadsheet",  "text/csv", "CSV", "spreadsheet", false, true, true},
            {xlsxFile, "spreadsheet",  "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", "XLSX", "spreadsheet", true, false, false},
            {pptxFile, "presentation", "application/vnd.openxmlformats-officedocument.presentationml.presentation", "PPTX", "presentation", true, false, false},
            {docxFile, "document",     "application/vnd.openxmlformats-officedocument.wordprocessingml.document", "DOCX", "documents", false, false, false},
            {ttfFile,  "font",         "font/ttf", "TTF", "font", true, false, false},
            {dbFile,   "database",     "application/vnd.sqlite3", "SQLITE3", "database", true, false, false},
            {debFile,  "package",      "application/vnd.debian.binary-package", "DEB", "package", true, false, false},
            {binFile,  "executable",   "application/x-executable", "", "executable", true, false, false},
        };
        for (const Case &c : cases) {
            std::unique_ptr<QObject> row(rowComp.createWithInitialProperties({
                {"index", 0}, {"name", QFileInfo(c.path).fileName()}, {"path", c.path}, {"isDir", false},
                {"kind", c.kind}, {"mime", c.mime}, {"extension", c.ext}, {"size", 10},
                {"modified", QFileInfo(c.path).lastModified()}, {"itemCount", -1}, {"icon", QString()},
                {"selected", false}, {"depth", 0}, {"expanded", false},
            }));
            QVERIFY2(row, qPrintable(rowComp.errorString()));
            QCOMPARE(row->property("glyph").toString(), c.glyph);
            if (c.textPage) {
                QQuickItem *img = nullptr;
                for (QQuickItem *child : row->findChildren<QQuickItem *>()) {
                    if (child->inherits("QQuickImage")) { img = child; break; }
                }
                QVERIFY(img);
                QVERIFY(img->property("source").toUrl().isEmpty());
            }
        }

        // 2. FileTile uses discArt for disc, symbolArt with the right glyph for non-document kinds,
        //    and Format.page() text-page thumbnails for code and CSV.
        QQmlComponent tileComp(&engine);
        tileComp.setData("import QtQuick\nFileTile { width: 168; height: 192 }\n",
                         QUrl::fromLocalFile(sourceFolder() + "/TileIconTest.qml"));
        QVERIFY2(tileComp.isReady(), qPrintable(tileComp.errorString()));
        const auto makeTile = [&](const Case &c) {
            return std::unique_ptr<QObject>(tileComp.createWithInitialProperties({
                {"index", 0}, {"name", QFileInfo(c.path).fileName()}, {"path", c.path}, {"isDir", false},
                {"kind", c.kind}, {"mime", c.mime}, {"extension", c.ext}, {"size", 10},
                {"modified", QFileInfo(c.path).lastModified()}, {"itemCount", -1}, {"icon", QString()},
                {"selected", false}, {"current", true},
            }));
        };
        for (const Case &c : cases) {
            const auto tile = makeTile(c);
            QVERIFY(tile);
            if (c.kind == "disc") {
                QVERIFY(tile->findChild<QObject *>("discStandIn") != nullptr);
                // Selection frame around the disc is circular (radius == width / 2).
                QObject *frame = tile->findChild<QObject *>("selectionFrame");
                QVERIFY(frame);
                QCOMPARE(frame->property("radius").toReal(), frame->property("width").toReal() / 2.0);
            } else if (c.textPage) {
                QQuickItem *img = nullptr;
                for (QQuickItem *child : tile->findChildren<QQuickItem *>()) {
                    if (child->inherits("QQuickImage")) { img = child; break; }
                }
                QVERIFY(img);
                QVERIFY(img->property("source").toUrl().toString().startsWith("image://thumb/page/"));
                QVERIFY(tile->findChild<QObject *>("symbolStandIn") == nullptr);
            } else if (c.symbolCard) {
                QObject *standIn = tile->findChild<QObject *>("symbolStandIn");
                QVERIFY2(standIn != nullptr, qPrintable(c.kind + " missing symbolStandIn"));
                bool foundGlyph = false;
                for (QQuickItem *child : standIn->findChildren<QQuickItem *>()) {
                    if (child->property("name").toString() == c.glyph) {
                        foundGlyph = true;
                        break;
                    }
                }
                QVERIFY2(foundGlyph, qPrintable(c.kind + " symbolStandIn missing glyph " + c.glyph));
            }
        }

        // 3. Backend::describe() and PreviewPane still preview code and CSV as text,
        //    and resolve the matching hero glyph for non-listed file types.
        backend.describe({{"path", pyFile}, {"kind", "code"}, {"mime", "text/x-python"},
                          {"modified", QFileInfo(pyFile).lastModified()}, {"size", QFileInfo(pyFile).size()}});
        QTRY_VERIFY(backend.details().value("text").toString().contains("def hello()"));

        backend.describe({{"path", csvFile}, {"kind", "spreadsheet"}, {"mime", "text/csv"},
                          {"modified", QFileInfo(csvFile).lastModified()}, {"size", QFileInfo(csvFile).size()}});
        QTRY_VERIFY(backend.details().value("text").toString().contains("alpha,42"));

        // Both empty and non-empty extension-classified files (e.g. .zig) keep
        // their specific kind in Previewer after content sniffing.
        const QString emptyZig = dir.filePath("empty.zig");
        const QString mainZig = dir.filePath("main.zig");
        write(emptyZig, "");
        write(mainZig, "const x = 1;\n");
        Previewer previewer;
        previewer.start(emptyZig, false, "name");
        QTRY_VERIFY(!previewer.readingText());
        QCOMPARE(previewer.item().value("kind").toString(), QString("code"));
        previewer.show(mainZig);
        QTRY_VERIFY(!previewer.readingText());
        QCOMPARE(previewer.viewer(), QString("text"));
        QCOMPARE(previewer.item().value("kind").toString(), QString("code"));

        QQmlComponent paneComp(&engine);
        paneComp.setData(R"(
            import QtQuick
            Item {
                width: 420; height: 500
                property var currentItem: ({})
                property var fakePane: ({ current: currentItem, inTrash: false, paneBackend: backend, paneFileOps: fileOps })
                PreviewPane {
                    id: pane
                    objectName: "pane"
                    anchors.fill: parent
                    folderPane: parent.fakePane
                }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/PreviewPaneGlyphTest.qml"));
        QVERIFY2(paneComp.isReady(), qPrintable(paneComp.errorString()));
        std::unique_ptr<QObject> host(paneComp.create());
        QVERIFY(host);
        QObject *pane = host->findChild<QObject *>("pane");
        QVERIFY(pane);

        // Code and CSV are listed as text in PreviewPane.
        host->setProperty("currentItem", QVariantMap{{"name", "app.py"}, {"path", pyFile}, {"isDir", false},
                                                     {"kind", "code"}, {"mime", "text/x-python"}, {"extension", "PY"},
                                                     {"size", 32}, {"modified", QFileInfo(pyFile).lastModified()}});
        QCOMPARE(pane->property("listed").toBool(), true);
        host->setProperty("currentItem", QVariantMap{{"name", "data.csv"}, {"path", csvFile}, {"isDir", false},
                                                     {"kind", "spreadsheet"}, {"mime", "text/csv"}, {"extension", "CSV"},
                                                     {"size", 20}, {"modified", QFileInfo(csvFile).lastModified()}});
        QCOMPARE(pane->property("listed").toBool(), true);

        // Every file type resolves its matching hero Glyph in PreviewPane.
        QObject *hero = pane->findChild<QObject *>("heroGlyph");
        QVERIFY(hero);
        for (const Case &c : cases) {
            host->setProperty("currentItem", QVariantMap{{"name", QFileInfo(c.path).fileName()}, {"path", c.path},
                                                         {"isDir", false}, {"kind", c.kind}, {"mime", c.mime},
                                                         {"extension", c.ext}, {"size", 10},
                                                         {"modified", QFileInfo(c.path).lastModified()}});
            QCOMPARE(pane->property("listed").toBool(), c.listed);
            QCOMPARE(hero->property("name").toString(), c.glyph);
        }
    }

    void ctrlLReselectsOpenPathBarAndRespectsModals()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("alpha");
        QDir(dir.path()).mkdir("beta");
        write(dir.filePath("note.txt"), "x");
        Translator translator(dir.filePath("language"), dir.path());
        Theme theme(dir.filePath("theme"));
        Places places(dir.path());
        Thumbnails thumbnails(dir.filePath("cache"));
        Plugins plugins(QStringLiteral("en"), {});
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        Windows windows(&engine, &plugins);
        Backend *backend = windows.open(dir.path());
        QVERIFY(backend);
        QTRY_COMPARE(backend->folder()->count(), 3);
        auto *window = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
        QVERIFY(window);
        window->setProperty("settled", true);
        window->resize(900, 600);
        window->show();
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QVERIFY(QTest::qWaitForWindowActive(window));
        QCoreApplication::processEvents();

        auto *pane = window->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        const auto type = [&](const QString &text) {
            for (const char ch : text.toUtf8())
                QTest::keyClick(window, ch);
        };
        const auto pathField = [&]() -> QQuickItem * {
            QQuickItem *focused = window->activeFocusItem();
            if (focused && focused->property("placeholderText").toString().startsWith("A folder"))
                return focused;
            return nullptr;
        };

        // After entering an invalid path, the path bar stays open with no
        // selection; pressing Ctrl+L selects all text so typing replaces it.
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(pane->property("editingPath").toBool() && pathField());
        QCOMPARE(pathField()->property("selectedText").toString(), pathField()->property("text").toString());

        const QString bogus = dir.filePath("does-not-exist");
        type(bogus);
        QCOMPARE(pathField()->property("text").toString(), bogus);
        QTest::keyClick(window, Qt::Key_Return);
        QCoreApplication::processEvents();
        QVERIFY(pane->property("editingPath").toBool());
        QCOMPARE(pathField()->property("selectedText").toString(), QString());

        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(pane->property("editingPath").toBool());
        QCOMPARE(pathField()->property("selectedText").toString(), bogus);

        const QString beta = dir.filePath("beta");
        type(beta);
        QCOMPARE(pathField()->property("text").toString(), beta);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(backend->path(), beta);
        QTRY_VERIFY(!pane->property("editingPath").toBool());

        // 2) After Tab-completing in the open path bar, Alt+D / Ctrl+L selects
        // all text so typing a replacement path replaces instead of appending.
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(pane->property("editingPath").toBool() && pathField());
        type(dir.filePath("al"));
        QTest::keyClick(window, Qt::Key_Tab);
        QCoreApplication::processEvents();
        QCOMPARE(pathField()->property("text").toString(), dir.filePath("alpha") + "/");
        QCOMPARE(pathField()->property("selectedText").toString(), QString());

        QTest::keyClick(window, Qt::Key_D, Qt::AltModifier);
        QCoreApplication::processEvents();
        QCOMPARE(pathField()->property("selectedText").toString(), dir.filePath("alpha") + "/");
        type(dir.path());
        QCOMPARE(pathField()->property("text").toString(), dir.path());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(backend->path(), dir.path());
        QTRY_VERIFY(!pane->property("editingPath").toBool());

        // 3) Ctrl+L switches cleanly from search to the path bar and cancels
        // any pending debounced search so it cannot fire in the next folder.
        QTest::keyClick(window, Qt::Key_Slash);
        QTRY_VERIFY(window->activeFocusItem() && !pane->property("editingPath").toBool());
        type("alpha");
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(pane->property("editingPath").toBool() && pathField());
        QCOMPARE(pathField()->property("selectedText").toString(), pathField()->property("text").toString());
        type(beta);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(backend->path(), beta);
        QTRY_VERIFY(!pane->property("editingPath").toBool());
        // Negative invariant: wait past PathBar's 150 ms searchDelay to confirm cancelled search never fires.
        QTest::qWait(220);
        QCOMPARE(backend->folder()->query(), QString());
        QTest::keyClick(window, Qt::Key_Slash);
        QTRY_VERIFY(window->activeFocusItem());
        QCOMPARE(window->activeFocusItem()->property("text").toString(), QString());
        QTest::keyClick(window, Qt::Key_Escape);
        QCoreApplication::processEvents();

        // 4) Ctrl+L does not fire while a modal dialog (asking) is open.
        backend->navigate(dir.path());
        QTRY_COMPARE(backend->folder()->count(), 3);
        QMetaObject::invokeMethod(pane, "openRename", Q_ARG(QVariant, backend->folder()->get(0)));
        QTRY_VERIFY(pane->property("asking").toBool());
        QQuickItem *renameField = window->activeFocusItem();
        QVERIFY(renameField);
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(!pane->property("editingPath").toBool());
        QCOMPARE(window->activeFocusItem(), renameField);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!pane->property("asking").toBool());

        // 5) Ctrl+L does not fire while HelpOverlay (helpVisible) is open.
        window->setProperty("helpVisible", true);
        QTRY_VERIFY(window->property("helpVisible").toBool());
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(!pane->property("editingPath").toBool());
        window->setProperty("helpVisible", false);
        QTRY_VERIFY(!window->property("helpVisible").toBool());

        closeAndFlush(window);
    }

    void columnsKeepActiveColumnVisibleInNarrowAndMediumViewports_data()
    {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("ltr") << false;
        QTest::newRow("rtl") << true;
    }

    void columnsKeepActiveColumnVisibleInNarrowAndMediumViewports()
    {
        QFETCH(bool, mirrored);
        QTemporaryDir home;
        QVERIFY(home.isValid());
        QVERIFY(QDir(home.path()).mkpath("Pictures/sub"));
        write(home.filePath("Pictures/sub/nested.txt"), "x");
        write(home.filePath("Pictures/photo.png"), "x");
        Backend backend(home.path());
        backend.navigate(home.filePath("Pictures"));
        QTRY_COMPARE(backend.folder()->rowCount(), 2);

        Theme theme(home.filePath("theme"));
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
                property bool mirrored
                width: 315; height: 500; visible: true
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
                Item {
                    anchors.fill: parent
                    LayoutMirroring.enabled: win.mirrored
                    LayoutMirroring.childrenInherit: true
                    FolderColumns {
                        id: columns
                        objectName: "columns"
                        anchors.fill: parent
                        detailsPane: mockPane
                    }
                }
                function scrollOldest() {
                    const flick = Array.from(columns.children).find(c => c.contentX !== undefined)
                    flick.contentX = win.mirrored ? flick.contentWidth - flick.width : 0
                }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ColumnsViewportTest.qml"));
        std::unique_ptr<QObject> root(component.createWithInitialProperties({{"mirrored", mirrored}}));
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *columns = window->findChild<QQuickItem *>("columns");
        QVERIFY(columns);

        const auto findList = [&](const QString &path) -> QQuickItem * {
            QQuickItem *found = nullptr;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (found)
                    return;
                if (item->inherits("QQuickListView")) {
                    auto *model = qobject_cast<FolderModel *>(item->property("model").value<QObject *>());
                    if (model && model->path() == path) {
                        found = item;
                        return;
                    }
                }
                for (QQuickItem *child : item->childItems())
                    walk(child);
            };
            walk(columns);
            return found;
        };
        const auto detailsItem = [&]() -> QQuickItem * {
            return columns->property("details").value<QQuickItem *>();
        };
        const auto xInColumns = [&](QQuickItem *item) {
            return item->mapToItem(columns, QPointF(0, 0)).x();
        };

        QQuickItem *here = findList(home.filePath("Pictures"));
        QVERIFY(here);
        const int fileRow = backend.folder()->indexOf("photo.png");
        const int dirRow = backend.folder()->indexOf("sub");
        QVERIFY(fileRow >= 0 && dirRow >= 0);

        // 1. Narrow viewport (~315 px, e.g. 511 px tiled window minus sidebar):
        // selecting a file hides detailsColumn so `here` stays fully visible;
        // selecting a subfolder never pushes `here` past the leading edge.
        root->setProperty("cursor", fileRow);
        QCoreApplication::processEvents();
        QVERIFY(!detailsItem());
        QTRY_VERIFY2(xInColumns(here) >= 0.0 && xInColumns(here) + here->width() <= columns->width() + 0.5,
                     qPrintable(QString("narrow file: here=[%1,%2] in [0,%3]")
                                    .arg(xInColumns(here)).arg(xInColumns(here) + here->width()).arg(columns->width())));

        root->setProperty("cursor", dirRow);
        QCoreApplication::processEvents();
        QTRY_VERIFY2(xInColumns(here) >= 0.0 && xInColumns(here) + here->width() <= columns->width() + 0.5,
                     qPrintable(QString("narrow folder: here=[%1,%2] in [0,%3]")
                                    .arg(xInColumns(here)).arg(xInColumns(here) + here->width()).arg(columns->width())));

        // 2. Medium viewport (~684 px, default 875x600 chooser minus sidebar):
        // detailsColumn fits beside `here`, fills the remaining width, and
        // scrolls past the ancestor column completely instead of leaving a
        // half-clipped fragment beside the sidebar.
        window->resize(684, 500);
        root->setProperty("cursor", fileRow);
        QTRY_VERIFY(detailsItem() && detailsItem()->isVisible());
        QTRY_COMPARE(detailsItem()->width(), 684.0 - 261.0);
        QTRY_VERIFY2(mirrored ? qAbs(xInColumns(here) + here->width() - 684.0) < 1.0
                              : qAbs(xInColumns(here)) < 1.0,
                     qPrintable(QString("medium: here=[%1,%2]").arg(xInColumns(here)).arg(xInColumns(here) + here->width())));
        QQuickItem *ancestor = nullptr;
        QTRY_VERIFY((ancestor = findList(home.path())) != nullptr);
        if (mirrored)
            QTRY_VERIFY2(xInColumns(ancestor) >= 684.0 - 0.5,
                         qPrintable(QString("medium rtl ancestor clipped at x=%1").arg(xInColumns(ancestor))));
        else
            QTRY_VERIFY2(xInColumns(ancestor) + ancestor->width() <= 0.5,
                         qPrintable(QString("medium ltr ancestor clipped at right=%1").arg(xInColumns(ancestor) + ancestor->width())));

        // Scrolling back to the oldest ancestor still brings it fully into view.
        QMetaObject::invokeMethod(root.get(), "scrollOldest");
        QTRY_VERIFY2(xInColumns(ancestor) >= -0.5 && xInColumns(ancestor) + ancestor->width() <= 684.5,
                     qPrintable(QString("scrolled ancestor=[%1,%2]").arg(xInColumns(ancestor)).arg(xInColumns(ancestor) + ancestor->width())));

        // 3. Wide viewport (~1089 px, default 1280 window minus sidebar):
        // ancestor + here + detailsColumn all fit whole without clipping.
        window->resize(1089, 500);
        QTRY_VERIFY(detailsItem() && detailsItem()->isVisible());
        QTRY_COMPARE(detailsItem()->width(), 1089.0 - 2.0 * 261.0);
        QTRY_VERIFY2(xInColumns(ancestor) >= -0.5 && xInColumns(ancestor) + ancestor->width() <= 1089.5,
                     qPrintable(QString("wide ancestor=[%1,%2]").arg(xInColumns(ancestor)).arg(xInColumns(ancestor) + ancestor->width())));

        // 4. Shrinking back to narrow while `Opens with` in detailsColumn has
        // keyboard focus unloads detailsColumn and returns focus to `here`.
        window->resize(684, 500);
        QTRY_VERIFY(detailsItem() && detailsItem()->property("takesKeyboard").toBool());
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        QMetaObject::invokeMethod(detailsItem(), "focusKeyboard");
        QTRY_VERIFY(detailsItem()->property("hasKeyboard").toBool());
        QVERIFY(!here->hasActiveFocus());
        window->resize(315, 500);
        QTRY_VERIFY(!detailsItem());
        QTRY_VERIFY(here->hasActiveFocus());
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

        const QByteArray wasConfig = qgetenv("XDG_CONFIG_HOME");
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(config.path()));
        const QFont appFont = QGuiApplication::font();
        const auto restore = qScopeGuard([&] {
            if (wasConfig.isEmpty())
                qunsetenv("XDG_CONFIG_HOME");
            else
                qputenv("XDG_CONFIG_HOME", wasConfig);
            QGuiApplication::setFont(appFont);
        });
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

    void openingBrokenSymlinksAndLoopsReportsTheLinkError()
    {
        QTemporaryDir dir;
        const QString brokenTxt = dir.filePath("broken-symlink.txt");
        const QString brokenZip = dir.filePath("broken.zip");
        const QString loopA = dir.filePath("loop-a");
        const QString loopB = dir.filePath("loop-b");
        QVERIFY(QFile::link("/nonexistent/path/nowhere.txt", brokenTxt));
        QVERIFY(QFile::link("/nonexistent/path/nowhere.zip", brokenZip));
        QVERIFY(QFile::link("loop-b", loopA));
        QVERIFY(QFile::link("loop-a", loopB));

        FileOps ops;
        Backend backend(dir.path());
        backend.setFileOps(&ops);

        // Broken symlink: reports missing target instead of launching a text editor.
        backend.open(brokenTxt);
        QCOMPARE(backend.message(), QString("Can't open broken-symlink.txt: the link's target doesn't exist."));
        QCOMPARE(FileOps::openInDefaultApp(brokenTxt), backend.message());
        QVERIFY(FileOps::defaultAppFor(brokenTxt).isEmpty());
        QVERIFY(ops.appsFor(brokenTxt).isEmpty());
        QVERIFY(!ops.canExtract({brokenZip}));

        // Broken archive symlink: reports missing target instead of extracting.
        backend.open(brokenZip);
        QCOMPARE(backend.message(), QString("Can't open broken.zip: the link's target doesn't exist."));
        QVERIFY(ops.busy().isEmpty());

        // Symlink loop: reports a loop instead of "No app is set up...".
        backend.open(loopA);
        QCOMPARE(backend.message(), QString("Can't open loop-a: the link loops back on itself."));
        QCOMPARE(FileOps::openInDefaultApp(loopA), backend.message());
        QVERIFY(FileOps::defaultAppFor(loopA).isEmpty());
        QVERIFY(ops.appsFor(loopA).isEmpty());

        // Even in chooser mode, opening a broken symlink reports the problem instead of picking it.
        backend.setChoosing(true);
        QSignalSpy chosen(&backend, &Backend::chosen);
        backend.open(brokenTxt);
        QCOMPARE(chosen.count(), 0);
        QCOMPARE(backend.message(), QString("Can't open broken-symlink.txt: the link's target doesn't exist."));

        // Symlink whose target lies inside an unreadable folder reports permission refused.
        if (::geteuid() != 0) {
            const QString secret = dir.filePath("secret");
            QVERIFY(QDir().mkdir(secret));
            write(secret + "/note.txt", "top secret");
            const QString unreadableLink = dir.filePath("unreadable.txt");
            QVERIFY(QFile::link(secret + "/note.txt", unreadableLink));
            QCOMPARE(::chmod(QFile::encodeName(secret).constData(), 0000), 0);
            const auto restorePerms = qScopeGuard([&] { ::chmod(QFile::encodeName(secret).constData(), 0700); });
            backend.setChoosing(false);
            backend.open(unreadableLink);
            QCOMPARE(backend.message(), QString("Can't open unreadable.txt: permission was refused."));
            QCOMPARE(FileOps::openInDefaultApp(unreadableLink), backend.message());
            const auto listed = FolderModel::list(dir.path(), false, "name", nullptr);
            auto it = std::find_if(listed.begin(), listed.end(), [](const auto &e) { return e.name == "unreadable.txt"; });
            QVERIFY(it != listed.end());
            QCOMPARE(it->kind, QString("unreadable"));
            QCOMPARE(it->mime, QString("inode/symlink"));
            QCOMPARE(it->size, qint64(-1));
            backend.describe(FolderModel::toMap(*it));
            QTRY_COMPARE(backend.details().value("kind").toString(), QString("unreadable"));
            QCOMPARE(backend.details().value("linkTarget").toString(), secret + "/note.txt");
        }
    }

    void folderModelAndDetailsIdentifyBrokenSymlinksAndLoops()
    {
        QTemporaryDir dir;
        const QString realTxt = dir.filePath("real.txt");
        const QString goodLink = dir.filePath("good-link.txt");
        const QString brokenTxt = dir.filePath("broken-symlink.txt");
        const QString loopA = dir.filePath("loop-a");
        const QString loopB = dir.filePath("loop-b");
        write(realTxt, "hello");
        QVERIFY(QFile::link(realTxt, goodLink));
        QVERIFY(QFile::link("/nonexistent/path/nowhere.txt", brokenTxt));
        QVERIFY(QFile::link("loop-b", loopA));
        QVERIFY(QFile::link("loop-a", loopB));

        const auto findEntry = [](const QVector<FolderModel::Entry> &entries, const QString &name) {
            for (const auto &e : entries)
                if (e.name == name)
                    return e;
            return FolderModel::Entry{};
        };

        const auto entries = FolderModel::list(dir.path(), false, "name", nullptr);
        const auto good = findEntry(entries, "good-link.txt");
        const auto broken = findEntry(entries, "broken-symlink.txt");
        const auto loop = findEntry(entries, "loop-a");

        // Valid symlinks still follow their target normally.
        QCOMPARE(good.kind, QString("text"));
        QCOMPARE(good.mime, QString("text/plain"));
        QCOMPARE(good.size, qint64(5));
        QCOMPARE(good.extension, QString("TXT"));

        // Broken symlinks and symlink loops are not misclassified as text files
        // or sized by their link path length.
        QCOMPARE(broken.kind, QString("broken"));
        QCOMPARE(broken.mime, QString("inode/symlink"));
        QCOMPARE(broken.size, qint64(-1));
        QCOMPARE(broken.extension, QString());
        QVERIFY(!broken.isDir);

        QCOMPARE(loop.kind, QString("loop"));
        QCOMPARE(loop.mime, QString("inode/symlink"));
        QCOMPARE(loop.size, qint64(-1));
        QCOMPARE(loop.extension, QString());
        QVERIFY(!loop.isDir);

        // entryFor() and search() classify invalid symlinks the same way as list().
        const QMimeDatabase mimes;
        const auto brokenFor = FolderModel::entryFor(QFileInfo(brokenTxt), mimes);
        QCOMPARE(brokenFor.kind, broken.kind);
        QCOMPARE(brokenFor.mime, broken.mime);
        QCOMPARE(brokenFor.size, broken.size);
        const auto loopFor = FolderModel::entryFor(QFileInfo(loopA), mimes);
        QCOMPARE(loopFor.kind, loop.kind);
        QCOMPARE(loopFor.mime, loop.mime);
        const auto searched = FolderModel::search(dir.path(), "broken", false, "name");
        QCOMPARE(searched.size(), 1);
        QCOMPARE(searched.first().kind, QString("broken"));
        QCOMPARE(searched.first().mime, QString("inode/symlink"));

        // Backend::describe() reports link metadata without blank text or permissions.
        Backend backend(dir.path());
        backend.describe(FolderModel::toMap(broken));
        QTRY_COMPARE(backend.details().value("linkTarget").toString(), QString("/nonexistent/path/nowhere.txt"));
        QCOMPARE(backend.details().value("kind").toString(), QString("broken"));
        QCOMPARE(backend.details().value("mime").toString(), QString("inode/symlink"));
        QVERIFY(!backend.details().contains("permissions"));
        QVERIFY(!backend.details().contains("text"));

        backend.describe(FolderModel::toMap(loop));
        QTRY_COMPARE(backend.details().value("linkTarget").toString(), QString("loop-b"));
        QCOMPARE(backend.details().value("kind").toString(), QString("loop"));
        QCOMPARE(backend.details().value("mime").toString(), QString("inode/symlink"));
        QVERIFY(!backend.details().contains("permissions"));
        QVERIFY(!backend.details().contains("text"));

        // If a broken link's target later appears outside the watched folder,
        // describing the stale entry refreshes kind, mime, permissions, and text.
        const QString repairableTarget = dir.filePath("later-target.txt");
        const QString repairableLink = dir.filePath("repairable.txt");
        QVERIFY(QFile::link(repairableTarget, repairableLink));
        const FolderModel::Entry staleBroken = FolderModel::entryFor(QFileInfo(repairableLink), QMimeDatabase());
        QCOMPARE(staleBroken.kind, QString("broken"));
        write(repairableTarget, "repaired body");
        backend.describe(FolderModel::toMap(staleBroken));
        QTRY_COMPARE(backend.details().value("kind").toString(), QString("text"));
        QCOMPARE(backend.details().value("mime").toString(), QString("text/plain"));
        QVERIFY(backend.details().contains("permissions"));
        QCOMPARE(backend.details().value("text").toString(), QString("repaired body"));

        // PreviewPane shows honest link details with no blank Permissions row,
        // no text preview frame, and no misleading Open button.
        Theme theme(dir.filePath("theme"));
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}, {"dateLocale", ""}});
        engine.rootContext()->setContextProperty("places", QVariantMap{{"devices", QVariantList()}, {"home", dir.path()}});
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        QQmlComponent component(&engine);
        component.setData("import QtQuick\n"
                          "PreviewPane {\n"
                          "    width: 320; height: 640\n"
                          "    folderPane: QtObject {\n"
                          "        property var current: ({})\n"
                          "        property bool inTrash: false\n"
                          "        property var paneBackend: ({path: ''})\n"
                          "        property var paneFileOps: QtObject {\n"
                          "            signal modesChanged(var paths)\n"
                          "            function appsFor() { return [{ name: 'Neovim', id: 'nvim', isDefault: true }, { name: 'Plain', id: 'plain', isDefault: false }] }\n"
                          "            function defaultAppName() { return 'Neovim' }\n"
                          "        }\n"
                          "    }\n"
                          "    function all(item) { return Array.from(item.children).reduce((found, child) => found.concat(all(child)), [item]) }\n"
                          "    function said() { return all(this).filter(item => item.text !== undefined && item.visible).map(item => item.text).join('\\n') }\n"
                          "}\n",
                          QUrl::fromLocalFile(sourceFolder() + "/PreviewPaneBrokenLinkTest.qml"));
        std::unique_ptr<QObject> pane(component.create());
        QVERIFY2(pane, qPrintable(component.errorString()));
        const auto said = [&] {
            QVariant result;
            QMetaObject::invokeMethod(pane.get(), "said", Q_RETURN_ARG(QVariant, result));
            return result.toString();
        };

        pane->property("folderPane").value<QObject *>()->setProperty("current", FolderModel::toMap(broken));
        QTRY_VERIFY2(said().contains("/nonexistent/path/nowhere.txt"), qPrintable(said()));
        QVERIFY2(said().contains("Broken link"), qPrintable(said()));
        QVERIFY2(said().contains("Target"), qPrintable(said()));
        QVERIFY2(!said().contains("Plain text"), qPrintable(said()));
        QVERIFY2(!said().contains("29 B"), qPrintable(said()));
        QVERIFY2(!said().contains("Permissions"), qPrintable(said()));
        QVERIFY2(!said().contains("Open with"), qPrintable(said()));
        QVERIFY2(!said().contains("Neovim"), qPrintable(said()));
        QVERIFY(!pane->property("listed").toBool());

        pane->property("folderPane").value<QObject *>()->setProperty("current", FolderModel::toMap(loop));
        QTRY_VERIFY2(said().contains("loop-b"), qPrintable(said()));
        QVERIFY2(said().contains("Link loop"), qPrintable(said()));
        QVERIFY2(said().contains("Target"), qPrintable(said()));
        QVERIFY2(!said().contains("Permissions"), qPrintable(said()));
        QVERIFY2(!said().contains("Open with"), qPrintable(said()));
        QVERIFY(!pane->property("listed").toBool());
    }

    void helpOverlayFitsWithoutTruncationAndScrollsWhenCompact()
    {
        QTemporaryDir dir;
        const QByteArray wasConfig = qgetenv("XDG_CONFIG_HOME");
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(dir.path()));
        const QFont appFont = QGuiApplication::font();
        const auto restore = qScopeGuard([&] {
            if (wasConfig.isEmpty())
                qunsetenv("XDG_CONFIG_HOME");
            else
                qputenv("XDG_CONFIG_HOME", wasConfig);
            QGuiApplication::setFont(appFont);
        });
        QDir(dir.path()).mkpath("omarchy");
        const QString shellPath = dir.filePath("omarchy/shell.toml");
        write(shellPath, "[font]\nbase-size = 12\n");

        Theme theme(dir.filePath("theme"));
        theme.followSystemFont();
        QCOMPARE(theme.textScale(), 1.0);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        QStringList problems;
        QObject::connect(&engine, &QQmlEngine::warnings, [&](const QList<QQmlError> &warnings) {
            for (const QQmlError &warning : warnings)
                problems << warning.toString();
        });

        QQmlComponent component(&engine);
        component.setData(R"qml(
            import QtQuick
            import QtQuick.Controls
            ApplicationWindow {
                id: win
                width: 1280
                height: 800
                visible: true
                HelpOverlay {
                    id: overlay
                    objectName: "overlay"
                    anchors.fill: parent
                }
            }
        )qml", QUrl("qrc:/FolioUI/"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QCoreApplication::processEvents();

        auto *overlay = window->findChild<QQuickItem *>("overlay");
        QVERIFY(overlay);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join("\n")));

        // Repeater delegates live in the visual tree (childItems) rather than
        // QObject's child tree, so walk childItems() recursively.
        auto allItems = [](QQuickItem *start) {
            QList<QQuickItem *> result;
            QList<QQuickItem *> stack{start};
            while (!stack.isEmpty()) {
                QQuickItem *item = stack.takeLast();
                result << item;
                for (QQuickItem *child : item->childItems())
                    stack << child;
            }
            return result;
        };
        auto findFlick = [&]() -> QQuickItem * {
            for (QQuickItem *child : allItems(overlay)) {
                if (child->inherits("QQuickFlickable"))
                    return child;
            }
            return nullptr;
        };
        auto findScrollBar = [&]() -> QQuickItem * {
            for (QQuickItem *child : allItems(overlay)) {
                if (child->inherits("QQuickScrollBar"))
                    return child;
            }
            return nullptr;
        };
        auto findDescriptions = [&]() {
            QList<QQuickItem *> result;
            for (QQuickItem *child : allItems(overlay)) {
                if (child->objectName() == "shortcutDescription")
                    result << child;
            }
            return result;
        };

        // At 1280x800 (Folio's default size), two balanced columns expand past
        // the old 400 px column cap with no horizontal overflow; when the window
        // is wide enough for the installed font's natural two-column width
        // (<= 1280 on Omarchy's monospace font; wider on bare container fallback
        // fonts), no shortcut description truncates.
        QTRY_COMPARE(overlay->property("columnCount").toInt(), 2);
        QCoreApplication::processEvents();
        QQuickItem *flick = findFlick();
        QVERIFY(flick);
        QQuickItem *card = flick->parentItem();
        QVERIFY(card);
        QQuickItem *scrollBar = findScrollBar();
        QVERIFY(scrollBar);
        auto *thumb = scrollBar->property("contentItem").value<QQuickItem *>();
        QVERIFY(thumb);
        QVERIFY2(card->width() > 900, qPrintable(QString("card stayed narrow at %1").arg(card->width())));
        QVERIFY2(flick->property("contentWidth").toReal() <= flick->width() + 0.5,
                 qPrintable(QString("horizontal overflow at 1280x800: contentWidth=%1 width=%2")
                                .arg(flick->property("contentWidth").toReal()).arg(flick->width())));
        QCOMPARE(thumb->isVisible(), flick->property("contentHeight").toReal() > flick->height());
        QQuickItem *contentCol = nullptr;
        for (QQuickItem *child : flick->property("contentItem").value<QQuickItem *>()->childItems()) {
            if (child->implicitWidth() > 0) {
                contentCol = child;
                break;
            }
        }
        QVERIFY(contentCol);
        const int naturalWidth = qMax(1280, qCeil(contentCol->implicitWidth()) + 96);
        if (window->width() < naturalWidth) {
            window->resize(naturalWidth, 800);
            QTRY_VERIFY(card->width() >= contentCol->implicitWidth() + 47);
            QCoreApplication::processEvents();
        }
        const auto descriptions = findDescriptions();
        QVERIFY2(descriptions.size() >= 30, qPrintable(QString("only %1 descriptions found").arg(descriptions.size())));
        for (QQuickItem *desc : descriptions) {
            QVERIFY2(!desc->property("truncated").toBool(),
                     qPrintable(QString("truncated at %1x800: \"%2\" (width=%3, implicitWidth=%4)")
                                    .arg(window->width())
                                    .arg(desc->property("text").toString())
                                    .arg(desc->width())
                                    .arg(desc->implicitWidth())));
        }

        // At 480x480 (narrow window), it collapses cleanly to 1 column with no
        // horizontal overflow and immediately shows the scroll bar when tall.
        window->resize(480, 480);
        QTRY_COMPARE(overlay->property("columnCount").toInt(), 1);
        QCoreApplication::processEvents();
        QVERIFY2(card->width() <= 480, qPrintable(QString("card width %1 > 480").arg(card->width())));
        QVERIFY2(card->height() <= 480, qPrintable(QString("card height %1 > 480").arg(card->height())));
        QVERIFY2(flick->property("contentWidth").toReal() <= flick->width() + 0.5,
                 qPrintable(QString("horizontal overflow at 480x480: contentWidth=%1 width=%2")
                                .arg(flick->property("contentWidth").toReal()).arg(flick->width())));
        for (QQuickItem *desc : findDescriptions()) {
            QQuickItem *row = desc->parentItem();
            QVERIFY(row);
            const QPointF rightEdge = row->mapToItem(card, QPointF(row->width(), 0));
            QVERIFY2(rightEdge.x() <= card->width() + 0.5,
                     qPrintable(QString("row overflows card at 480x480: right=%1 cardWidth=%2")
                                    .arg(rightEdge.x()).arg(card->width())));
        }
        QVERIFY(flick->property("contentHeight").toReal() > flick->height());
        QTRY_VERIFY(thumb->isVisible());

        // At larger text scale (1.25x) on 1280x800, columnCount drops to 1 so
        // descriptions still don't truncate and the scroll bar stays visible.
        window->resize(1280, 800);
        const QString tmp = dir.filePath("shell.tmp");
        write(tmp, "[font]\nbase-size = 15\n");
        QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(shellPath).constData()), 0);
        QTRY_COMPARE_WITH_TIMEOUT(theme.textScale(), 1.25, 2000);
        QTRY_COMPARE(overlay->property("columnCount").toInt(), 1);
        QCoreApplication::processEvents();
        for (QQuickItem *desc : findDescriptions()) {
            QVERIFY2(!desc->property("truncated").toBool(),
                     qPrintable(QString("truncated at 1280x800 1.25x: \"%1\"").arg(desc->property("text").toString())));
        }
        QTRY_VERIFY(thumb->isVisible());

        // A single-group overlay (like PreviewWindow) never creates empty
        // columns even on a window wide enough for multiple columns.
        window->resize(1600, 760);
        QTRY_COMPARE(overlay->property("columnCount").toInt(), 2);
        QVariantList singleGroup{
            QVariantMap{
                {"title", "Preview"},
                {"shortcuts", QVariantList{
                    QVariantList{"Previous / next file", QVariantList{QVariantList{"←"}, QVariantList{"→"}}},
                    QVariantList{"Back / ahead 5 seconds", QVariantList{QVariantList{"Shift", "←"}, QVariantList{"Shift", "→"}}},
                }},
            }
        };
        overlay->setProperty("groups", singleGroup);
        QTRY_COMPARE(overlay->property("columnCount").toInt(), 1);
        QCoreApplication::processEvents();
        for (QQuickItem *desc : findDescriptions()) {
            QVERIFY2(!desc->property("truncated").toBool(),
                     qPrintable(QString("preview description truncated: %1").arg(desc->property("text").toString())));
        }
        QTRY_VERIFY(!thumb->isVisible());
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join("\n")));
        window->close();
    }

    void newFolderCancelCleansUpEmptyFolderAndUndo()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("created-dir"));
        FileOps::forgetHistory();

        Translator translator(dir.filePath("language"), dir.path());
        Theme theme(dir.filePath("theme"));
        Places places(dir.path());
        Thumbnails thumbnails(dir.filePath("cache"));
        Plugins plugins(QStringLiteral("en"), {});
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        Windows windows(&engine, &plugins);
        Backend *backend = windows.open(dir.path());
        QVERIFY(backend);
        QTRY_COMPARE(backend->folder()->count(), 1);
        auto *window = qobject_cast<QQuickWindow *>(windows.findChildren<QQuickWindow *>().isEmpty()
                                                    ? QGuiApplication::topLevelWindows().last()
                                                    : windows.findChildren<QQuickWindow *>().first());
        QVERIFY(window);
        window->setProperty("settled", true);
        window->resize(900, 640);
        window->show();
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QVERIFY(QTest::qWaitForWindowActive(window));
        QCoreApplication::processEvents();

        auto *pane = window->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        auto *fileOps = pane->property("paneFileOps").value<FileOps *>();
        QVERIFY(fileOps);
        QMetaObject::invokeMethod(pane, "focusView");
        QTRY_VERIFY(pane->property("fileKeys").toBool());

        const auto typeText = [&](const char *text) {
            for (const char *p = text; *p; ++p)
                QTest::keyClick(window, *p);
        };

        // 1. Ctrl+Shift+N -> clashing name -> Enter (inline error) -> Escape:
        // removes the temporary Untitled Folder and drops its undo entry.
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(pane->property("asking").toBool());
        QVERIFY(QFileInfo(dir.filePath("Untitled Folder")).isDir());
        QCOMPARE(fileOps->undoName(), QString("Undo New Folder"));
        QQuickItem *field = window->activeFocusItem();
        QVERIFY(field);
        QCOMPARE(field->property("text").toString(), QString("Untitled Folder"));
        typeText("created-dir");
        QCOMPARE(field->property("text").toString(), QString("created-dir"));
        QTest::keyClick(window, Qt::Key_Return);
        QCoreApplication::processEvents();
        QVERIFY(pane->property("asking").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!pane->property("asking").toBool());
        QVERIFY(!QFileInfo::exists(dir.filePath("Untitled Folder")));
        QVERIFY(QFileInfo(dir.filePath("created-dir")).isDir());
        QCOMPARE(fileOps->undoName(), QString());

        // 2. Ctrl+Shift+N -> immediate Escape: removes Untitled Folder and
        // leaves any earlier undo and redo history intact.
        write(dir.filePath("a.txt"), "x");
        QCOMPARE(fileOps->rename(dir.filePath("a.txt"), "b.txt"), QString());
        QCOMPARE(fileOps->undoName(), QString("Undo Rename"));
        QTRY_VERIFY(pane->property("fileKeys").toBool());
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(pane->property("asking").toBool());
        QVERIFY(QFileInfo(dir.filePath("Untitled Folder")).isDir());
        QCOMPARE(fileOps->undoName(), QString("Undo New Folder"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!pane->property("asking").toBool());
        QVERIFY(!QFileInfo::exists(dir.filePath("Untitled Folder")));
        QCOMPARE(fileOps->undoName(), QString("Undo Rename"));

        fileOps->undo();
        QTRY_VERIFY(fileOps->busy().isEmpty());
        QVERIFY(QFileInfo::exists(dir.filePath("a.txt")));
        QTRY_VERIFY(pane->property("fileKeys").toBool());
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(pane->property("asking").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!pane->property("asking").toBool());
        QVERIFY(!QFileInfo::exists(dir.filePath("Untitled Folder")));
        fileOps->redo();
        QTRY_VERIFY(fileOps->busy().isEmpty());
        QVERIFY(QFileInfo::exists(dir.filePath("b.txt")));

        // 3. Ctrl+Shift+N -> Enter accepts the default "Untitled Folder".
        QTRY_VERIFY(pane->property("fileKeys").toBool());
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(pane->property("asking").toBool());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!pane->property("asking").toBool());
        QVERIFY(QFileInfo(dir.filePath("Untitled Folder")).isDir());
        QCOMPARE(fileOps->undoName(), QString("Undo New Folder"));

        // 4. Ctrl+Shift+N -> type new name -> Enter renames cleanly.
        QTRY_VERIFY(pane->property("fileKeys").toBool());
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(pane->property("asking").toBool());
        QVERIFY(QFileInfo(dir.filePath("Untitled Folder 2")).isDir());
        typeText("my-folder");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!pane->property("asking").toBool());
        QVERIFY(QFileInfo(dir.filePath("my-folder")).isDir());
        QVERIFY(!QFileInfo::exists(dir.filePath("Untitled Folder 2")));

        // 5. Regular rename cancel never removes the folder, and discarding
        // refuses non-empty or unrelated folders.
        QMetaObject::invokeMethod(pane, "renameFolder", Q_ARG(QVariant, dir.filePath("created-dir")));
        QTRY_VERIFY(pane->property("asking").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!pane->property("asking").toBool());
        QVERIFY(QFileInfo(dir.filePath("created-dir")).isDir());
        fileOps->discardNewFolder(dir.filePath("created-dir"));
        QVERIFY(QFileInfo(dir.filePath("created-dir")).isDir());

        QTRY_VERIFY(pane->property("fileKeys").toBool());
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(pane->property("asking").toBool());
        write(dir.filePath("Untitled Folder 2/keep.txt"), "x");
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!pane->property("asking").toBool());
        QVERIFY(QFileInfo(dir.filePath("Untitled Folder 2/keep.txt")).exists());

        closeAndFlush(window);

        // 6. Concurrent pending new folders (two windows) preserve redo even
        // when canceled in non-LIFO order, and a full 50-entry undo stack does
        // not lose its oldest undo when a new folder is canceled.
        FileOps::forgetHistory();
        QTemporaryDir multi;
        QVERIFY(multi.isValid());
        FileOps opsA, opsB;
        write(multi.filePath("doc.txt"), "v");
        QCOMPARE(opsA.rename(multi.filePath("doc.txt"), "doc2.txt"), QString());
        opsA.undo();
        QTRY_VERIFY(QFileInfo::exists(multi.filePath("doc.txt")) && opsA.busy().isEmpty());

        opsA.newFolder(multi.path());
        opsB.newFolder(multi.path());
        QVERIFY(QFileInfo(multi.filePath("Untitled Folder")).isDir());
        QVERIFY(QFileInfo(multi.filePath("Untitled Folder 2")).isDir());
        QCOMPARE(opsA.discardNewFolder(multi.filePath("Untitled Folder")), QString());
        QCOMPARE(opsB.discardNewFolder(multi.filePath("Untitled Folder 2")), QString());
        QVERIFY(!QFileInfo::exists(multi.filePath("Untitled Folder")));
        QVERIFY(!QFileInfo::exists(multi.filePath("Untitled Folder 2")));
        opsA.redo();
        QTRY_VERIFY(QFileInfo::exists(multi.filePath("doc2.txt")) && opsA.busy().isEmpty());

        FileOps::forgetHistory();
        QString cur = multi.filePath("counter-0.txt");
        write(cur, "x");
        for (int i = 1; i <= 50; ++i) {
            const QString nextName = QString("counter-%1.txt").arg(i);
            QCOMPARE(opsA.rename(cur, nextName), QString());
            cur = multi.filePath(nextName);
        }
        opsA.newFolder(multi.path());
        QCOMPARE(opsA.discardNewFolder(multi.filePath("Untitled Folder")), QString());
        // All 50 renames must still be undoable back to counter-0.txt.
        for (int i = 50; i >= 1; --i) {
            QCOMPARE(opsA.undoName(), QString("Undo Rename"));
            opsA.undo();
            QTRY_VERIFY(QFileInfo::exists(multi.filePath(QString("counter-%1.txt").arg(i - 1))) && opsA.busy().isEmpty());
        }
        QCOMPARE(opsA.undoName(), QString());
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
    }

    void danglingSymlinksHandledInFileOpsAndNavigation()
    {
        QTemporaryDir dir;
        const QString danglingFolder = dir.filePath("Untitled Folder");
        const QString loopA = dir.filePath("loop-a");
        const QString loopB = dir.filePath("loop-b");
        const QString note = dir.filePath("note.txt");
        const QString sub = dir.filePath("sub");
        QVERIFY(QFile::link("/nonexistent/folder-target", danglingFolder));
        QVERIFY(QFile::link("loop-b", loopA));
        QVERIFY(QFile::link("loop-a", loopB));
        write(note, "hello");
        QVERIFY(QDir(dir.path()).mkdir("sub"));

        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        QSignalSpy done(&ops, &FileOps::done);

        // newFolder treats a dangling symlink at "Untitled Folder" as taken and makes "Untitled Folder 2".
        ops.newFolder(dir.path());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(done.count(), 1);
        QCOMPARE(done.last().at(1).toString(), QString("Untitled Folder 2"));
        QVERIFY(QFileInfo(dir.filePath("Untitled Folder 2")).isDir());
        QVERIFY(QFileInfo(danglingFolder).isSymLink());
        QCOMPARE(QFileInfo(danglingFolder).readSymLink(), QString("/nonexistent/folder-target"));

        // rename reports an existing dangling symlink or loop as already existing without overwriting it.
        QCOMPARE(ops.rename(note, "Untitled Folder"), QString("Untitled Folder already exists here."));
        QVERIFY(QFileInfo::exists(note));
        QVERIFY(QFileInfo(danglingFolder).isSymLink());
        QCOMPARE(QFileInfo(danglingFolder).readSymLink(), QString("/nonexistent/folder-target"));

        QCOMPARE(ops.rename(sub, "Untitled Folder"), QString("Untitled Folder already exists here."));
        QVERIFY(QFileInfo(sub).isDir());
        QVERIFY(QFileInfo(danglingFolder).isSymLink());

        QCOMPARE(ops.rename(note, "loop-a"), QString("loop-a already exists here."));
        QVERIFY(QFileInfo::exists(note));
        QVERIFY(QFileInfo(loopA).isSymLink());
        QCOMPARE(QFileInfo(loopA).readSymLink(), QString("loop-b"));

        // compress skips an existing dangling symlink at the default archive name without clobbering it.
        const QString danglingZip = dir.filePath("note.txt.zip");
        QVERIFY(QFile::link("/nonexistent/archive.zip", danglingZip));
        done.clear();
        failed.clear();
        ops.compress({note});
        QTRY_VERIFY2(done.count() == 1 || failed.count() > 0, "compress timed out");
        QCOMPARE(failed.count(), 0);
        QCOMPARE(done.last().at(1).toString(), QString("note.txt (copy).zip"));
        QVERIFY(QFileInfo::exists(dir.filePath("note.txt (copy).zip")));
        QVERIFY(QFileInfo(danglingZip).isSymLink());
        QCOMPARE(QFileInfo(danglingZip).readSymLink(), QString("/nonexistent/archive.zip"));

        // Backend::goTyped recognizes dangling symlinks and symlink loops as entries to select.
        Backend backend(sub);
        QTRY_VERIFY(!backend.folder()->loading());
        QVERIFY(backend.goTyped(danglingFolder));
        QCOMPARE(backend.path(), dir.path());
        QCOMPARE(backend.takeSelection(), QString("Untitled Folder"));
        QVERIFY(backend.message().isEmpty());

        QTRY_VERIFY(!backend.folder()->loading());
        QSignalSpy selectRequested(&backend, &Backend::selectRequested);
        QVERIFY(backend.goTyped(loopA));
        QCOMPARE(selectRequested.count(), 1);
        QCOMPARE(selectRequested.last().at(0).toString(), QString("loop-a"));
        QVERIFY(backend.message().isEmpty());

        // Windows::startPath opens the symlink's folder with the dangling symlink or loop selected.
        QString select;
        QCOMPARE(Windows::startPath(danglingFolder, &select), dir.path());
        QCOMPARE(select, QString("Untitled Folder"));

        select.clear();
        QCOMPARE(Windows::startPath(QUrl::fromLocalFile(loopA).toString(), &select), dir.path());
        QCOMPARE(select, QString("loop-a"));
    }

    void fileMenuAndPreviewWindowHandleInvalidLinks()
    {
        QTemporaryDir dir;
        const QString realTxt = dir.filePath("real.txt");
        const QString brokenTxt = dir.filePath("broken.txt");
        const QString loopA = dir.filePath("loop-a");
        const QString loopB = dir.filePath("loop-b");
        write(realTxt, "hello");
        QVERIFY(QFile::link("/nonexistent/missing.txt", brokenTxt));
        QVERIFY(QFile::link("loop-b", loopA));
        QVERIFY(QFile::link("loop-a", loopB));

        const QMimeDatabase mimes;
        const FolderModel::Entry realEntry = FolderModel::entryFor(QFileInfo(realTxt), mimes);
        const FolderModel::Entry brokenEntry = FolderModel::entryFor(QFileInfo(brokenTxt), mimes);
        const FolderModel::Entry loopEntry = FolderModel::entryFor(QFileInfo(loopA), mimes);

        // FileMenu hides Open for invalid links while keeping Preview available
        // (matching Space in FolderPane) so users can inspect broken link targets in List/Grid views.
        {
            Backend backend(dir.path());
            Theme theme(dir.filePath("theme"));
            FileOps fileOps;
            Places places(dir.path());
            Plugins plugins("en", {}, dir.filePath("folio.conf"));
            QQmlEngine engine;
            engine.rootContext()->setContextProperty("backend", &backend);
            engine.rootContext()->setContextProperty("theme", &theme);
            engine.rootContext()->setContextProperty("fileOps", &fileOps);
            engine.rootContext()->setContextProperty("places", &places);
            engine.rootContext()->setContextProperty("plugins", &plugins);
            engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
            engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
            QQmlComponent component(&engine);
            component.setData("import QtQuick\n"
                              "Window {\n"
                              "    width: 800; height: 600; visible: true\n"
                              "    FileMenu { id: menu }\n"
                              "    function entries(target, folder) {\n"
                              "        menu.show(target, folder)\n"
                              "        const shown = []\n"
                              "        for (let i = 0; i < menu.count; ++i) {\n"
                              "            const entry = menu.itemAt(i)\n"
                              "            if (entry && entry.visible) shown.push(entry.text || (entry.subMenu ? entry.subMenu.title : '-'))\n"
                              "        }\n"
                              "        menu.close()\n"
                              "        return shown\n"
                              "    }\n"
                              "}\n",
                              QUrl::fromLocalFile(sourceFolder() + "/FileMenuInvalidLinkTest.qml"));
            std::unique_ptr<QObject> window(component.create());
            QVERIFY2(window, qPrintable(component.errorString()));

            const auto entries = [&](const FolderModel::Entry &entry) {
                QVariant shown;
                QMetaObject::invokeMethod(window.get(), "entries", Q_RETURN_ARG(QVariant, shown),
                                          Q_ARG(QVariant, FolderModel::toMap(entry)), Q_ARG(QVariant, dir.path()));
                return shown.toStringList();
            };

            const QStringList realMenu = entries(realEntry);
            QVERIFY2(realMenu.contains("Preview"), qPrintable(realMenu.join(", ")));

            for (const FolderModel::Entry &invalid : {brokenEntry, loopEntry}) {
                const QStringList shown = entries(invalid);
                QVERIFY2(shown.contains("Preview"), qPrintable(shown.join(", ")));
                QVERIFY2(!shown.contains("Open"), qPrintable(shown.join(", ")));
                QVERIFY2(!shown.isEmpty() && shown.first() != "-", qPrintable(shown.join(", ")));
            }
        }

        // Previewer & PreviewWindow show invalid links cleanly without "Press ⏎ to open it." or opening on Return.
        const QString homeBrokenTxt = dir.filePath("home-broken.txt");
        QVERIFY(QFile::link(QDir::homePath() + "/nonexistent-folio-target.txt", homeBrokenTxt));

        int openCalls = 0;
        Previewer previewer([&](const QString &) -> QString {
            ++openCalls;
            return {};
        });
        QSignalSpy opened(&previewer, &Previewer::opened);
        previewer.start(brokenTxt, false, "name");
        QCOMPARE(previewer.item().value("kind").toString(), QString("broken"));
        QVERIFY(previewer.item().value("invalidLink").toBool());
        QCOMPARE(previewer.item().value("linkTarget").toString(), QString("/nonexistent/missing.txt"));
        previewer.open();
        QCOMPARE(openCalls, 0);
        QCOMPARE(opened.count(), 0);

        Theme theme(dir.filePath("theme"));
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        engine.rootContext()->setContextProperty("previewer", &previewer);
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent component(&engine, QUrl("qrc:/FolioUI/PreviewWindow.qml"));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        auto collectVisibleText = [](QObject *root) {
            QStringList texts;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (!item || !item->isVisible())
                    return;
                const QVariant text = item->property("text");
                if (text.isValid() && !text.toString().isEmpty())
                    texts << text.toString();
                for (QQuickItem *child : item->childItems())
                    walk(child);
            };
            if (auto *win = qobject_cast<QQuickWindow *>(root))
                walk(win->contentItem());
            return texts.join('\n');
        };

        auto *openButton = window->findChild<QObject *>("openButton");
        auto *openShortcut = window->findChild<QObject *>("openShortcut");
        QVERIFY(openButton);
        QVERIFY(openShortcut);

        // Broken symlink: shows "Broken link" and target, no dead open prompt, Open button & Return shortcut disabled.
        QTRY_VERIFY(window->property("invalidLink").toBool());
        QVERIFY(!openButton->property("enabled").toBool());
        QVERIFY(!openShortcut->property("enabled").toBool());
        QTRY_VERIFY2(collectVisibleText(window.get()).contains("/nonexistent/missing.txt"),
                     qPrintable(collectVisibleText(window.get())));
        const QString brokenText = collectVisibleText(window.get());
        QVERIFY2(brokenText.contains("Broken link"), qPrintable(brokenText));
        QVERIFY2(brokenText.contains("Target"), qPrintable(brokenText));
        QVERIFY2(!brokenText.contains("Press ⏎ to open it."), qPrintable(brokenText));

        // Symlink loop: shows "Link loop" and target, Open disabled, open() still refuses to launch.
        previewer.show(loopA);
        QTRY_COMPARE(previewer.item().value("kind").toString(), QString("loop"));
        QVERIFY(window->property("invalidLink").toBool());
        QVERIFY(!openButton->property("enabled").toBool());
        QVERIFY(!openShortcut->property("enabled").toBool());
        QTRY_VERIFY2(collectVisibleText(window.get()).contains("loop-b"),
                     qPrintable(collectVisibleText(window.get())));
        const QString loopText = collectVisibleText(window.get());
        QVERIFY2(loopText.contains("Link loop"), qPrintable(loopText));
        QVERIFY2(loopText.contains("Target"), qPrintable(loopText));
        QVERIFY2(!loopText.contains("Press ⏎ to open it."), qPrintable(loopText));
        previewer.open();
        QCOMPARE(openCalls, 0);

        // Broken symlink targeting inside $HOME formats with "~" like PreviewPane.
        previewer.show(homeBrokenTxt);
        QTRY_VERIFY2(collectVisibleText(window.get()).contains("~/nonexistent-folio-target.txt"),
                     qPrintable(collectVisibleText(window.get())));

        // Normal file: Open button & Return shortcut re-enabled, and Previewer::open() launches it.
        previewer.show(realTxt);
        QTRY_VERIFY(!window->property("invalidLink").toBool());
        QVERIFY(!previewer.item().value("invalidLink").toBool());
        QVERIFY(openButton->property("enabled").toBool());
        QVERIFY(openShortcut->property("enabled").toBool());
        window.reset();
        previewer.open();
        QCOMPARE(openCalls, 1);
        QCOMPARE(opened.count(), 1);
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

    void lazyMountPromptInitializesAndFocuses()
    {
        QTemporaryDir dir, config;
        const QByteArray wasConfig = qgetenv("XDG_CONFIG_HOME");
        const QString wasOrg = QCoreApplication::organizationName();
        const QString wasDomain = QCoreApplication::organizationDomain();
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(config.path()));
        setUserSettingsDir(config.path());
        QCoreApplication::setOrganizationName(QStringLiteral("folio-test"));
        QCoreApplication::setOrganizationDomain(QStringLiteral("folio-test.local"));
        const QString prevSettingsDir = slotConfig->path();
        const auto restore = qScopeGuard([wasConfig, wasOrg, wasDomain, prevSettingsDir] {
            QCoreApplication::setOrganizationName(wasOrg);
            QCoreApplication::setOrganizationDomain(wasDomain);
            setUserSettingsDir(prevSettingsDir);
            if (wasConfig.isNull())
                qunsetenv("XDG_CONFIG_HOME");
            else
                qputenv("XDG_CONFIG_HOME", wasConfig);
        });
        {
            QSettings s;
            s.setValue("connect/rememberPassword", true);
            s.sync();
        }

        Backend backend(dir.path());
        Theme theme(config.filePath("theme"));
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

    void lazyClashDialogFocusesAndHandlesKeyboard()
    {
        QTemporaryDir from, to;
        write(from.filePath("a.txt"), "new-a");
        write(from.filePath("b.txt"), "new-b");
        write(to.filePath("a.txt"), "old-a");
        write(to.filePath("b.txt"), "old-b");

        FileOps fileOps;
        Theme theme(slotConfig->filePath("theme"));
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("theme", &theme);

        auto host = createLazyDialogHost(engine, QStringLiteral("qrc:/FolioUI/ClashDialog.qml"),
                                         QStringLiteral("!!fileOps.clash.name"), true);
        QVERIFY(host.window && host.fallback->hasActiveFocus());

        auto triggerClash = [&] {
            fileOps.copy({from.filePath("a.txt"), from.filePath("b.txt")});
            fileOps.paste(to.path());
            QTRY_VERIFY(host.loader->property("item").value<QQuickItem *>() != nullptr);
            QCoreApplication::processEvents();
        };

        auto focusedText = [&] {
            return host.window->activeFocusItem() ? host.window->activeFocusItem()->property("text").toString() : QString();
        };

        // First open: Keep Both is focused immediately and Escape cancels without clicking.
        triggerClash();
        auto *dialog = host.loader->property("item").value<QQuickItem *>();
        QVERIFY(dialog);
        QVERIFY(dialog->hasActiveFocus());
        QCOMPARE(focusedText(), QStringLiteral("Keep Both"));
        QTest::keyClick(host.window, Qt::Key_Escape);
        QTRY_VERIFY(fileOps.clash().isEmpty());
        QTRY_VERIFY(host.fallback->hasActiveFocus());

        // Subsequent open: Tab / Shift+Tab stay inside the dialog and Return answers each clash.
        triggerClash();
        dialog = host.loader->property("item").value<QQuickItem *>();
        QVERIFY(dialog);
        QVERIFY(dialog->hasActiveFocus());
        QCOMPARE(focusedText(), QStringLiteral("Keep Both"));

        QTest::keyClick(host.window, Qt::Key_Tab);
        QCoreApplication::processEvents();
        QVERIFY(dialog->hasActiveFocus());
        QVERIFY(focusedText() != QStringLiteral("Keep Both"));

        QTest::keyClick(host.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QCoreApplication::processEvents();
        QCOMPARE(focusedText(), QStringLiteral("Keep Both"));

        QTest::keyClick(host.window, Qt::Key_Return);
        QTRY_COMPARE(fileOps.clash().value("name").toString(), QStringLiteral("b.txt"));
        QCoreApplication::processEvents();
        QCOMPARE(focusedText(), QStringLiteral("Keep Both"));

        QSignalSpy done(&fileOps, &FileOps::done);
        QTest::keyClick(host.window, Qt::Key_Return);
        QTRY_VERIFY(fileOps.clash().isEmpty());
        QTRY_VERIFY(done.count() >= 1);
        QTRY_VERIFY(host.fallback->hasActiveFocus());
        QVERIFY(QFileInfo::exists(to.filePath("a (copy).txt")));
        QVERIFY(QFileInfo::exists(to.filePath("b (copy).txt")));
        host.window->close();
    }

    void previewWindowHelpOverlayGatesShortcuts()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        write(dir.filePath("a.txt"), "alpha\n");
        write(dir.filePath("b.txt"), "bravo\n");
        write(dir.filePath("c.txt"), "charlie\n");

        QStringList opened;
        Previewer previewer([&](const QString &path) { opened << path; return QString(); });
        previewer.start(dir.filePath("b.txt"), false, "name");
        QTRY_COMPARE(previewer.viewer(), QString("text"));
        QTRY_COMPARE(previewer.count(), 3);
        QTRY_COMPARE(previewer.index(), 1);

        Theme theme(dir.filePath("theme"));
        Translator translator(dir.filePath("language"), dir.path());
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        QQmlApplicationEngine engine;
        QSignalSpy quitSpy(&engine, &QQmlEngine::quit);
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("previewer", &previewer);
        engine.load(QUrl("qrc:/FolioUI/PreviewWindow.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());

        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        // Short window so HelpOverlay's Flickable overflows and can scroll.
        window->setMinimumHeight(220);
        window->resize(520, 240);
        window->show();
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QVERIFY(QTest::qWaitForWindowActive(window));

        // Open HelpOverlay via `?`.
        QTest::keyClick(window, Qt::Key_Question);
        QTRY_VERIFY(window->property("helpVisible").toBool());

        // Find the Flickable parented under HelpOverlay itself (not textView's).
        QQuickItem *helpFlick = nullptr;
        QTRY_VERIFY(([&] {
            for (QQuickItem *item : window->findChildren<QQuickItem *>()) {
                if (!QString::fromLatin1(item->metaObject()->className()).startsWith("HelpOverlay"))
                    continue;
                for (QQuickItem *child : item->findChildren<QQuickItem *>()) {
                    if (child->inherits("QQuickFlickable")
                        && child->property("contentHeight").toReal() > child->height() + 10) {
                        helpFlick = child;
                        return true;
                    }
                }
            }
            return false;
        }()));
        QCOMPARE(helpFlick->property("contentY").toReal(), 0.0);

        // Arrows, PageDown, Return, and thumb buttons must NOT step items or
        // open the file behind HelpOverlay; Down / PageDown scroll HelpOverlay.
        QTest::keyClick(window, Qt::Key_Right);
        QCoreApplication::processEvents();
        QCOMPARE(previewer.index(), 1);

        QTest::keyClick(window, Qt::Key_Left);
        QCoreApplication::processEvents();
        QCOMPARE(previewer.index(), 1);

        QTest::keyClick(window, Qt::Key_Return);
        QTest::keyClick(window, Qt::Key_Enter);
        QCoreApplication::processEvents();
        QCOMPARE(previewer.index(), 1);
        QVERIFY(opened.isEmpty());

        QTest::mouseClick(window, Qt::BackButton, Qt::NoModifier, QPoint(window->width() / 2, window->height() / 2));
        QCoreApplication::processEvents();
        QCOMPARE(previewer.index(), 1);

        QTest::keyClick(window, Qt::Key_Down);
        QCoreApplication::processEvents();
        const qreal afterDown = helpFlick->property("contentY").toReal();
        QVERIFY2(afterDown > 0.0, "Down should scroll HelpOverlay instead of being preempted by PreviewWindow");
        QCOMPARE(previewer.index(), 1);

        const qreal maxScrollY = helpFlick->property("contentHeight").toReal() - helpFlick->height();
        QVERIFY2(afterDown < maxScrollY, "HelpOverlay must have remaining scroll room before testing PageDown");
        QTest::keyClick(window, Qt::Key_PageDown);
        QTRY_VERIFY2(helpFlick->property("contentY").toReal() > afterDown, "PageDown should scroll HelpOverlay further");
        QCOMPARE(previewer.index(), 1);

        // Escape dismisses HelpOverlay without quitting the preview window.
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("helpVisible").toBool());
        QCOMPARE(quitSpy.count(), 0);

        // Once HelpOverlay is closed, navigation shortcuts work normally again.
        QTest::keyClick(window, Qt::Key_Right);
        QTRY_COMPARE(previewer.index(), 2);

        window->close();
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
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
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

            // Create a new folder in rightPane -> opens RenameDialog with created=true.
            rightFileOps->newFolder(home.filePath("sub"));
            QTRY_VERIFY(rightPane->property("asking").toBool());
            QVERIFY(QFileInfo(home.filePath("sub/Untitled Folder")).isDir());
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

    void describeSniffsExtensionlessMediaAndRepairedSymlinks()
    {
        QTemporaryDir dir;
        const QString unnamed = "application/octet-stream";

        // Extensionless PNG and extensionless plain text.
        const QString photo = dir.filePath("photo");
        QImage img(64, 48, QImage::Format_RGB32);
        img.fill(Qt::green);
        QVERIFY(img.save(photo, "PNG"));

        const QString notes = dir.filePath("notes");
        write(notes, "hello\nworld");

        // Non-empty .zig file should keep kind == "code" when sniffed as text/plain.
        const QString zig = dir.filePath("main.zig");
        write(zig, "pub fn main() void {}\n");

        // Broken symlinks whose targets later appear: CSV (requires resolvedMime for readsAsText) and PNG.
        const QString csvTarget = dir.filePath("later.csv");
        const QString csvLink = dir.filePath("repaired.csv");
        QVERIFY(QFile::link(csvTarget, csvLink));
        const FolderModel::Entry staleCsv = FolderModel::entryFor(QFileInfo(csvLink), QMimeDatabase());
        QCOMPARE(staleCsv.kind, QString("broken"));
        QCOMPARE(staleCsv.mime, QString("inode/symlink"));

        const QString pngTarget = dir.filePath("later.png");
        const QString pngLink = dir.filePath("repaired.png");
        QVERIFY(QFile::link(pngTarget, pngLink));
        const FolderModel::Entry stalePng = FolderModel::entryFor(QFileInfo(pngLink), QMimeDatabase());
        QCOMPARE(stalePng.kind, QString("broken"));
        QCOMPARE(stalePng.mime, QString("inode/symlink"));

        Backend backend(dir.path());

        // 1. Extensionless PNG gets kind == "image", mime == "image/png", and dimensions.
        backend.describe({{"path", photo}, {"kind", "other"}, {"mime", unnamed}});
        QTRY_COMPARE(backend.details().value("kind").toString(), QString("image"));
        QCOMPARE(backend.details().value("mime").toString(), QString("image/png"));
        QCOMPARE(backend.details().value("width").toInt(), 64);
        QCOMPARE(backend.details().value("height").toInt(), 48);

        // 2. Extensionless plain text gets kind == "text", mime == "text/plain", and text preview.
        backend.describe({{"path", notes}, {"kind", "other"}, {"mime", unnamed}});
        QTRY_COMPARE(backend.details().value("kind").toString(), QString("text"));
        QCOMPARE(backend.details().value("mime").toString(), QString("text/plain"));
        QCOMPARE(backend.details().value("text").toString(), QString("hello\nworld"));

        // 3. Non-empty .zig file preserves extension-derived kind == "code" and reads text.
        const FolderModel::Entry zigEntry = FolderModel::entryFor(QFileInfo(zig), QMimeDatabase());
        QCOMPARE(zigEntry.kind, QString("code"));
        backend.describe(FolderModel::toMap(zigEntry));
        QTRY_COMPARE(backend.details().value("text").toString(), QString("pub fn main() void {}\n"));
        QCOMPARE(backend.details().value("kind").toString(), QString("code"));
        QCOMPARE(backend.details().value("mime").toString(), QString("text/plain"));

        // 4. Repaired CSV symlink updates BOTH mime and kind, enabling readsAsText.
        write(csvTarget, "a,b\n1,2\n");
        backend.describe(FolderModel::toMap(staleCsv));
        QTRY_COMPARE(backend.details().value("mime").toString(), QString("text/csv"));
        QCOMPARE(backend.details().value("kind").toString(), QString("spreadsheet"));
        QCOMPARE(backend.details().value("text").toString(), QString("a,b\n1,2\n"));

        // 5. Repaired PNG symlink updates mime, kind, and dimensions.
        QImage repairedImg(80, 50, QImage::Format_RGB32);
        repairedImg.fill(Qt::blue);
        QVERIFY(repairedImg.save(pngTarget, "PNG"));
        backend.describe(FolderModel::toMap(stalePng));
        QTRY_COMPARE(backend.details().value("mime").toString(), QString("image/png"));
        QCOMPARE(backend.details().value("kind").toString(), QString("image"));
        QCOMPARE(backend.details().value("width").toInt(), 80);
        QCOMPARE(backend.details().value("height").toInt(), 50);

        // 6. PreviewPane renders resolved glyph, sharp thumbnail, and dimensions for
        //    both extensionless PNG and repaired PNG symlink.
        Theme theme(dir.filePath("theme"));
        Thumbnails thumbnails(dir.filePath("cache"));
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}, {"dateLocale", ""}});
        engine.rootContext()->setContextProperty("places", QVariantMap{{"devices", QVariantList()}, {"home", dir.path()}});
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        QQmlComponent hostComp(&engine);
        hostComp.setData(R"(
            import QtQuick
            Window {
                id: win
                width: 480; height: 680; visible: true
                property var currentItem: ({})
                QtObject {
                    id: mockPane
                    property var current: win.currentItem
                    property bool inTrash: false
                    property int currentIndex: 0
                    property var paneBackend: backend
                    property var paneFileOps: QtObject {
                        signal modesChanged(var paths)
                        function appsFor() { return [] }
                        function defaultAppName() { return "" }
                    }
                }
                Loader {
                    id: loader
                    objectName: "loader"
                    anchors.fill: parent
                    source: "qrc:/FolioUI/PreviewPane.qml"
                    onLoaded: item.folderPane = mockPane
                }
            }
        )", QUrl("file:///PreviewPaneSniffTest.qml"));
        QVERIFY2(hostComp.isReady(), qPrintable(hostComp.errorString()));
        std::unique_ptr<QObject> root(hostComp.create());
        QVERIFY(root);
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *loader = window->findChild<QQuickItem *>("loader");
        QVERIFY(loader);
        auto *pane = loader->property("item").value<QQuickItem *>();
        QVERIFY(pane);
        auto *heroGlyph = pane->findChild<QQuickItem *>("heroGlyph");
        QVERIFY(heroGlyph);

        const auto visibleSharpSource = [&] {
            for (QQuickItem *child : pane->findChildren<QQuickItem *>()) {
                if (child->inherits("QQuickImage") && child->isVisible()
                    && child->property("source").toUrl().toString().contains("/sharp/"))
                    return child->property("source").toUrl().toString();
            }
            return QString();
        };

        // Extensionless PNG in PreviewPane.
        const QFileInfo photoInfo(photo);
        root->setProperty("currentItem", QVariantMap{
            {"path", photo}, {"name", "photo"}, {"isDir", false}, {"kind", "other"},
            {"mime", unnamed}, {"size", photoInfo.size()}, {"modified", photoInfo.lastModified()}
        });
        QTRY_COMPARE(pane->property("kind").toString(), QString("image"));
        QCOMPARE(pane->property("type").toString(), QString("image/png"));
        QCOMPARE(heroGlyph->property("name").toString(), QString("pictures"));
        QTRY_VERIFY2(visibleSharpSource().contains("image%2Fpng"), qPrintable(visibleSharpSource()));

        // Extensionless plain text in PreviewPane switches to text preview.
        const QFileInfo notesInfo(notes);
        root->setProperty("currentItem", QVariantMap{
            {"path", notes}, {"name", "notes"}, {"isDir", false}, {"kind", "other"},
            {"mime", unnamed}, {"size", notesInfo.size()}, {"modified", notesInfo.lastModified()}
        });
        QTRY_COMPARE(pane->property("kind").toString(), QString("text"));
        QCOMPARE(pane->property("type").toString(), QString("text/plain"));
        QVERIFY(pane->property("listed").toBool());

        // Repaired PNG symlink (stale broken entry) in PreviewPane.
        root->setProperty("currentItem", FolderModel::toMap(stalePng));
        QTRY_COMPARE(pane->property("kind").toString(), QString("image"));
        QCOMPARE(pane->property("type").toString(), QString("image/png"));
        QVERIFY(!pane->property("invalidLink").toBool());
        QCOMPARE(heroGlyph->property("name").toString(), QString("pictures"));
        QTRY_VERIFY2(visibleSharpSource().contains("image%2Fpng"), qPrintable(visibleSharpSource()));
    }

    void previewerClassifiesEmptyExtensionCodeFilesConsistently()
    {
        QCOMPARE(Previewer::viewerFor("application/x-zerosize", false, "zig"), QString("text"));
        QCOMPARE(Previewer::viewerFor("application/x-zerosize", false, "conf"), QString("text"));
        QCOMPARE(Previewer::viewerFor("application/x-zerosize", false, "env"), QString("text"));
        QCOMPARE(Previewer::viewerFor("application/x-zerosize", false), QString("other"));

        QTemporaryDir dir;
        const QString emptyZig = dir.filePath("empty.zig");
        const QString emptyConf = dir.filePath("empty.conf");
        const QString emptyEnv = dir.filePath("app.env");
        write(emptyZig, "");
        write(emptyConf, "");
        write(emptyEnv, "");

        Previewer previewer;
        Backend backend(dir.path());
        for (const QString &path : {emptyZig, emptyConf, emptyEnv}) {
            previewer.start(path, false, "name");
            QTRY_VERIFY(!previewer.readingText());
            QCOMPARE(previewer.viewer(), QString("text"));
            const QString previewKind = previewer.item().value("kind").toString();
            QVERIFY2(previewKind == "code" || previewKind == "text", qPrintable(previewKind));

            const FolderModel::Entry entry = FolderModel::entryFor(QFileInfo(path), QMimeDatabase());
            backend.describe(FolderModel::toMap(entry));
            QTRY_VERIFY(!backend.describing());
            const QString descKind = backend.details().value("kind", entry.kind).toString();
            const QString descMime = backend.details().value("mime", entry.mime).toString();
            QVERIFY(Previewer::readsAsText(descKind, descMime));
        }
    }

    void archiveCacheHitPreservesListingAndInvalidatesOnChange()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("v1");
        write(dir.filePath("v1/alpha.txt"), "one");
        const QString archive = dir.filePath("bundle.tar");
        pack(archive, dir.filePath("v1"), {"alpha.txt"});
        QCOMPARE(::chmod(QFile::encodeName(archive).constData(), 0644), 0);

        const QString other = dir.filePath("other.txt");
        write(other, "hello");

        const auto makeArchiveItem = [&] {
            const QFileInfo info(archive);
            return QVariantMap{{"path", archive}, {"name", info.fileName()}, {"isDir", false},
                               {"kind", "archive"}, {"mime", "application/x-tar"},
                               {"size", info.size()}, {"modified", info.lastModified()}};
        };
        const QFileInfo otherInfo(other);
        const QVariantMap otherItem{{"path", other}, {"name", otherInfo.fileName()}, {"isDir", false},
                                    {"kind", "text"}, {"mime", "text/plain"},
                                    {"size", otherInfo.size()}, {"modified", otherInfo.lastModified()}};

        Backend backend(dir.path());
        const QVariantMap archiveV1 = makeArchiveItem();
        backend.describe(archiveV1);
        QTRY_COMPARE(backend.details().value("text").toString(), QString("alpha.txt"));
        QCOMPARE(backend.details().value("permissions").toString(), QString("rw-r--r--"));

        // Step away to another file.
        backend.describe(otherItem);
        QTRY_COMPARE(backend.details().value("text").toString(), QString("hello"));

        // Change permissions without altering mtime/size so the cache key still matches
        // and Worker 1's completion visibly updates permissions.
        QCOMPARE(::chmod(QFile::encodeName(archive).constData(), 0640), 0);

        QStringList observedTexts;
        auto conn = connect(&backend, &Backend::detailsChanged, &backend, [&] {
            observedTexts << backend.details().value("text").toString();
        });

        // Revisit archive: cached "text" appears synchronously and is never wiped
        // when Worker 1 finishes refreshing statx metadata.
        backend.describe(archiveV1);
        QCOMPARE(backend.details().value("text").toString(), QString("alpha.txt"));
        QTRY_COMPARE(backend.details().value("permissions").toString(), QString("rw-r-----"));
        QCOMPARE(backend.details().value("text").toString(), QString("alpha.txt"));
        disconnect(conn);
        QVERIFY(!observedTexts.isEmpty());
        for (const QString &t : observedTexts)
            QCOMPARE(t, QString("alpha.txt"));

        // Step away immediately and return: cache entry still retains "text".
        backend.describe(otherItem);
        QTRY_COMPARE(backend.details().value("text").toString(), QString("hello"));
        backend.describe(archiveV1);
        QCOMPARE(backend.details().value("text").toString(), QString("alpha.txt"));

        // Modify the archive on disk (new content, size, and mtime): cache misses
        // and bsdtar refreshes the listing.
        QDir(dir.path()).mkpath("v2");
        write(dir.filePath("v2/beta-longer-name.txt"), "two-updated-content");
        pack(archive, dir.filePath("v2"), {"beta-longer-name.txt"});
        QFile f(archive);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.setFileTime(archiveV1.value("modified").toDateTime().addSecs(5), QFileDevice::FileModificationTime));
        f.close();

        const QVariantMap archiveV2 = makeArchiveItem();
        QVERIFY(archiveV2.value("modified") != archiveV1.value("modified")
                || archiveV2.value("size") != archiveV1.value("size"));
        backend.describe(archiveV2);
        QTRY_COMPARE(backend.details().value("text").toString(), QString("beta-longer-name.txt"));

        // If an archive is cached with an empty listing (e.g. stepping away after
        // Worker 1 before bsdtar finishes), revisiting retries archiveNames().
        QDir(dir.path()).mkpath("v3");
        write(dir.filePath("v3/gamma.txt"), "three");
        const QString retryArchive = dir.filePath("retry.tar");
        pack(retryArchive, dir.filePath("v3"), {"gamma.txt"});
        QCOMPARE(::chmod(QFile::encodeName(retryArchive).constData(), 0644), 0);
        const QFileInfo retryInfo(retryArchive);
        const QVariantMap retryItem{{"path", retryArchive}, {"name", retryInfo.fileName()}, {"isDir", false},
                                    {"kind", "archive"}, {"mime", "application/x-tar"},
                                    {"size", retryInfo.size()}, {"modified", retryInfo.lastModified()}};
        bool steppedAway = false;
        QMetaObject::Connection abortBeforeListing;
        abortBeforeListing = connect(&backend, &Backend::detailsChanged, &backend, [&] {
            if (!steppedAway && backend.details().contains("permissions")
                && backend.details().value("text").toString().isEmpty()) {
                steppedAway = true;
                disconnect(abortBeforeListing);
                backend.describe(otherItem);
            }
        });
        backend.describe(retryItem);
        QTRY_VERIFY(steppedAway);
        QTRY_COMPARE(backend.details().value("text").toString(), QString("hello"));

        // Cache hit has permissions but empty text -> retries bsdtar and populates listing.
        backend.describe(retryItem);
        QCOMPARE(backend.details().value("permissions").toString(), QString("rw-r--r--"));
        QVERIFY(backend.details().value("text").toString().isEmpty());
        QTRY_COMPARE(backend.details().value("text").toString(), QString("gamma.txt"));

        // A failed archive listing (e.g. chmod 000 -> "Couldn't list this archive.")
        // is not marked as listed in cache, so restoring read permission (same mtime/size)
        // retries bsdtar and populates the real archive listing.
        if (::geteuid() != 0) {
            QDir(dir.path()).mkpath("v4");
            write(dir.filePath("v4/secret.txt"), "four");
            const QString lockedArchive = dir.filePath("locked.tar");
            pack(lockedArchive, dir.filePath("v4"), {"secret.txt"});
            QCOMPARE(::chmod(QFile::encodeName(lockedArchive).constData(), 0000), 0);
            const auto unlock = qScopeGuard([&] {
                ::chmod(QFile::encodeName(lockedArchive).constData(), 0644);
            });
            const QFileInfo lockedInfo(lockedArchive);
            const QVariantMap lockedItem{{"path", lockedArchive}, {"name", lockedInfo.fileName()}, {"isDir", false},
                                         {"kind", "archive"}, {"mime", "application/x-tar"},
                                         {"size", lockedInfo.size()}, {"modified", lockedInfo.lastModified()}};
            backend.describe(lockedItem);
            QTRY_COMPARE(backend.details().value("text").toString(), QString("Couldn't list this archive."));

            // Restore read permission without changing mtime/size, step away, and revisit.
            QCOMPARE(::chmod(QFile::encodeName(lockedArchive).constData(), 0644), 0);
            backend.describe(otherItem);
            QTRY_COMPARE(backend.details().value("text").toString(), QString("hello"));
            backend.describe(lockedItem);
            QTRY_COMPARE(backend.details().value("text").toString(), QString("secret.txt"));
        }
    }

    void canExtractAndCanBurnAvoidContentSniffing()
    {
        QTemporaryDir dir;
        FileOps ops;

        // Extensionless files whose magic headers content-sniff as archive or
        // burnable disk-image types must not be sniffed synchronously on the
        // UI thread by canExtract() or canBurn().
        const QMimeDatabase mimes;
        const QString hiddenZip = dir.filePath("hidden-zip");
        QByteArray zipHeader("PK\x03\x04", 4);
        zipHeader.append(QByteArray(64, '\0'));
        write(hiddenZip, zipHeader);
        QCOMPARE(mimes.mimeTypeForFile(hiddenZip, QMimeDatabase::MatchContent).name(), QString("application/zip"));
        QVERIFY(!ops.canExtract({hiddenZip}));

        const QString hiddenIso = dir.filePath("hidden-iso");
        QByteArray isoAppImageHeader(64, '\0');
        isoAppImageHeader.replace(0, 11, QByteArray("\x7f""ELF\x00\x00\x00\x00""AI\x01", 11));
        write(hiddenIso, isoAppImageHeader);
        QVERIFY(mimes.mimeTypeForFile(hiddenIso, QMimeDatabase::MatchContent).inherits("application/x-cd-image"));
        QVERIFY(!ops.canBurn(hiddenIso));

        const QString hiddenImg = dir.filePath("hidden-img");
        QByteArray squashfsHeader("hsqs", 4);
        squashfsHeader.append(QByteArray(64, '\0'));
        write(hiddenImg, squashfsHeader);
        QVERIFY(mimes.mimeTypeForFile(hiddenImg, QMimeDatabase::MatchContent).inherits("application/x-raw-disk-image"));
        QVERIFY(!ops.canBurn(hiddenImg));

        // Unreadable (chmod 000) regular files still evaluate by extension
        // without opening or reading file bytes.
        const QString lockedZip = dir.filePath("locked.zip");
        const QString lockedTarZst = dir.filePath("locked.tar.zst");
        const QString lockedTxtGz = dir.filePath("locked.txt.gz");
        const QString lockedIso = dir.filePath("locked.iso");
        const QString lockedImg = dir.filePath("locked.img");
        for (const QString &path : {lockedZip, lockedTarZst, lockedTxtGz, lockedIso, lockedImg})
            write(path, "x");
        if (::geteuid() != 0) {
            for (const QString &path : {lockedZip, lockedTarZst, lockedTxtGz, lockedIso, lockedImg})
                QCOMPARE(::chmod(QFile::encodeName(path).constData(), 0000), 0);
        }
        const auto restorePerms = qScopeGuard([&] {
            for (const QString &path : {lockedZip, lockedTarZst, lockedTxtGz, lockedIso, lockedImg})
                ::chmod(QFile::encodeName(path).constData(), 0600);
        });
        QVERIFY(ops.canExtract({lockedZip}));
        QVERIFY(ops.canExtract({lockedTarZst}));
        QVERIFY(ops.canExtract({lockedZip, lockedTarZst}));
        QVERIFY(!ops.canExtract({lockedTxtGz}));
        QVERIFY(!ops.canExtract({lockedIso}));
        QVERIFY(ops.canBurn(lockedIso));
        QVERIFY(ops.canBurn(lockedImg));

        // Non-regular files (directories, broken symlinks, FIFOs) never match,
        // even when named with archive or disc image extensions.
        const QString dirZip = dir.filePath("folder.zip");
        const QString dirIso = dir.filePath("folder.iso");
        QVERIFY(QDir().mkdir(dirZip));
        QVERIFY(QDir().mkdir(dirIso));
        QVERIFY(!ops.canExtract({dirZip}));
        QVERIFY(!ops.canBurn(dirIso));

        const QString brokenZip = dir.filePath("broken.zip");
        const QString brokenIso = dir.filePath("broken.iso");
        QVERIFY(QFile::link("/nonexistent/archive.zip", brokenZip));
        QVERIFY(QFile::link("/nonexistent/image.iso", brokenIso));
        QVERIFY(!ops.canExtract({brokenZip}));
        QVERIFY(!ops.canBurn(brokenIso));

        const QString fifoZip = dir.filePath("pipe.zip");
        const QString fifoIso = dir.filePath("pipe.iso");
        QCOMPARE(::mkfifo(QFile::encodeName(fifoZip).constData(), 0600), 0);
        QCOMPARE(::mkfifo(QFile::encodeName(fifoIso).constData(), 0600), 0);
        QVERIFY(!ops.canExtract({fifoZip}));
        QVERIFY(!ops.canBurn(fifoIso));
    }

    void fileMenuPassesResolvedMimeToAppsForAndDefaultAppName()
    {
        QTemporaryDir home;
        Theme theme(home.filePath("theme"));
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}});
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                id: win
                width: 800; height: 600; visible: true
                property var appsForCalls: []
                property var defaultAppCalls: []
                property var backend: QtObject {
                    property string path: "/tmp"
                    property var details: ({})
                    property var folder: QtObject {
                        property int selectedCount: 0
                        property bool showHidden: false
                        function isSelected() { return false }
                        function selectedPaths() { return [] }
                        function indexOfPath() { return -1 }
                    }
                    function open() {}
                    function togglePreview() {}
                    function perform() {}
                }
                property var fileOps: QtObject {
                    property string undoName: ""
                    property bool canPaste: false
                    function inTrash() { return false }
                    function shiftHeld() { return false }
                    function canExtract() { return false }
                    function canBurn() { return false }
                    function burnTargets() { return [] }
                    function canSetExecutable() { return false }
                    function executable() { return false }
                    function appsFor(path, mime) {
                        win.appsForCalls.push({ path: path, mime: mime === undefined ? "<undefined>" : mime })
                        if (mime === "text/x-shellscript")
                            return [{ name: "Code", id: "code", isDefault: true }, { name: "Plain", id: "plain", isDefault: false }]
                        if (mime === "text/plain")
                            return [{ name: "Plain", id: "plain", isDefault: true }, { name: "Notes", id: "notes", isDefault: false }]
                        return []
                    }
                    function defaultAppName(mime) {
                        win.defaultAppCalls.push(mime === undefined ? "<undefined>" : mime)
                        if (mime === "text/x-shellscript") return "Code"
                        if (mime === "text/plain") return "Plain"
                        return ""
                    }
                }
                property var plugins: QtObject {
                    function actionsFor() { return [] }
                }
                property var places: QtObject {
                    function isPinned() { return false }
                    function hiddenFromHome() { return false }
                }
                FileMenu { id: menu }
                function inspect(target, folder, details) {
                    win.appsForCalls = []
                    win.defaultAppCalls = []
                    win.backend.details = details
                    menu.show(target, folder)
                    let openText = ""
                    let hasOpenWith = false
                    for (let i = 0; i < menu.count; ++i) {
                        const entry = menu.itemAt(i)
                        if (!entry || !entry.visible) continue
                        if (entry.subMenu && entry.subMenu.title === "Open With")
                            hasOpenWith = true
                        else if (!openText && entry.text && entry.text.startsWith("Open"))
                            openText = entry.text
                    }
                    const result = {
                        appsForCalls: win.appsForCalls,
                        defaultAppCalls: win.defaultAppCalls,
                        openText: openText,
                        hasOpenWith: hasOpenWith,
                        targetMime: menu.targetMime
                    }
                    menu.close()
                    return result
                }
                function updateDetailsWhileClosed(details) {
                    const beforeApps = win.appsForCalls.length
                    const beforeDefault = win.defaultAppCalls.length
                    win.backend.details = details
                    return {
                        appsForCount: win.appsForCalls.length - beforeApps,
                        defaultAppCount: win.defaultAppCalls.length - beforeDefault
                    }
                }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/FileMenuMimeTest.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        const auto inspect = [&](const QVariantMap &target, const QString &folder, const QVariantMap &details) {
            QVariant out;
            QMetaObject::invokeMethod(window.get(), "inspect", Q_RETURN_ARG(QVariant, out),
                                      Q_ARG(QVariant, target), Q_ARG(QVariant, folder), Q_ARG(QVariant, details));
            return out.toMap();
        };

        // 1. Target with listing MIME (no matching backend.details): passes target.mime
        //    to both appsFor() and defaultAppName(), never omitting knownMime.
        {
            const QVariantMap res = inspect(
                {{"path", "/tmp/notes.txt"}, {"name", "notes.txt"}, {"isDir", false}, {"mime", "text/plain"}},
                "/tmp", {});
            const QVariantList appsCalls = res.value("appsForCalls").toList();
            const QVariantList defaultCalls = res.value("defaultAppCalls").toList();
            QVERIFY(!appsCalls.isEmpty());
            QVERIFY(!defaultCalls.isEmpty());
            QCOMPARE(appsCalls.last().toMap().value("path").toString(), QString("/tmp/notes.txt"));
            QCOMPARE(appsCalls.last().toMap().value("mime").toString(), QString("text/plain"));
            QCOMPARE(defaultCalls.last().toString(), QString("text/plain"));
            QCOMPARE(res.value("openText").toString(), QString("Open With Plain"));
            QVERIFY(res.value("hasOpenWith").toBool());
        }

        // 2. When backend.details has a sniffed MIME for the same target, both
        //    Open and Open With receive that resolved MIME and agree.
        {
            const QVariantMap res = inspect(
                {{"path", "/tmp/script"}, {"name", "script"}, {"isDir", false}, {"mime", "application/octet-stream"}},
                "/tmp", {{"path", "/tmp/script"}, {"mime", "text/x-shellscript"}});
            const QVariantList appsCalls = res.value("appsForCalls").toList();
            const QVariantList defaultCalls = res.value("defaultAppCalls").toList();
            QVERIFY(!appsCalls.isEmpty());
            QVERIFY(!defaultCalls.isEmpty());
            QCOMPARE(appsCalls.last().toMap().value("mime").toString(), QString("text/x-shellscript"));
            QCOMPARE(defaultCalls.last().toString(), QString("text/x-shellscript"));
            QCOMPARE(res.value("openText").toString(), QString("Open With Code"));
            QVERIFY(res.value("hasOpenWith").toBool());
        }

        // 3. Stale backend.details for a different path never overrides target.mime.
        {
            const QVariantMap res = inspect(
                {{"path", "/tmp/notes.txt"}, {"name", "notes.txt"}, {"isDir", false}, {"mime", "text/plain"}},
                "/tmp", {{"path", "/tmp/other.sh"}, {"mime", "text/x-shellscript"}});
            const QVariantList appsCalls = res.value("appsForCalls").toList();
            const QVariantList defaultCalls = res.value("defaultAppCalls").toList();
            QCOMPARE(appsCalls.last().toMap().value("mime").toString(), QString("text/plain"));
            QCOMPARE(defaultCalls.last().toString(), QString("text/plain"));
            QCOMPARE(res.value("openText").toString(), QString("Open With Plain"));
        }

        // 4. A folder target without an explicit mime still passes inode/directory.
        {
            const QVariantMap res = inspect(
                {{"path", "/tmp/docs"}, {"name", "docs"}, {"isDir", true}},
                "/tmp", {});
            const QVariantList appsCalls = res.value("appsForCalls").toList();
            QCOMPARE(appsCalls.size(), 1);
            QCOMPARE(appsCalls.first().toMap().value("mime").toString(), QString("inode/directory"));
            QCOMPARE(res.value("openText").toString(), QString("Open Folder"));
        }

        // 5. A file target with missing/empty mime defaults to application/octet-stream
        //    so appsFor() never falls back to synchronous content sniffing.
        {
            const QVariantMap res = inspect(
                {{"path", "/tmp/unknown"}, {"name", "unknown"}, {"isDir", false}},
                "/tmp", {});
            const QVariantList appsCalls = res.value("appsForCalls").toList();
            const QVariantList defaultCalls = res.value("defaultAppCalls").toList();
            QCOMPARE(appsCalls.size(), 1);
            QCOMPARE(appsCalls.first().toMap().value("mime").toString(), QString("application/octet-stream"));
            QCOMPARE(defaultCalls.last().toString(), QString("application/octet-stream"));
        }

        // 6. Updating backend.details while the menu is closed does not re-evaluate
        //    appsFor() or defaultAppName().
        {
            const QVariantMap laterDetails{{"path", "/tmp/unknown"}, {"mime", "text/plain"}};
            QVariant out;
            QMetaObject::invokeMethod(window.get(), "updateDetailsWhileClosed", Q_RETURN_ARG(QVariant, out),
                                      Q_ARG(QVariant, laterDetails));
            const QVariantMap res = out.toMap();
            QCOMPARE(res.value("appsForCount").toInt(), 0);
            QCOMPARE(res.value("defaultAppCount").toInt(), 0);
        }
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

        SplitFixture f(dir.path(), parentDir, QStringLiteral("columns"), QSize(2100, 640), 2, 900);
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

        // 3. Clicking a directory in an ancestor column moves focus out of the sidebar back to the pane.
        f.rightBackend->navigate(childDir);
        QTRY_COMPARE(f.rightBackend->folder()->count(), 1);
        QMetaObject::invokeMethod(f.sidebar, "focusSidebar");
        QTRY_VERIFY(f.sidebar->hasActiveFocus());
        QVERIFY(!f.rightPane->hasActiveFocus());

        QQuickItem *parentRow = nullptr;
        QTRY_VERIFY((parentRow = findRowInColumn(dir.path(), parentDir)) != nullptr);
        f.clickInPane(f.rightPane, parentRow);
        QTRY_COMPARE(f.rightBackend->path(), parentDir);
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
    }

    void togglingListExpandArrowFocusesList()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("sub"));
        write(dir.filePath("sub/inner.txt"), "i");

        SplitFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1200, 640), 1, 400);
        QVERIFY(f.ready);

        QQuickItem *rightList = nullptr;
        QTRY_VERIFY((rightList = findVisibleItem(f.rightPane, [&](QQuickItem *item) {
            return item->property("model").value<QObject *>() == f.rightBackend->folder();
        })) != nullptr);
        QTRY_VERIFY(rightList->width() >= 300);

        const auto findArrow = [&](const QString &itemPath) -> QQuickItem * {
            QQuickItem *row = findVisibleItem(rightList, [&](QQuickItem *item) {
                return item->property("path").toString() == itemPath && item->property("tree").toBool();
            });
            return row ? findVisibleItem(row, [](QQuickItem *item) {
                return item->property("name").toString() == "forward";
            }) : nullptr;
        };

        // 1. Expanding a folder in the inactive split pane focuses its list and switches activePane.
        QMetaObject::invokeMethod(f.leftPane, "focusView");
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.leftPane);
        QTRY_VERIFY(f.leftPane->hasActiveFocus());
        QVERIFY(!rightList->hasActiveFocus());

        QQuickItem *arrow = nullptr;
        QTRY_VERIFY((arrow = findArrow(dir.filePath("sub"))) != nullptr);
        QTRY_VERIFY(arrow->width() > 0 && arrow->height() > 0);
        f.clickInPane(f.rightPane, arrow);
        QTRY_COMPARE(f.rightBackend->folder()->count(), 2);
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.rightPane);
        QTRY_VERIFY(rightList->hasActiveFocus());
        QTRY_VERIFY(f.rightPane->property("fileKeys").toBool());

        // 2. Collapsing a folder while focus is in the sidebar returns focus to the list.
        QMetaObject::invokeMethod(f.sidebar, "focusSidebar");
        QTRY_VERIFY(f.sidebar->hasActiveFocus());
        QVERIFY(!rightList->hasActiveFocus());

        QTRY_VERIFY((arrow = findArrow(dir.filePath("sub"))) != nullptr);
        f.clickInPane(f.rightPane, arrow);
        QTRY_COMPARE(f.rightBackend->folder()->count(), 1);
        QTRY_VERIFY(!f.sidebar->hasActiveFocus());
        QTRY_VERIFY(rightList->hasActiveFocus());
        QTRY_VERIFY(f.rightPane->property("fileKeys").toBool());
    }

    void textScaleLayoutControlsAndFileRow()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray wasConfig = qgetenv("XDG_CONFIG_HOME");
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(dir.path()));
        const QFont appFont = QGuiApplication::font();
        const auto restore = qScopeGuard([&] {
            if (wasConfig.isEmpty())
                qunsetenv("XDG_CONFIG_HOME");
            else
                qputenv("XDG_CONFIG_HOME", wasConfig);
            QGuiApplication::setFont(appFont);
        });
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

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
    }

    void textScaleLayoutBannersAndCheckboxes()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray wasConfig = qgetenv("XDG_CONFIG_HOME");
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(dir.path()));
        const QFont appFont = QGuiApplication::font();
        const auto restore = qScopeGuard([&] {
            if (wasConfig.isEmpty())
                qunsetenv("XDG_CONFIG_HOME");
            else
                qputenv("XDG_CONFIG_HOME", wasConfig);
            QGuiApplication::setFont(appFont);
        });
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
                    property bool trashFlag: true
                    property int cutCount: 0
                    property var clash: ({ name: "report.pdf", folder: "Documents", merge: false, others: 5 })
                    signal renamed(string from, string to)
                    signal done(string folder, string name)
                    signal folderCreated(string folder, string name)
                    signal failed(string message)
                    signal notice(string notice)
                    signal activateRequested()
                    signal releasing(string root)
                    signal drivesChanged()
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

        // Switch to busy + Cancel banner at textScale == 1.0.
        backend.dismissMessage();
        mockFileOps->setProperty("busy", QStringLiteral("Copying 42 files…"));
        backend.showNotice(QStringLiteral("Copying 42 files…"));
        QCoreApplication::processEvents();
        QQuickItem *cancelBtn = findButton(pane, "Cancel");
        QVERIFY(cancelBtn);
        QCOMPARE(cancelBtn->height(), 28.0);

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
        QVERIFY(cancelPos.y() >= -0.5 && cancelPos.y() + cancelBtn->height() <= statusBanner->height() + 0.5);

        // Message banner & Dismiss IconButton (54px at 1.5x) fit inside statusBanner.
        backend.showMessage("Permission denied while opening folder");
        QCoreApplication::processEvents();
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

        // ConfirmDialog, RenameDialog, and FormatDialog in a narrow 216 px split
        // pane at 1.5x wrap their buttons inside dialogCard, and a reused
        // ConfirmDialog resets scroll position when reopened.
        QQmlComponent narrowDialogsComp(&engine);
        narrowDialogsComp.setData(R"qml(
            import QtQuick
            Window {
                id: win
                width: 216; height: 370; visible: true
                ConfirmDialog { id: confirmDlg; objectName: "confirmDlg"; anchors.fill: parent }
                RenameDialog { id: renameDlg; objectName: "renameDlg"; anchors.fill: parent }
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
                function discardNewFolder() { return "" }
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
        auto *formatDlg = narrowWin->findChild<QQuickItem *>("formatDlg");
        QVERIFY(confirmDlg && renameDlg && formatDlg);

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

        // RenameDialog in 216 px split pane.
        const QVariantMap renameTarget{{"path", "/tmp/report.txt"}, {"isDir", false}};
        QMetaObject::invokeMethod(renameDlg, "open", Q_ARG(QVariant, renameTarget));
        QCoreApplication::processEvents();
        verifyDialogButtonsFit(renameDlg, {QStringLiteral("Cancel"), QStringLiteral("Rename")});
        QMetaObject::invokeMethod(renameDlg, "close");

        // FormatDialog in 216 px split pane.
        const QVariantMap formatTarget{{"id", "usb0"}, {"label", "MYDRIVE"}, {"title", "USB Flash Drive (64 GB)"}};
        QMetaObject::invokeMethod(formatDlg, "open", Q_ARG(QVariant, formatTarget));
        QCoreApplication::processEvents();
        verifyDialogButtonsFit(formatDlg, {QStringLiteral("Cancel"), QStringLiteral("Format")});
        QMetaObject::invokeMethod(formatDlg, "close");

        // 3. PreviewWindow header bar at 1.5x holds its 2-line title/summary and IconButtons without clipping.
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        Previewer previewer;
        previewer.start(dir.filePath("folder/sample.txt"), false, "name");
        QQmlApplicationEngine previewEngine;
        QObject::connect(&previewEngine, &QQmlApplicationEngine::warnings, [&](const QList<QQmlError> &list) {
            for (const QQmlError &w : list)
                warnings << w.toString();
        });
        previewEngine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        previewEngine.rootContext()->setContextProperty("translator", &translator);
        previewEngine.rootContext()->setContextProperty("theme", &theme);
        previewEngine.rootContext()->setContextProperty("previewer", &previewer);
        previewEngine.load(QUrl("qrc:/FolioUI/PreviewWindow.qml"));
        QVERIFY(!previewEngine.rootObjects().isEmpty());
        auto *previewWin = qobject_cast<QQuickWindow *>(previewEngine.rootObjects().first());
        QVERIFY(previewWin);
        QVERIFY(QTest::qWaitForWindowExposed(previewWin));
        QCoreApplication::processEvents();
        QQuickItem *openBtn = previewWin->findChild<QQuickItem *>("openButton");
        QVERIFY(openBtn);
        QQuickItem *headerBar = openBtn->parentItem()->parentItem();
        QVERIFY(headerBar);
        QVERIFY2(headerBar->height() >= 90.0, qPrintable(QString("PreviewWindow header height=%1").arg(headerBar->height())));
        QVERIFY(headerBar->height() >= openBtn->height());
        QQuickItem *headerRow = openBtn->parentItem();
        QVERIFY(headerBar->height() >= headerRow->implicitHeight());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
    }

    void previewWindowLiveRetranslatesFormatBindings()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("sub"));
        write(dir.filePath("notes.txt"), QByteArray(1500, 'a'));
        write(dir.filePath("sub/one.txt"), "1");
        write(dir.filePath("sub/two.txt"), "2");
        const QString dangling = dir.filePath("dangling");
        QCOMPARE(::symlink("/nonexistent/missing", QFile::encodeName(dangling).constData()), 0);

        write(dir.filePath("language"), "en\n");
        write(dir.filePath("en.json"),
              R"({"%1 KB": "%1 KB", "%1 · %2": "%1 · %2",
                  "%Ln items": {"one": "%Ln item", "other": "%Ln items"},
                  "Folder · %Ln items": {"one": "Folder · %Ln item", "other": "Folder · %Ln items"},
                  "Broken link": "Broken link"})");
        write(dir.filePath("fr.json"),
              R"({"%1 KB": "%1\u00a0Ko", "%1 · %2": "%1 ・ %2",
                  "%Ln items": {"one": "%Ln élément", "many": "%Ln éléments", "other": "%Ln éléments"},
                  "Folder · %Ln items": {"one": "Dossier · %Ln élément", "many": "Dossier · %Ln éléments", "other": "Dossier · %Ln éléments"},
                  "Broken link": "Lien cassé"})");

        const QLocale wasLocale;
        const Qt::LayoutDirection wasDirection = QGuiApplication::layoutDirection();
        Translator translator(dir.filePath("language"), dir.path());
        QCoreApplication::installTranslator(&translator);
        const auto restore = qScopeGuard([&] {
            QCoreApplication::removeTranslator(&translator);
            QLocale::setDefault(wasLocale);
            QGuiApplication::setLayoutDirection(wasDirection);
        });

        Theme theme(dir.filePath("theme"));
        Thumbnails thumbnails(dir.filePath("cache"), {dir.filePath("none")});
        Previewer previewer;
        previewer.start(dir.filePath("notes.txt"), false, "name");

        QQmlApplicationEngine engine;
        QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("previewer", &previewer);
        QStringList problems;
        QObject::connect(&engine, &QQmlApplicationEngine::warnings, [&](const QList<QQmlError> &warnings) {
            for (const QQmlError &warning : warnings)
                problems << warning.toString();
        });
        engine.load(QUrl("qrc:/FolioUI/PreviewWindow.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));

        const auto allTexts = [&] {
            QStringList result;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (item->isVisible() && item->property("text").isValid()) {
                    const QString t = item->property("text").toString();
                    if (!t.isEmpty())
                        result << t;
                }
                for (QQuickItem *child : item->childItems())
                    walk(child);
            };
            walk(window->contentItem());
            return result;
        };
        const auto hasTextContaining = [&](const QString &needle) {
            for (const QString &t : allTexts())
                if (t.contains(needle))
                    return true;
            return false;
        };
        const auto switchLanguage = [&](const QByteArray &code) {
            const QString tmp = dir.filePath("language.tmp");
            write(tmp, code + "\n");
            QCOMPARE(::rename(QFile::encodeName(tmp).constData(),
                              QFile::encodeName(dir.filePath("language")).constData()), 0);
            QTRY_COMPARE_WITH_TIMEOUT(translator.language(), QString::fromLatin1(code), 2000);
        };

        // 1. File summary (Format.summary) retranslates live when language switches.
        QTRY_VERIFY(hasTextContaining("1.5 KB"));
        switchLanguage("fr");
        QTRY_VERIFY(hasTextContaining(QStringLiteral("・ 1,5\u00a0Ko")));

        // 2. Folder view count (Format.count) and header summary retranslate live.
        switchLanguage("en");
        previewer.show(dir.filePath("sub"));
        QTRY_VERIFY(hasTextContaining("Folder · 2 items"));
        QTRY_VERIFY(allTexts().contains("2 items"));
        switchLanguage("fr");
        QTRY_VERIFY(hasTextContaining(QStringLiteral("Dossier · 2 éléments")));
        QTRY_VERIFY(allTexts().contains(QStringLiteral("2 éléments")));

        // 3. Invalid link view (Format.summary in header and body) retranslates live.
        switchLanguage("en");
        previewer.show(dangling);
        QTRY_COMPARE(allTexts().count("Broken link"), 2);
        switchLanguage("fr");
        QTRY_COMPARE(allTexts().count(QStringLiteral("Lien cassé")), 2);

        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
        window->close();
    }

    void helpOverlayListsHomeEndAndAltD()
    {
        QTemporaryDir dir;
        Theme theme(dir.filePath("theme"));
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        QStringList problems;
        QObject::connect(&engine, &QQmlEngine::warnings, [&](const QList<QQmlError> &warnings) {
            for (const QQmlError &warning : warnings)
                problems << warning.toString();
        });
        QQmlComponent component(&engine, QUrl("qrc:/FolioUI/HelpOverlay.qml"));
        std::unique_ptr<QObject> overlay(component.create());
        QVERIFY2(overlay, qPrintable(component.errorString()));
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));

        const QVariantList groups = overlay->property("groups").toList();
        bool foundHomeEnd = false;
        bool foundAltD = false;
        for (const QVariant &entry : groups) {
            const QVariantMap group = entry.toMap();
            if (group.value("title").toString() != QStringLiteral("Moving around"))
                continue;
            for (const QVariant &rowVar : group.value("shortcuts").toList()) {
                const QVariantList row = rowVar.toList();
                const QString label = row.value(0).toString();
                const QVariantList ways = row.value(1).toList();
                if (label == QStringLiteral("First or last item")) {
                    const QVariantList expected{QVariantList{"Home"}, QVariantList{"End"}};
                    QCOMPARE(ways, expected);
                    foundHomeEnd = true;
                } else if (label == QStringLiteral("Type a path or a server's address")) {
                    const QVariantList expected{QVariantList{"Ctrl", "L"}, QVariantList{"Alt", "D"}};
                    QCOMPARE(ways, expected);
                    foundAltD = true;
                }
            }
        }
        QVERIFY(foundHomeEnd);
        QVERIFY(foundAltD);
    }

    void folioCheckBoxAndCheckedMenuItemsWorkConsistently()
    {
        QTemporaryDir home;
        auto fake = fakeDisks();
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        QStringList problems;
        QObject::connect(&engine, &QQmlEngine::warnings, [&](const QList<QQmlError> &warnings) {
            for (const QQmlError &warning : warnings)
                problems << warning.toString();
        });

        // 1. Shared FolioCheckBox toggles on click, Return, and Enter, showing its check glyph only when checked.
        QQmlComponent boxComp(&engine);
        boxComp.setData(R"qml(
            import QtQuick
            Window {
                width: 400; height: 120; visible: true
                FolioCheckBox {
                    id: box
                    objectName: "box"
                    anchors.centerIn: parent
                    text: "Remember this choice"
                }
            }
        )qml", QUrl("qrc:/FolioUI/FolioCheckBoxTest.qml"));
        std::unique_ptr<QObject> boxRoot(boxComp.create());
        QVERIFY2(boxRoot, qPrintable(boxComp.errorString()));
        auto *boxWindow = qobject_cast<QQuickWindow *>(boxRoot.get());
        QVERIFY(boxWindow);
        QVERIFY(QTest::qWaitForWindowExposed(boxWindow));
        boxWindow->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(boxWindow));
        auto *box = boxWindow->findChild<QQuickItem *>("box");
        QVERIFY(box);
        QVERIFY(box->property("checkable").toBool());
        QVERIFY(!box->property("checked").toBool());

        const auto findCheckGlyph = [&]() -> QQuickItem * {
            for (QQuickItem *child : box->findChildren<QQuickItem *>()) {
                if (child->property("name").toString() == QStringLiteral("check"))
                    return child;
            }
            return nullptr;
        };
        QQuickItem *glyph = findCheckGlyph();
        QVERIFY(glyph);
        QVERIFY(!glyph->isVisible());

        box->forceActiveFocus();
        QTest::keyClick(boxWindow, Qt::Key_Return);
        QTRY_VERIFY(box->property("checked").toBool());
        QVERIFY(glyph->isVisible());
        QTest::keyClick(boxWindow, Qt::Key_Enter);
        QTRY_VERIFY(!box->property("checked").toBool());
        QVERIFY(!glyph->isVisible());
        boxWindow->close();

        // 2. FormatDialog's filesystem menu uses FolioMenuItem.checked (never keys: "✓").
        QQmlComponent fmtComp(&engine);
        fmtComp.setData(R"qml(
            import QtQuick
            Window {
                width: 800; height: 600; visible: true
                FormatDialog { id: dialog; anchors.fill: parent }
                function openAndInspect() {
                    dialog.open({ id: "stick", label: "Photos", title: "SanDisk Ultra" })
                    const findMenu = item => {
                        for (const child of item.resources) {
                            if (child && typeof child.itemAt === "function" && child.count > 0)
                                return child
                        }
                        for (const child of item.children) {
                            const found = findMenu(child)
                            if (found) return found
                        }
                        return null
                    }
                    const menu = findMenu(dialog)
                    const snapshot = () => {
                        const out = []
                        for (let i = 0; i < menu.count; ++i) {
                            const entry = menu.itemAt(i)
                            out.push({ text: entry.text, checked: entry.checked, keys: entry.keys })
                        }
                        return out
                    }
                    const before = snapshot()
                    menu.itemAt(1).triggered()
                    const after = snapshot()
                    return { before: before, after: after, choice: dialog.choice }
                }
            }
        )qml", QUrl("qrc:/FolioUI/FormatDialogCheckedTest.qml"));
        std::unique_ptr<QObject> fmtRoot(fmtComp.create());
        QVERIFY2(fmtRoot, qPrintable(fmtComp.errorString()));
        QVariant resultVar;
        QMetaObject::invokeMethod(fmtRoot.get(), "openAndInspect", Q_RETURN_ARG(QVariant, resultVar));
        const QVariantMap result = resultVar.toMap();
        const QVariantList before = result.value("before").toList();
        const QVariantList after = result.value("after").toList();
        QVERIFY(before.size() >= 2);
        QVERIFY(before.at(0).toMap().value("checked").toBool());
        QVERIFY(!before.at(1).toMap().value("checked").toBool());
        for (const QVariant &item : before)
            QCOMPARE(item.toMap().value("keys").toString(), QString());
        QCOMPARE(result.value("choice").toInt(), 1);
        QVERIFY(!after.at(0).toMap().value("checked").toBool());
        QVERIFY(after.at(1).toMap().value("checked").toBool());
        for (const QVariant &item : after)
            QCOMPARE(item.toMap().value("keys").toString(), QString());

        // 3. PreviewPane's "Opens with" menu uses FolioMenuItem.checked (never keys: "✓").
        Backend backend(home.path());
        Places places(home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("chooser", false);
        engine.rootContext()->setContextProperty("translator", QVariantMap{{"language", "en"}, {"dateLocale", "en_US"}});
        QQmlComponent paneComp(&engine);
        paneComp.setData(R"qml(
            import QtQuick
            Window {
                width: 600; height: 600; visible: true
                QtObject {
                    id: stubOps
                    signal modesChanged(var paths)
                    property var store: ({ pickedId: "app-a" })
                    function appsFor() {
                        return [
                            { id: "app-a", name: "App A", isDefault: store.pickedId === "app-a" },
                            { id: "app-b", name: "App B", isDefault: store.pickedId === "app-b" }
                        ]
                    }
                    function defaultAppName() { return store.pickedId === "app-a" ? "App A" : "App B" }
                    function setDefaultApp(path, id) { store.pickedId = id }
                }
                QtObject {
                    id: stubFolderPane
                    property var current: ({ path: "/tmp/note.txt", name: "note.txt", kind: "text", mime: "text/plain", isDir: false, size: 12 })
                    property bool inTrash: false
                    property int currentIndex: 0
                    property var paneBackend: backend
                    property var paneFileOps: stubOps
                }
                PreviewPane {
                    id: previewPane
                    anchors.fill: parent
                    folderPane: stubFolderPane
                }
                function inspectAppsMenu() {
                    const findMenu = item => {
                        for (const child of item.resources) {
                            if (child && typeof child.itemAt === "function" && child.count > 0)
                                return child
                        }
                        for (const child of item.children) {
                            const found = findMenu(child)
                            if (found) return found
                        }
                        return null
                    }
                    const menu = findMenu(previewPane)
                    const snapshot = () => {
                        const out = []
                        for (let i = 0; i < menu.count; ++i) {
                            const entry = menu.itemAt(i)
                            out.push({ text: entry.text, checked: entry.checked, keys: entry.keys })
                        }
                        return out
                    }
                    const before = snapshot()
                    menu.itemAt(1).triggered()
                    const after = snapshot()
                    return { before: before, after: after }
                }
            }
        )qml", QUrl("qrc:/FolioUI/PreviewPaneCheckedTest.qml"));
        std::unique_ptr<QObject> paneRoot(paneComp.create());
        QVERIFY2(paneRoot, qPrintable(paneComp.errorString()));
        QVariant paneResVar;
        QMetaObject::invokeMethod(paneRoot.get(), "inspectAppsMenu", Q_RETURN_ARG(QVariant, paneResVar));
        const QVariantMap paneRes = paneResVar.toMap();
        const QVariantList paneBefore = paneRes.value("before").toList();
        const QVariantList paneAfter = paneRes.value("after").toList();
        QCOMPARE(paneBefore.size(), 2);
        QVERIFY(paneBefore.at(0).toMap().value("checked").toBool());
        QVERIFY(!paneBefore.at(1).toMap().value("checked").toBool());
        for (const QVariant &item : paneBefore)
            QCOMPARE(item.toMap().value("keys").toString(), QString());
        QCOMPARE(paneAfter.size(), 2);
        QVERIFY(!paneAfter.at(0).toMap().value("checked").toBool());
        QVERIFY(paneAfter.at(1).toMap().value("checked").toBool());
        for (const QVariant &item : paneAfter)
            QCOMPARE(item.toMap().value("keys").toString(), QString());
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void deduplicatedReadsAsTextAndLinkKindHelpers()
    {
        // Backend::readsAsText delegates to Previewer::readsAsText consistently.
        struct TextCase { QString kind, mime; bool expected; };
        const QList<TextCase> textCases{
            {"text", "text/plain", true},
            {"code", "text/x-python", true},
            {"spreadsheet", "text/csv", true},
            {"spreadsheet", "text/tab-separated-values", true},
            {"spreadsheet", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", false},
            {"archive", "application/zip", false},
            {"other", "application/octet-stream", false},
        };
        for (const auto &c : textCases) {
            QCOMPARE(Previewer::readsAsText(c.kind, c.mime), c.expected);
            QCOMPARE(Backend::readsAsText(c.kind, c.mime), c.expected);
        }

        // Canonical symlink errno mapping and invalid-link kind predicate.
        QCOMPARE(FolderModel::linkKindForError(ELOOP), QStringLiteral("loop"));
        QCOMPARE(FolderModel::linkKindForError(EACCES), QStringLiteral("unreadable"));
        QCOMPARE(FolderModel::linkKindForError(EPERM), QStringLiteral("unreadable"));
        QCOMPARE(FolderModel::linkKindForError(ENOENT), QStringLiteral("broken"));
        QCOMPARE(FolderModel::linkKindForError(ENOTDIR), QStringLiteral("broken"));

        QVERIFY(FolderModel::isInvalidLinkKind(QStringLiteral("broken")));
        QVERIFY(FolderModel::isInvalidLinkKind(QStringLiteral("loop")));
        QVERIFY(FolderModel::isInvalidLinkKind(QStringLiteral("unreadable")));
        QVERIFY(!FolderModel::isInvalidLinkKind(QStringLiteral("folder")));
        QVERIFY(!FolderModel::isInvalidLinkKind(QStringLiteral("text")));
        QVERIFY(!FolderModel::isInvalidLinkKind(QString()));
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
                property bool altDown: false
                property bool shiftDown: false
                property var trashed: []
                property var deleted: []
                property QtObject fileOps: QtObject {
                    function altHeld() { return win.altDown }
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

        // 1. Alt held (as when opened via Alt+Return) must keep Trash, not Delete….
        window->setProperty("altDown", true);
        window->setProperty("shiftDown", false);
        QVERIFY(QMetaObject::invokeMethod(window, "openMenu", Q_ARG(QVariant, row)));
        QTRY_VERIFY(menu->property("visible").toBool());
        QCOMPARE(menu->property("shifted").toBool(), false);
        QCOMPARE(lastItem()->property("text").toString(), QStringLiteral("Trash"));
        // Wait past the 50ms poll timer: Alt held must never flip it to Delete….
        QTest::qWait(120);
        QCOMPARE(menu->property("shifted").toBool(), false);
        QCOMPARE(lastItem()->property("text").toString(), QStringLiteral("Trash"));
        QVERIFY(QMetaObject::invokeMethod(lastItem(), "triggered"));
        QCOMPARE(window->property("trashed").toStringList(), QStringList{dir.filePath("Docs")});
        QVERIFY(window->property("deleted").toStringList().isEmpty());
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("visible").toBool());

        // 2. Shift held switches Trash to Delete… and emits deleteRequested.
        window->setProperty("altDown", false);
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
            SplitFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1100, 640), 2, 320);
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

    // M8: PreviewPane primary button says "Extract" for archives (matching Backend::open),
    //     not "Open with <app>", while non-archives and trashed archives still name their app.
    void previewPaneArchiveButtonMatchesExtractAction()
    {
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("bsdtar not installed");

        QTemporaryDir dir;
        const auto dataHome = dataHomeAt(dir.filePath("data"));
        const QString srcDir = dir.filePath("src");
        QVERIFY(QDir().mkdir(srcDir));
        write(srcDir + "/inside.txt", "extracted payload");
        const QString archivePath = dir.filePath("bundle.zip");
        pack(archivePath, srcDir, {"inside.txt"});
        const QString notePath = dir.filePath("readme.txt");
        write(notePath, "plain text");

        FileOps fileOps;
        Backend backend(dir.path());
        backend.setFileOps(&fileOps);
        Theme theme(dir.filePath("theme"));
        Translator translator(dir.filePath("language"), dir.path());

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("places", QVariantMap{{"devices", QVariantList()}, {"home", dir.path()}});
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("realFileOps", &fileOps);
        engine.rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));

        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Item {
                id: host
                width: 360; height: 640
                property bool paneInTrash: false
                property int canExtractCalls: 0
                property int inTrashCalls: 0
                property var currentItem: ({})
                property QtObject fakePane: QtObject {
                    property var current: host.currentItem
                    property bool inTrash: host.paneInTrash
                    property var paneBackend: backend
                    property QtObject paneFileOps: QtObject {
                        signal modesChanged(var paths)
                        function appsFor(path, mime) { return [] }
                        function canExtract(paths) { host.canExtractCalls++; return realFileOps.canExtract(paths) }
                        function inTrash(path) { host.inTrashCalls++; return realFileOps.inTrash(path) }
                        function defaultAppName(mime) {
                            if (mime === "application/zip" || mime === "application/x-compressed-tar") return "Archive Manager"
                            if (mime === "application/gzip") return "Gzip Viewer"
                            if (mime === "application/vnd.efi.iso" || mime === "application/x-cd-image") return "Disk Image Mounter"
                            if (mime === "text/plain") return "Plain"
                            return ""
                        }
                    }
                }
                PreviewPane {
                    id: preview
                    objectName: "previewPane"
                    anchors.fill: parent
                    folderPane: host.fakePane
                }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/PreviewPaneArchiveButtonTest.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> host(component.create());
        QVERIFY(host);

        QObject *openButton = host->findChild<QObject *>("openButton");
        QVERIFY(openButton);

        const auto select = [&](const QString &path, const QString &kind, const QString &mime, bool isDir = false) {
            const QFileInfo fi(path);
            host->setProperty("currentItem", QVariantMap{
                {"path", path}, {"name", fi.fileName()}, {"isDir", isDir},
                {"kind", kind}, {"mime", mime}, {"size", fi.size()}, {"modified", fi.lastModified()}
            });
        };

        // 1. Non-archive shows "Open with Plain".
        select(notePath, "text", "text/plain");
        QTRY_COMPARE(backend.details().value("path").toString(), notePath);
        QCOMPARE(openButton->property("text").toString(), QStringLiteral("Open with Plain"));

        // 2. Regular archive never advertises "Open with Archive Manager" while pending
        //    (shows neutral "Open"), then settles on "Extract" once Backend::describe() finishes
        //    with zero UI-thread canExtract()/inTrash() calls, and clicking extracts it.
        select(archivePath, "archive", "application/zip");
        QCOMPARE(openButton->property("text").toString(), QStringLiteral("Open"));
        QTRY_COMPARE(backend.details().value("path").toString(), archivePath);
        QCOMPARE(openButton->property("text").toString(), QStringLiteral("Extract"));
        QCOMPARE(host->property("canExtractCalls").toInt(), 0);
        QCOMPARE(host->property("inTrashCalls").toInt(), 0);
        QVERIFY(QMetaObject::invokeMethod(openButton, "clicked"));
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("inside.txt")));
        QCOMPARE(contents(dir.filePath("inside.txt")), QByteArray("extracted payload"));

        // 3. Exact parity with Backend::open() / FileOps::canExtract():
        //    - A FIFO named "fake.zip" is NOT a regular file -> keeps "Open with Archive Manager".
        //    - ISO and lone .txt.gz streams are NOT extractable -> keep "Open with <app>".
        //    - A directory named "*.zip" keeps "Open folder".
        const QString fifoPath = dir.filePath("fake.zip");
        QCOMPARE(::mkfifo(QFile::encodeName(fifoPath).constData(), 0600), 0);
        QVERIFY(!fileOps.canExtract({fifoPath}));
        select(fifoPath, "archive", "application/zip");
        QTRY_COMPARE(backend.details().value("path").toString(), fifoPath);
        QCOMPARE(openButton->property("text").toString(), QStringLiteral("Open with Archive Manager"));

        const QString isoPath = dir.filePath("disc.iso");
        write(isoPath, "iso");
        QVERIFY(!fileOps.canExtract({isoPath}));
        select(isoPath, "disk", "application/x-cd-image");
        QTRY_COMPARE(backend.details().value("path").toString(), isoPath);
        QCOMPARE(openButton->property("text").toString(), QStringLiteral("Open with Disk Image Mounter"));

        const QString gzPath = dir.filePath("notes.txt.gz");
        write(gzPath, "gz");
        QVERIFY(!fileOps.canExtract({gzPath}));
        select(gzPath, "archive", "application/gzip");
        QTRY_COMPARE(backend.details().value("path").toString(), gzPath);
        QCOMPARE(openButton->property("text").toString(), QStringLiteral("Open with Gzip Viewer"));

        select(dir.filePath("folder.zip"), "folder", "inode/directory", true);
        QCOMPARE(openButton->property("text").toString(), QStringLiteral("Open folder"));

        // 4. Archive inside a trash folder reached outside the trash pane (e.g. hidden-file search)
        //    is rejected off-thread by Backend::describe() without calling paneFileOps.inTrash() on UI thread.
        const QString trashSub = FileOps::homeTrash() + "/files/sub";
        QVERIFY(QDir().mkpath(trashSub));
        const QString trashedZip = trashSub + "/trashed.zip";
        QVERIFY(QFile::copy(archivePath, trashedZip));
        QVERIFY(FileOps::inTrash(trashedZip));
        select(trashedZip, "archive", "application/zip");
        QTRY_COMPARE(backend.details().value("path").toString(), trashedZip);
        QCOMPARE(openButton->property("text").toString(), QStringLiteral("Open with Archive Manager"));

        // 5. Archive in a trashed pane also settles on "Open with Archive Manager" (not "Extract").
        host->setProperty("paneInTrash", true);
        select(archivePath, "archive", "application/zip");
        QTRY_COMPARE(backend.details().value("path").toString(), archivePath);
        QTRY_COMPARE(openButton->property("text").toString(), QStringLiteral("Open with Archive Manager"));
        QCOMPARE(host->property("canExtractCalls").toInt(), 0);
        QCOMPARE(host->property("inTrashCalls").toInt(), 0);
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

    void extractAllFailedSkipsEmptyPlacementJob()
    {
        if (QStandardPaths::findExecutable("bsdtar").isEmpty())
            QSKIP("Extracting needs bsdtar.");
        FileOps::forgetHistory();
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        write(dir.filePath("bad1.zip"), QByteArray(128, 'a'));
        write(dir.filePath("bad2.zip"), QByteArray(128, 'b'));

        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        QSignalSpy done(&ops, &FileOps::done);
        bool wasBusy = false;
        int busyStarts = 0;
        connect(&ops, &FileOps::busyChanged, &ops, [&] {
            const bool nowBusy = !ops.busy().isEmpty();
            if (!wasBusy && nowBusy)
                ++busyStarts;
            wasBusy = nowBusy;
        });

        ops.extract({dir.filePath("bad1.zip"), dir.filePath("bad2.zip")});
        QVERIFY(failed.wait(5000));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCoreApplication::processEvents();

        QCOMPARE(failed.count(), 1);
        QCOMPARE(done.count(), 0);
        // Only the unpack job should run; no redundant second placement job.
        QCOMPARE(busyStarts, 1);
        QCOMPARE(ops.undoName(), QString());
        QCOMPARE(everything(dir.path()), QStringList({"bad1.zip", "bad2.zip"}));
    }

    void pendingNewFolderCancelPreservesUndoOrderAndSettlesLeaks()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // 1. FIFO cancel of two concurrent pending folders at a full 50-entry
        // undo stack restores both evicted entries in their original order.
        FileOps::forgetHistory();
        FileOps opsA, opsB;
        QString cur = dir.filePath("c-0.txt");
        write(cur, "x");
        for (int i = 1; i <= 50; ++i) {
            const QString nextName = QString("c-%1.txt").arg(i);
            QCOMPARE(opsA.rename(cur, nextName), QString());
            cur = dir.filePath(nextName);
        }
        opsA.newFolder(dir.path());
        opsB.newFolder(dir.path());
        QCOMPARE(opsA.discardNewFolder(dir.filePath("Untitled Folder")), QString());
        QCOMPARE(opsB.discardNewFolder(dir.filePath("Untitled Folder 2")), QString());
        for (int i = 50; i >= 1; --i) {
            QCOMPARE(opsA.undoName(), QString("Undo Rename"));
            opsA.undo();
            QTRY_VERIFY(QFileInfo::exists(dir.filePath(QString("c-%1.txt").arg(i - 1))) && opsA.busy().isEmpty());
        }
        QCOMPARE(opsA.undoName(), QString());

        // 2. Cancelling a non-empty pending folder keeps it, settles its
        // pending state, and does not let another cancel restore savedRedo.
        FileOps::forgetHistory();
        write(dir.filePath("r1.txt"), "x");
        QCOMPARE(opsA.rename(dir.filePath("r1.txt"), "r2.txt"), QString());
        opsA.undo();
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("r1.txt")) && opsA.busy().isEmpty());

        opsA.newFolder(dir.path());
        opsB.newFolder(dir.path());
        write(dir.filePath("Untitled Folder/keep.txt"), "k");
        QCOMPARE(opsA.discardNewFolder(dir.filePath("Untitled Folder")), QString());
        QVERIFY(QFileInfo(dir.filePath("Untitled Folder/keep.txt")).exists());
        QCOMPARE(opsB.discardNewFolder(dir.filePath("Untitled Folder 2")), QString());
        QVERIFY(!QFileInfo::exists(dir.filePath("Untitled Folder 2")));

        QSignalSpy notice(&opsA, &FileOps::notice);
        opsA.redo();
        QCOMPARE(notice.count(), 1);
        QVERIFY(QFileInfo::exists(dir.filePath("r1.txt")));
        QVERIFY(!QFileInfo::exists(dir.filePath("r2.txt")));

        // 3. Cancelling a pending folder that was already removed externally
        // drops its bogus MakingFolder undo entry and restores savedRedo.
        FileOps::forgetHistory();
        QVERIFY(QDir(dir.filePath("Untitled Folder")).removeRecursively());
        QCOMPARE(opsA.rename(dir.filePath("r1.txt"), "r2.txt"), QString());
        opsA.undo();
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("r1.txt")) && opsA.busy().isEmpty());

        opsA.newFolder(dir.path());
        QVERIFY(QDir().rmdir(dir.filePath("Untitled Folder")));
        QCOMPARE(opsA.discardNewFolder(dir.filePath("Untitled Folder")), QString());
        QCOMPARE(opsA.undoName(), QString());
        opsA.redo();
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("r2.txt")) && opsA.busy().isEmpty());

        // 4. Destroying a FileOps settles its abandoned pending folder so
        // savedRedo is not leaked to another pane's cancel.
        FileOps::forgetHistory();
        QCOMPARE(opsA.rename(dir.filePath("r2.txt"), "r3.txt"), QString());
        opsA.undo();
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("r2.txt")) && opsA.busy().isEmpty());

        {
            FileOps transient;
            transient.newFolder(dir.path());
            QVERIFY(QFileInfo(dir.filePath("Untitled Folder")).isDir());
            opsB.newFolder(dir.path());
            QVERIFY(QFileInfo(dir.filePath("Untitled Folder 2")).isDir());
        }
        QCOMPARE(opsB.discardNewFolder(dir.filePath("Untitled Folder 2")), QString());
        QVERIFY(!QFileInfo::exists(dir.filePath("Untitled Folder 2")));
        notice.clear();
        opsA.redo();
        QCOMPARE(notice.count(), 1);
        QVERIFY(QFileInfo::exists(dir.filePath("r2.txt")));
        QVERIFY(!QFileInfo::exists(dir.filePath("r3.txt")));

        // 5. Evicting an older MakingFolder with the same path matches by
        // history ID, not path, so a newer pending folder keeps its state.
        FileOps::forgetHistory();
        QTemporaryDir reuse;
        QVERIFY(reuse.isValid());
        opsA.newFolder(reuse.path());
        QVERIFY(QDir().rmdir(reuse.filePath("Untitled Folder")));
        QString seq = reuse.filePath("f-0.txt");
        write(seq, "x");
        for (int i = 1; i <= 49; ++i) {
            const QString nextName = QString("f-%1.txt").arg(i);
            QCOMPARE(opsA.rename(seq, nextName), QString());
            seq = reuse.filePath(nextName);
        }
        opsA.undo();
        QTRY_VERIFY(QFileInfo::exists(reuse.filePath("f-48.txt")) && opsA.busy().isEmpty());

        opsA.newFolder(reuse.path()); // Reuses "Untitled Folder" with a new history ID.
        opsB.newFolder(reuse.path()); // Evicts the old externally-deleted "Untitled Folder".
        QCOMPARE(opsA.discardNewFolder(reuse.filePath("Untitled Folder")), QString());
        QCOMPARE(opsB.discardNewFolder(reuse.filePath("Untitled Folder 2")), QString());
        opsA.redo();
        QTRY_VERIFY(QFileInfo::exists(reuse.filePath("f-49.txt")) && opsA.busy().isEmpty());

        // 6. When a pending folder ages out of the 50-entry undo history, it
        // is kept on disk and clears savedRedo so cancelling later pending
        // folders cannot resurrect the old redo branch.
        FileOps::forgetHistory();
        QTemporaryDir age;
        QVERIFY(age.isValid());
        write(age.filePath("x1.txt"), "x");
        QCOMPARE(opsA.rename(age.filePath("x1.txt"), "x2.txt"), QString());
        opsA.undo();
        QTRY_VERIFY(QFileInfo::exists(age.filePath("x1.txt")) && opsA.busy().isEmpty());
        for (int i = 0; i < 51; ++i)
            opsA.newFolder(age.path());
        for (int i = 2; i <= 51; ++i)
            QCOMPARE(opsA.discardNewFolder(age.filePath(QString("Untitled Folder %1").arg(i))), QString());
        QVERIFY(QFileInfo(age.filePath("Untitled Folder")).isDir());
        notice.clear();
        opsA.redo();
        QCOMPARE(notice.count(), 1);
        QVERIFY(QFileInfo::exists(age.filePath("x1.txt")));
        QVERIFY(!QFileInfo::exists(age.filePath("x2.txt")));

        // 7. If the parent directory loses search permission (EACCES),
        // discardNewFolder preserves the MakingFolder undo entry rather than
        // misclassifying the unreadable path as externally deleted.
        if (::geteuid() != 0) {
            FileOps::forgetHistory();
            QTemporaryDir locked;
            QVERIFY(locked.isValid());
            const QByteArray lockedPath = QFile::encodeName(locked.path());
            auto restorePerms = qScopeGuard([lockedPath] { ::chmod(lockedPath.constData(), 0700); });
            opsA.newFolder(locked.path());
            QCOMPARE(opsA.undoName(), QString("Undo New Folder"));
            QCOMPARE(::chmod(lockedPath.constData(), 0600), 0);
            QCOMPARE(opsA.discardNewFolder(locked.filePath("Untitled Folder")), QString());
            QCOMPARE(::chmod(lockedPath.constData(), 0700), 0);
            QVERIFY(QFileInfo(locked.filePath("Untitled Folder")).isDir());
            QCOMPARE(opsA.undoName(), QString("Undo New Folder"));
        }

        // 8. When two panes created folders at the same path (after an
        // external move), cancelling resolves the matching entry and keeps
        // searching past a newer mismatched entry without settling the wrong
        // pane's pending record.
        FileOps::forgetHistory();
        QTemporaryDir samePath;
        QVERIFY(samePath.isValid());
        write(samePath.filePath("p1.txt"), "x");
        QCOMPARE(opsA.rename(samePath.filePath("p1.txt"), "p2.txt"), QString());
        opsA.undo();
        QTRY_VERIFY(QFileInfo::exists(samePath.filePath("p1.txt")) && opsA.busy().isEmpty());

        opsA.newFolder(samePath.path());
        QVERIFY(QFile::rename(samePath.filePath("Untitled Folder"), samePath.filePath("saved")));
        opsB.newFolder(samePath.path());
        QVERIFY(QDir().rmdir(samePath.filePath("Untitled Folder")));
        QVERIFY(QFile::rename(samePath.filePath("saved"), samePath.filePath("Untitled Folder")));

        // opsA owns the older inode currently at "Untitled Folder"; cancelling
        // removes it and drops opsA's entry without settling opsB's record.
        QCOMPARE(opsA.discardNewFolder(samePath.filePath("Untitled Folder")), QString());
        QVERIFY(!QFileInfo::exists(samePath.filePath("Untitled Folder")));
        // Cancelling opsB now finds its entry gone (ENOENT), drops it, and
        // restores savedRedo since both pending folders were cancelled.
        QCOMPARE(opsB.discardNewFolder(samePath.filePath("Untitled Folder")), QString());
        opsA.redo();
        QTRY_VERIFY(QFileInfo::exists(samePath.filePath("p2.txt")) && opsA.busy().isEmpty());

        // Even with no owned pending record (e.g. another op cleared
        // s_pending), scanning past a newer mismatched entry still finds and
        // removes the older entry whose inode matches.
        FileOps::forgetHistory();
        opsA.newFolder(samePath.path());
        QVERIFY(QFile::rename(samePath.filePath("Untitled Folder"), samePath.filePath("saved")));
        opsB.newFolder(samePath.path());
        QVERIFY(QDir().rmdir(samePath.filePath("Untitled Folder")));
        QVERIFY(QFile::rename(samePath.filePath("saved"), samePath.filePath("Untitled Folder")));
        QCOMPARE(opsA.rename(samePath.filePath("p2.txt"), "p3.txt"), QString()); // clears s_pending
        QCOMPARE(opsA.discardNewFolder(samePath.filePath("Untitled Folder")), QString());
        QVERIFY(!QFileInfo::exists(samePath.filePath("Untitled Folder")));

        // 9. If another pane renames the freshly created folder while the
        // naming dialog is open, cancelling must preserve both the Renaming
        // and MakingFolder undo entries instead of pruning MakingFolder.
        FileOps::forgetHistory();
        opsA.newFolder(samePath.path());
        QCOMPARE(opsB.rename(samePath.filePath("Untitled Folder"), "renamed-elsewhere"), QString());
        QCOMPARE(opsA.discardNewFolder(samePath.filePath("Untitled Folder")), QString());
        QCOMPARE(opsA.undoName(), QString("Undo Rename"));
        opsA.undo();
        QTRY_VERIFY(QFileInfo(samePath.filePath("Untitled Folder")).isDir() && opsA.busy().isEmpty());
        QCOMPARE(opsA.undoName(), QString("Undo New Folder"));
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

    void windowsDestroysPendingAndOpenWindowsOnTeardown()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        write(dir.filePath("a.txt"), "x");

        Translator translator(dir.filePath("language"), dir.path());
        Theme theme(dir.filePath("theme"));
        Places places(dir.path());
        Thumbnails thumbnails(dir.filePath("cache"));
        Plugins plugins(QStringLiteral("en"), {}, dir.filePath("folio.conf"));
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);

        QPointer<QQuickWindow> closedWindow;
        QPointer<QObject> closedSplit;
        QPointer<QQuickWindow> openWindow;
        QPointer<QObject> openSplit;
        {
            Windows windows(&engine, &plugins, &places);
            const QWindowList beforeFirst = QGuiApplication::topLevelWindows();
            QVERIFY(windows.open(dir.path()));
            for (QWindow *w : QGuiApplication::topLevelWindows())
                if (!beforeFirst.contains(w))
                    closedWindow = qobject_cast<QQuickWindow *>(w);
            QVERIFY(closedWindow);
            closedSplit = windows.openSplit(closedWindow, dir.path());
            QVERIFY(closedSplit);

            const QWindowList beforeSecond = QGuiApplication::topLevelWindows();
            QVERIFY(windows.open(dir.path()));
            for (QWindow *w : QGuiApplication::topLevelWindows())
                if (!beforeSecond.contains(w))
                    openWindow = qobject_cast<QQuickWindow *>(w);
            QVERIFY(openWindow);
            openSplit = windows.openSplit(openWindow, dir.path());
            QVERIFY(openSplit);

            // Close the first window without flushing DeferredDelete, and leave
            // the second window open; ~Windows() must destroy all four panes
            // before QQmlEngine unwinds.
            closedWindow->close();
            QVERIFY(closedWindow);
        }
        QVERIFY(!closedWindow);
        QVERIFY(!closedSplit);
        QVERIFY(!openWindow);
        QVERIFY(!openSplit);
    }

    void qSettingsPathIsIsolatedPerSlot()
    {
        const QString firstPath = QSettings().fileName();
        QVERIFY2(firstPath.startsWith(slotConfig->path() + '/'), qPrintable(firstPath));
        {
            QSettings first;
            first.setValue("viewMode", QStringLiteral("grid"));
            first.sync();
        }
        QCOMPARE(QSettings().value("viewMode").toString(), QStringLiteral("grid"));

        cleanup();
        init();

        QSettings second;
        const QString secondPath = second.fileName();
        QVERIFY2(secondPath.startsWith(slotConfig->path() + '/'), qPrintable(secondPath));
        QVERIFY2(secondPath != firstPath, qPrintable(secondPath));
        QVERIFY(!second.contains("viewMode"));
    }

    void columnsRevealEndUnderClampedContentWidth_data()
    {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("ltr") << false;
        QTest::newRow("rtl") << true;
    }

    void columnsRevealEndUnderClampedContentWidth()
    {
        QFETCH(bool, mirrored);
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QString deep = home.filePath("a/b/c");
        QVERIFY(QDir().mkpath(deep + "/sub"));
        write(deep + "/sub/leaf.txt", "x");

        Backend backend(home.path());
        Places places(home.path());
        backend.setPlaces(&places);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), home.path());
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("plugins", QVariantMap{{"views", QVariantMap{}}});
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));

        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                property bool mirrored
                width: 783; height: 480; visible: true
                property alias cursor: columns.currentIndex
                Item {
                    anchors.fill: parent
                    LayoutMirroring.enabled: mirrored
                    LayoutMirroring.childrenInherit: true
                    FolderColumns { id: columns; objectName: "columns"; anchors.fill: parent }
                }
                function flick() {
                    return Array.from(columns.children).find(c => c.contentX !== undefined)
                }
                function startAt(path) { columns.startAt(path) }
                function scrollOldest() {
                    const f = flick()
                    f.contentX = mirrored ? f.contentWidth - f.width : 0
                }
                function contentX() { return flick().contentX }
                function contentWidth() { return flick().contentWidth }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/ColumnsClampedRevealTest.qml"));
        std::unique_ptr<QObject> root(component.createWithInitialProperties({{"mirrored", mirrored}}));
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));

        const auto readReal = [&](const char *fn) {
            QVariant v;
            QMetaObject::invokeMethod(root.get(), fn, Q_RETURN_ARG(QVariant, v));
            return v.toReal();
        };

        // Pick home/a/b/c so hidden = 3 (hiddenWidth = 783) and flick.contentWidth
        // is clamped at hiddenWidth + width = 1566.
        QMetaObject::invokeMethod(root.get(), "startAt", Q_ARG(QVariant, deep));
        backend.navigate(deep);
        QTRY_COMPARE(backend.folder()->rowCount(), 1);
        const qreal clampedWidth = 3 * 261.0 + 783.0;
        const qreal revealedX = mirrored ? 0.0 : 3 * 261.0;
        QTRY_COMPARE(readReal("contentWidth"), clampedWidth);
        QTRY_COMPARE(readReal("contentX"), revealedX);

        // Scroll back to the oldest ancestor, then select `sub` so `inside`
        // appears while flick.contentWidth stays clamped at 1566.
        QMetaObject::invokeMethod(root.get(), "scrollOldest");
        QTRY_COMPARE(readReal("contentX"), mirrored ? 3 * 261.0 : 0.0);
        root->setProperty("cursor", 0);
        QCOMPARE(readReal("contentWidth"), clampedWidth);
        QTRY_COMPARE(readReal("contentX"), revealedX);

        // Scroll oldest again, then verify a breadcrumb-only refresh (e.g. from
        // Places::changed on a drive rename/mount update) preserves contentX
        // instead of snapping back to the newest column.
        QMetaObject::invokeMethod(root.get(), "scrollOldest");
        const qreal oldestX = mirrored ? 3 * 261.0 : 0.0;
        QTRY_COMPARE(readReal("contentX"), oldestX);
        emit places.changed();
        QCoreApplication::processEvents();
        QCOMPARE(readReal("contentX"), oldestX);

        // Navigating into `sub` (still within the clamped contentWidth) does
        // call revealEnd() and brings `here` back into view.
        backend.navigate(deep + "/sub");
        QTRY_COMPARE(backend.folder()->rowCount(), 1);
        QTRY_COMPARE(readReal("contentWidth"), clampedWidth);
        QTRY_COMPARE(readReal("contentX"), revealedX);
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
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");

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

        // Regular empty folders keep showing "No items".
        backend.navigate(emptyDir);
        QTRY_VERIFY(backend.path() == emptyDir && !backend.folder()->loading());
        QTRY_COMPARE(placeholder->property("text").toString(), QStringLiteral("No items"));
    }

    void folderDropClearsHighlightOverRefusingSubfolderAndGuardsNullItems()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        QVERIFY(QDir(home.path()).mkpath("project/install"));
        QVERIFY(QDir(home.path()).mkpath("other"));

        FileOps ops;
        const std::unique_ptr<QQmlPropertyMap> theme(QQmlPropertyMap::create());
        theme->insert("accent", QColor(Qt::blue));
        theme->insert("radius", 0);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("fileOps", &ops);
        engine.rootContext()->setContextProperty("theme", theme.get());
        engine.rootContext()->setContextProperty("home", home.path());

        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            Window {
                width: 200; height: 200; visible: true
                property bool detachItems: false
                property bool otherContains: false
                FolderDrop {
                    id: dropArea; objectName: "dropArea"
                    anchors.fill: parent; z: -1
                    folder: home
                    items: detachItems ? null : list
                }
                ListView {
                    id: list; anchors.fill: parent; model: ["project", "other"]
                    delegate: DropArea {
                        required property string modelData
                        readonly property bool isDir: true
                        width: 200; height: 40
                        onEntered: (drag) => { drag.accepted = fileOps.canDrop(drag.urls, home + '/' + modelData) }
                        onContainsDragChanged: if (modelData === "other") otherContains = containsDrag
                    }
                }
            }
        )", QUrl::fromLocalFile(QFINDTESTDATA("../src/FolderDrop.qml") + ".highlight.test.qml"));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));

        auto *dropArea = window->findChild<QQuickItem *>("dropArea");
        QVERIFY(dropArea);
        QVERIFY(!dropArea->childItems().isEmpty());
        QQuickItem *highlight = dropArea->childItems().first();
        QVERIFY(!highlight->isVisible());

        QMimeData data;
        data.setUrls({QUrl::fromLocalFile(home.filePath("project/install"))});

        // 1. Entering empty space lights up the backdrop highlight.
        QDragEnterEvent enterEmpty(QPointF(100, 150), Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &enterEmpty);
        QVERIFY(enterEmpty.isAccepted());
        QVERIFY(highlight->isVisible());

        // 2. Moving onto the refusing subfolder rejects the move (forbidden cursor)
        // and clears the backdrop highlight.
        QDragMoveEvent moveOverRefusing(QPointF(100, 20), Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &moveOverRefusing);
        QVERIFY(!moveOverRefusing.isAccepted());
        QVERIFY(!highlight->isVisible());

        // 3. Moving onto an accepting subfolder activates that subfolder while keeping backdrop unlit.
        QDragMoveEvent moveOverAccepting(QPointF(100, 60), Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &moveOverAccepting);
        QVERIFY(moveOverAccepting.isAccepted());
        QVERIFY(root->property("otherContains").toBool());
        QVERIFY(!highlight->isVisible());

        // 4. Moving back to empty space restores drag acceptance and the backdrop highlight.
        QDragMoveEvent moveBackEmpty(QPointF(100, 150), Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &moveBackEmpty);
        QVERIFY(moveBackEmpty.isAccepted());
        QVERIFY(!root->property("otherContains").toBool());
        QVERIFY(highlight->isVisible());

        QDragLeaveEvent leave;
        QGuiApplication::sendEvent(window, &leave);
        QVERIFY(!highlight->isVisible());

        // 5. Entering directly over the refusing subfolder rejects (forbidden cursor),
        // and moving off it onto empty space then accepts and lights up the backdrop.
        QDragEnterEvent enterRefusing(QPointF(100, 20), Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &enterRefusing);
        QVERIFY(!enterRefusing.isAccepted());
        QVERIFY(!highlight->isVisible());

        QDragMoveEvent moveToEmpty(QPointF(100, 150), Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &moveToEmpty);
        QVERIFY(moveToEmpty.isAccepted());
        QVERIFY(highlight->isVisible());

        QDragLeaveEvent leave2;
        QGuiApplication::sendEvent(window, &leave2);
        QVERIFY(!highlight->isVisible());

        // 6. Null `items` (e.g. while a Loader is switching views) safely rejects without error.
        root->setProperty("detachItems", true);
        QDragEnterEvent enterDetached(QPointF(100, 150), Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &enterDetached);
        QVERIFY(!enterDetached.isAccepted());
        QVERIFY(!highlight->isVisible());
        QDropEvent dropDetached(QPointF(100, 150), Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &dropDetached);
        QVERIFY(!dropDetached.isAccepted());

        // 6. Dropping with CopyAction | LinkAction (FileDrag's actions) accepts a supported action.
        root->setProperty("detachItems", false);
        QSignalSpy done(&ops, &FileOps::done);
        QDragEnterEvent enterCopy(QPointF(100, 150), Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &enterCopy);
        QVERIFY(enterCopy.isAccepted());
        QDropEvent dropCopy(QPointF(100, 150), Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &dropCopy);
        QVERIFY(dropCopy.isAccepted());
        QCOMPARE(dropCopy.dropAction(), Qt::CopyAction);
        QVERIFY(done.wait(3000));
        QVERIFY(QFileInfo(home.filePath("install")).isDir());
    }

    void fileTileZoomDragHotspotAndDropAction()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        QVERIFY(QDir(home.path()).mkpath("target"));
        write(home.filePath("notes.txt"), "hello");

        Backend backend(home.path());
        backend.navigate(home.path());
        QTRY_COMPARE(backend.folder()->rowCount(), 2);
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        Translator translator(home.filePath("language"), sourceFolder() + "/i18n");
        Thumbnails thumbnails(home.filePath("cache"), {home.filePath("none")});

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("fileOps", &fileOps);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("targetPath", home.filePath("target"));
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));

        // 1. FileDrag keeps CopyAction | LinkAction without MoveAction so
        // external drops out of Folio never default to moving files.
        QQmlComponent dragComp(&engine);
        dragComp.setData("import QtQuick\nFileDrag { readonly property int actions: Drag.supportedActions }\n",
                         QUrl::fromLocalFile(sourceFolder() + "/FileDragActionsTest.qml"));
        std::unique_ptr<QObject> fileDrag(dragComp.create());
        QVERIFY2(fileDrag, qPrintable(dragComp.errorString()));
        QCOMPARE(fileDrag->property("actions").toInt(), int(Qt::CopyAction | Qt::LinkAction));

        // 2. FileTile captures the zoomed artBox and centers the drag hotSpot
        // on the captured image rather than using tile.width / 2.
        QQmlComponent tileComp(&engine);
        tileComp.setData(R"(
            import QtQuick
            Window {
                id: win
                width: 480; height: 360; visible: true
                property alias tileZoom: entry.zoom
                property point startedHotSpot: Qt.point(-1, -1)
                property int starts: 0
                property var drags: QtObject {
                    function start(uriList, picture, hotSpot) {
                        win.startedHotSpot = hotSpot
                        win.starts += 1
                    }
                }
                FileTile {
                    id: entry; objectName: "entry"
                    x: 20; y: 20; width: 320; height: 300
                    zoom: 1
                    index: 0; name: "target"; path: targetPath; isDir: true
                    kind: "folder"; mime: "inode/directory"; extension: ""
                    size: 0; modified: new Date(0); itemCount: 0; icon: ""; selected: false
                }
                Image { id: probe; objectName: "probe"; source: entry.dragImage; visible: false }
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/TileZoomDragTest.qml"));
        std::unique_ptr<QObject> root(tileComp.create());
        QVERIFY2(root, qPrintable(tileComp.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *entry = window->findChild<QQuickItem *>("entry");
        auto *probe = window->findChild<QQuickItem *>("probe");
        QVERIFY(entry && probe);

        const auto triggerDrag = [&] {
            const int before = root->property("starts").toInt();
            const QPoint startPt = entry->mapToScene(QPointF(160, 80)).toPoint();
            QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, startPt);
            QTest::mouseMove(window, startPt + QPoint(30, 0));
            QTest::mouseMove(window, startPt + QPoint(60, 0));
            QTRY_VERIFY(root->property("starts").toInt() > before);
            QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, startPt + QPoint(60, 0));
        };

        const qreal dpr = window->devicePixelRatio();

        // Zoom 1x on a 320px wide tile: captured image is 128x92 (scaled by DPR) and hotspot is (64, 46).
        QTest::mouseMove(window, QPoint(460, 340));
        QTest::mouseMove(window, entry->mapToScene(QPointF(160, 80)).toPoint());
        QTRY_VERIFY(!entry->property("dragImage").toUrl().isEmpty());
        QTRY_COMPARE(probe->implicitWidth(), qreal(qRound(128.0 * dpr)));
        QTRY_COMPARE(probe->implicitHeight(), qreal(qRound(92.0 * dpr)));
        triggerDrag();
        QCOMPARE(root->property("startedHotSpot").toPointF(), QPointF(64.0, 46.0));

        // Zoom 2x while hovered: drag picture recaptures at 256x184 (scaled by DPR) and hotspot tracks to (128, 92).
        root->setProperty("tileZoom", 2.0);
        QTRY_VERIFY(!entry->property("dragImage").toUrl().isEmpty());
        QTRY_COMPARE(probe->implicitWidth(), qreal(qRound(256.0 * dpr)));
        QTRY_COMPARE(probe->implicitHeight(), qreal(qRound(184.0 * dpr)));
        triggerDrag();
        QCOMPARE(root->property("startedHotSpot").toPointF(), QPointF(128.0, 92.0));

        // 3. Dropping onto a folder FileTile with CopyAction | LinkAction accepts CopyAction.
        QMimeData data;
        data.setUrls({QUrl::fromLocalFile(home.filePath("notes.txt"))});
        const QPointF dropPt = entry->mapToScene(QPointF(160, 80));
        QSignalSpy done(&fileOps, &FileOps::done);
        QDragEnterEvent enter(dropPt, Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &enter);
        QVERIFY(enter.isAccepted());
        QDropEvent drop(dropPt, Qt::CopyAction | Qt::LinkAction, &data, Qt::LeftButton, Qt::NoModifier);
        QGuiApplication::sendEvent(window, &drop);
        QVERIFY(drop.isAccepted());
        QCOMPARE(drop.dropAction(), Qt::CopyAction);
        QVERIFY(done.wait(3000));
        QVERIFY(QFileInfo::exists(home.filePath("target/notes.txt")));
    }

    void translatorWatchesMissingParentDirectoryOnFreshInstall()
    {
        QTemporaryDir dir;
        write(dir.filePath("da.json"), R"({"Open": "Åbn"})");

        // Fresh install: neither .config nor .config/omarchy exists at startup.
        const QString omarchyDir = dir.filePath("home/.config/omarchy");
        const QString languageFile = omarchyDir + "/language";
        Translator translator(languageFile, dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Open").isNull());

        QSignalSpy changed(&translator, &Translator::changed);
        // Create ancestor dirs in stages so the watcher has to advance down the tree.
        QVERIFY(QDir().mkpath(dir.filePath("home/.config")));
        QTest::qWait(150);
        QVERIFY(QDir().mkpath(omarchyDir));
        write(languageFile, "da\n");
        QTRY_COMPARE(translator.language(), QString("da"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Åbn"));
        QVERIFY(changed.count() >= 1);

        // Subsequent updates continue to reload live.
        write(languageFile, "en\n");
        QTRY_COMPARE(translator.language(), QString("en"));
    }

    void fileManager1NormalizesTrailingSlashesAndRoot()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("aaa"));
        QVERIFY(QDir(dir.path()).mkdir("sub"));
        write(dir.filePath("sub/file.txt"), "hi");

        Translator translator;
        Theme theme(dir.filePath("theme"));
        Places places(dir.path());
        Thumbnails thumbnails(dir.filePath("cache"));
        Plugins plugins(QStringLiteral("en"), {});
        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);

        Windows windows(&engine, &plugins);
        FileManager1 fm(&windows);
        const auto closeWindows = qScopeGuard([&] {
            for (QWindow *w : QGuiApplication::topLevelWindows())
                w->close();
            QCoreApplication::processEvents();
        });

        // Cold ShowItems with a trailing slash opens the parent folder and selects "sub"
        // (not "aaa", the first alphabetical entry, and not descending into "sub").
        const QString subUri = QUrl::fromLocalFile(dir.filePath("sub")).toString();
        fm.ShowItems({subUri + "/"}, {});
        Backend *backend = windows.latest();
        QVERIFY(backend);
        QCOMPARE(backend->path(), dir.path());
        QTRY_VERIFY(!backend->folder()->loading());
        auto *window = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
        QVERIFY(window);
        auto *pane = window->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        QTRY_COMPARE(pane->property("current").toMap().value("name").toString(), QString("sub"));

        // Warm ShowItems with multiple trailing slashes selects "sub" in the already-open parent.
        QSignalSpy selectRequested(backend, &Backend::selectRequested);
        fm.ShowItems({subUri + "///"}, {});
        QCOMPARE(backend->path(), dir.path());
        QCOMPARE(selectRequested.count(), 1);
        QCOMPARE(selectRequested.last().at(0).toString(), QString("sub"));

        // ShowFolders strips trailing slashes cleanly.
        fm.ShowFolders({subUri + "/"}, {});
        QCOMPARE(backend->path(), dir.filePath("sub"));

        // Root `/` URI must not be stripped to empty in ShowItems or ShowFolders.
        fm.ShowItems({QStringLiteral("file:///")}, {});
        QCOMPARE(backend->path(), QString("/"));
        QCOMPARE(backend->takeSelection(), QString());

        fm.ShowFolders({QStringLiteral("file:///")}, {});
        QCOMPARE(backend->path(), QString("/"));

        // A failed showFolder preserves pending item selection; a successful
        // showFolder (including root `/`) clears it.
        Backend pending(dir.filePath("sub"));
        pending.showItem(dir.filePath("sub"));
        QCOMPARE(pending.path(), dir.path());
        pending.showFolder(dir.filePath("nonexistent-folder"));
        QCOMPARE(pending.path(), dir.path());
        QCOMPARE(pending.takeSelection(), QString("sub"));

        pending.navigate(dir.filePath("sub"));
        pending.showItem(dir.filePath("sub"));
        QCOMPARE(pending.path(), dir.path());
        pending.showFolder(QStringLiteral("/"));
        QCOMPARE(pending.path(), QString("/"));
        QCOMPARE(pending.takeSelection(), QString());

        // Cold ShowItems for root `/` opens `/` directly without an empty-path error.
        window->close();
        QTRY_VERIFY(windows.latest() == nullptr);
        fm.ShowItems({QStringLiteral("file:///")}, {});
        QVERIFY(windows.latest());
        QCOMPARE(windows.latest()->path(), QString("/"));
    }

    void kineticScrollNestedScrollEndReachesOuterFlickable()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import Folio 1.0
            Window {
                width: 300; height: 200; visible: true
                Flickable {
                    id: outer
                    objectName: "outer"
                    anchors.fill: parent
                    contentWidth: 2000
                    contentHeight: height
                    boundsBehavior: Flickable.StopAtBounds
                    flickDeceleration: 1800
                    maximumFlickVelocity: 5000
                    KineticScroll { target: outer; horizontal: true }
                    Flickable {
                        id: inner
                        objectName: "inner"
                        width: 2000; height: parent.height
                        contentWidth: width
                        contentHeight: 2000
                        boundsBehavior: Flickable.StopAtBounds
                        flickDeceleration: 1800
                        maximumFlickVelocity: 5000
                        KineticScroll { target: inner }
                    }
                }
            }
        )", QUrl("file:///NestedKineticScrollTest.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY(root);
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *outer = window->findChild<QQuickItem *>("outer");
        auto *inner = window->findChild<QQuickItem *>("inner");
        QVERIFY(outer && inner);

        const QPointF center(150, 100);
        const QPointingDevice *pad = QPointingDevice::primaryPointingDevice();
        const auto sendWheel = [&](QPoint pixelDelta, QPoint angleDelta, Qt::ScrollPhase phase, quint64 ts) {
            QWheelEvent ev(center, window->mapToGlobal(center), pixelDelta, angleDelta,
                           Qt::NoButton, Qt::NoModifier, phase, false, Qt::MouseEventNotSynthesized, pad);
            ev.setTimestamp(ts);
            QCoreApplication::sendEvent(window, &ev);
        };

        // 1) Interleaved/diagonal gesture where both inner (vertical) and outer (horizontal)
        // collect velocity: inner flicking on ScrollEnd must not swallow ScrollEnd from outer.
        outer->setProperty("contentX", 500);
        inner->setProperty("contentY", 500);
        sendWheel(QPoint(-30, 0), QPoint(-30, 0), Qt::ScrollBegin, 100);
        sendWheel(QPoint(0, -30), QPoint(0, -30), Qt::ScrollUpdate, 110);
        sendWheel(QPoint(-30, 0), QPoint(-30, 0), Qt::ScrollUpdate, 120);
        sendWheel(QPoint(0, -30), QPoint(0, -30), Qt::ScrollUpdate, 130);
        sendWheel(QPoint(-30, 0), QPoint(-30, 0), Qt::ScrollUpdate, 140);
        const qreal beforeOuterX = outer->property("contentX").toReal();
        const qreal beforeInnerY = inner->property("contentY").toReal();
        sendWheel(QPoint(0, 0), QPoint(0, 0), Qt::ScrollEnd, 148);
        QTRY_VERIFY(inner->property("contentY").toReal() > beforeInnerY + 50);
        QTRY_VERIFY(outer->property("contentX").toReal() > beforeOuterX + 50);

        // 2) Slow vertical jitter on inner (below flick threshold) + fast horizontal swipe on outer:
        // ScrollEnd must still reach outer so outer coasts.
        QMetaObject::invokeMethod(outer, "cancelFlick");
        QMetaObject::invokeMethod(inner, "cancelFlick");
        outer->setProperty("contentX", 500);
        inner->setProperty("contentY", 500);
        sendWheel(QPoint(-30, 0), QPoint(-30, 0), Qt::ScrollBegin, 300);
        sendWheel(QPoint(0, -1), QPoint(0, -1), Qt::ScrollUpdate, 310);
        sendWheel(QPoint(-30, 0), QPoint(-30, 0), Qt::ScrollUpdate, 320);
        sendWheel(QPoint(-30, 0), QPoint(-30, 0), Qt::ScrollUpdate, 336);
        const qreal beforeOuterX2 = outer->property("contentX").toReal();
        sendWheel(QPoint(0, 0), QPoint(0, 0), Qt::ScrollEnd, 344);
        QTRY_VERIFY(outer->property("contentX").toReal() > beforeOuterX2 + 50);

        // 3) Nested vertical-in-vertical when inner is already at its bottom edge:
        // ScrollEnd must not trigger a no-op flick on inner or swallow ScrollEnd from outer.
        QQmlComponent nestedVertical(&engine);
        nestedVertical.setData(R"(
            import QtQuick
            import Folio 1.0
            Window {
                width: 300; height: 200; visible: true
                Flickable {
                    id: outerV
                    objectName: "outerV"
                    anchors.fill: parent
                    contentWidth: width
                    contentHeight: 2000
                    boundsBehavior: Flickable.StopAtBounds
                    flickDeceleration: 1800
                    maximumFlickVelocity: 5000
                    KineticScroll { target: outerV }
                    Flickable {
                        id: innerV
                        objectName: "innerV"
                        y: 500
                        width: parent.width; height: 200
                        contentWidth: width
                        contentHeight: 600
                        boundsBehavior: Flickable.StopAtBounds
                        flickDeceleration: 1800
                        maximumFlickVelocity: 5000
                        KineticScroll { target: innerV }
                    }
                }
            }
        )", QUrl("file:///NestedVerticalKineticScrollTest.qml"));
        QVERIFY2(nestedVertical.isReady(), qPrintable(nestedVertical.errorString()));
        std::unique_ptr<QObject> vRoot(nestedVertical.create());
        QVERIFY(vRoot);
        auto *vWindow = qobject_cast<QQuickWindow *>(vRoot.get());
        QVERIFY(vWindow);
        QVERIFY(QTest::qWaitForWindowExposed(vWindow));
        auto *outerV = vWindow->findChild<QQuickItem *>("outerV");
        auto *innerV = vWindow->findChild<QQuickItem *>("innerV");
        QVERIFY(outerV && innerV);
        outerV->setProperty("contentY", 500);
        innerV->setProperty("contentY", 400); // at bottom edge (600 - 200)
        const auto sendVWheel = [&](QPoint pixelDelta, Qt::ScrollPhase phase, quint64 ts) {
            QWheelEvent ev(center, vWindow->mapToGlobal(center), pixelDelta, pixelDelta,
                           Qt::NoButton, Qt::NoModifier, phase, false, Qt::MouseEventNotSynthesized, pad);
            ev.setTimestamp(ts);
            QCoreApplication::sendEvent(vWindow, &ev);
        };
        sendVWheel(QPoint(0, -30), Qt::ScrollBegin, 500);
        sendVWheel(QPoint(0, -30), Qt::ScrollUpdate, 516);
        sendVWheel(QPoint(0, -30), Qt::ScrollUpdate, 532);
        const qreal beforeOuterV = outerV->property("contentY").toReal();
        sendVWheel(QPoint(0, 0), Qt::ScrollEnd, 540);
        QTRY_VERIFY(outerV->property("contentY").toReal() > beforeOuterV + 50);
    }

    void viewButtonsCycleViewAndShortcuts()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("zdir"));
        write(dir.filePath("alpha.txt"), "hello world");
        write(dir.filePath("beta.log"), "log entry");
        write(dir.filePath(".secret.txt"), "hidden");

        MainFixture f(dir.path(), dir.path(), QStringLiteral("columns"), QSize(1200, 680), 3);
        QVERIFY(f.ready);

        QQuickItem *buttons = findViewButtons(f.sidebar);
        QVERIFY(buttons);
        QQuickItem *helpBtn = findChildProp(buttons, "text", QStringLiteral("Keyboard shortcuts"));
        QQuickItem *filterBtn = findChildProp(buttons, "glyph", QStringLiteral("filter"));
        QQuickItem *viewBtn = findViewButton(buttons);
        QQuickItem *sortBtn = findSortButton(buttons);
        QVERIFY(helpBtn && filterBtn && viewBtn && sortBtn);

        // Initial state: help visible (!chooser), filter hidden (!chooser), columns view, sort lazy.
        QVERIFY(helpBtn->isVisible());
        QVERIFY(!filterBtn->isVisible());
        QCOMPARE(f.pane->property("viewMode").toString(), QStringLiteral("columns"));
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("columns"));
        QCOMPARE(viewBtn->property("text").toString(), QStringLiteral("Show as list"));
        QCOMPARE(sortBtn->property("glyph").toString(), QStringLiteral("sort-name"));
        QCOMPARE(sortBtn->property("text").toString(), QStringLiteral("Sorted by name"));
        QVERIFY(!sortBtn->property("active").toBool());
        QQuickItem *sortLoader = findSortMenuLoader(buttons);
        QVERIFY(sortLoader);
        QVERIFY(!sortLoader->property("active").toBool());

        // Select a file in columns view so the preview/details column appears.
        const int alphaRow = f.backend->folder()->indexOf(QStringLiteral("alpha.txt"));
        QVERIFY(alphaRow >= 0);
        QMetaObject::invokeMethod(f.backend, "selectRequested", Q_ARG(QString, QStringLiteral("alpha.txt")));
        QTRY_VERIFY(f.pane->property("details").value<QObject *>() != nullptr);

        // 1. Clicking the view button cycles columns -> list -> grid -> columns,
        //    updating glyph, tooltip text, and columns preview pane availability.
        clickItem(f.window, viewBtn);
        QTRY_COMPARE(f.pane->property("viewMode").toString(), QStringLiteral("list"));
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("list"));
        QCOMPARE(viewBtn->property("text").toString(), QStringLiteral("Show as grid"));
        QTRY_VERIFY(f.pane->property("details").value<QObject *>() == nullptr);

        clickItem(f.window, viewBtn);
        QTRY_COMPARE(f.pane->property("viewMode").toString(), QStringLiteral("grid"));
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("grid"));
        QCOMPARE(viewBtn->property("text").toString(), QStringLiteral("Show as columns"));
        QVERIFY(f.pane->property("details").value<QObject *>() == nullptr);

        clickItem(f.window, viewBtn);
        QTRY_COMPARE(f.pane->property("viewMode").toString(), QStringLiteral("columns"));
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("columns"));
        QCOMPARE(viewBtn->property("text").toString(), QStringLiteral("Show as list"));
        QTRY_VERIFY(f.pane->property("details").value<QObject *>() != nullptr);

        // 2. Keyboard shortcuts Ctrl+1 / Ctrl+2 / Ctrl+3 update viewMode and ViewButtons.
        QTest::keyClick(f.window, Qt::Key_2, Qt::ControlModifier);
        QTRY_COMPARE(f.pane->property("viewMode").toString(), QStringLiteral("list"));
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("list"));

        QTest::keyClick(f.window, Qt::Key_3, Qt::ControlModifier);
        QTRY_COMPARE(f.pane->property("viewMode").toString(), QStringLiteral("grid"));
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("grid"));

        QTest::keyClick(f.window, Qt::Key_1, Qt::ControlModifier);
        QTRY_COMPARE(f.pane->property("viewMode").toString(), QStringLiteral("columns"));
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("columns"));

        // Ctrl+2 still works while editing the path bar (viewKeys: active && !modalOpen).
        QTest::keyClick(f.window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(f.pane->property("editingPath").toBool());
        QTest::keyClick(f.window, Qt::Key_2, Qt::ControlModifier);
        QTRY_COMPARE(f.pane->property("viewMode").toString(), QStringLiteral("list"));
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("list"));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.pane->property("editingPath").toBool());

        // 3. Ctrl+H toggles hidden files cleanly alongside ViewButtons.
        QVERIFY(!f.backend->folder()->showHidden());
        QTest::keyClick(f.window, Qt::Key_H, Qt::ControlModifier);
        QTRY_VERIFY(f.backend->folder()->showHidden());
        QTRY_COMPARE(f.backend->folder()->count(), 4);
        QTest::keyClick(f.window, Qt::Key_H, Qt::ControlModifier);
        QTRY_VERIFY(!f.backend->folder()->showHidden());
        QTRY_COMPARE(f.backend->folder()->count(), 3);

        // 4. Help button (?) toggles helpVisible and restores pane focus on dismiss.
        QVERIFY(!f.window->property("helpVisible").toBool());
        clickItem(f.window, helpBtn);
        QTRY_VERIFY(f.window->property("helpVisible").toBool());
        QVERIFY(!f.pane->property("viewKeys").toBool());
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!f.window->property("helpVisible").toBool());
        QTRY_VERIFY(f.pane->hasActiveFocus());
        QTRY_VERIFY(f.pane->property("fileKeys").toBool());
    }

    void viewButtonsSortMenuAndKeyboardOrdering()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("zdir"));

        const QString alphaPath = dir.filePath("alpha.txt");
        const QString betaPath = dir.filePath("beta.png");
        const QString gammaPath = dir.filePath("gamma.txt");
        write(alphaPath, QByteArray(10, 'a'));
        QImage img(24, 24, QImage::Format_RGB32);
        img.fill(Qt::red);
        QVERIFY(img.save(betaPath, "PNG"));
        // Pad gamma.txt to be strictly larger than beta.png so Size order is unambiguous.
        const qint64 betaSize = QFileInfo(betaPath).size();
        write(gammaPath, QByteArray(betaSize + 512, 'g'));

        const auto setMtime = [](const QString &path, const QDateTime &dt) {
            QFile file(path);
            QVERIFY(file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly));
            QVERIFY(file.setFileTime(dt, QFileDevice::FileModificationTime));
        };
        const QDateTime base(QDate(2025, 1, 10), QTime(12, 0, 0), QTimeZone::utc());
        setMtime(alphaPath, base);
        setMtime(gammaPath, base.addSecs(3600));
        setMtime(betaPath, base.addSecs(7200));

        MainFixture f(dir.path(), dir.path(), QStringLiteral("list"), QSize(1000, 640), 4);
        QVERIFY(f.ready);

        const auto folderNames = [&] {
            QStringList out;
            FolderModel *m = f.backend->folder();
            for (int i = 0; i < m->count(); ++i)
                out << m->get(i).value("name").toString();
            return out;
        };

        QQuickItem *buttons = findViewButtons(f.sidebar);
        QVERIFY(buttons);
        QQuickItem *sortBtn = findSortButton(buttons);
        QQuickItem *sortLoader = findSortMenuLoader(buttons);
        QVERIFY(sortBtn && sortLoader);
        QVERIFY(!sortLoader->property("active").toBool());

        // 1. Opening SortMenu lazily populates all 5 sort orders and checks the active one.
        clickItem(f.window, sortBtn);
        QTRY_VERIFY(sortLoader->property("active").toBool());
        QObject *sortMenu = sortLoader->property("item").value<QObject *>();
        QVERIFY(sortMenu);
        QTRY_VERIFY(sortMenu->property("visible").toBool());
        QVERIFY(sortBtn->property("active").toBool());
        QCOMPARE(sortMenu->property("count").toInt(), 5);

        const QStringList expectedLabels{"Name", "Kind", "Newest", "Oldest", "Size"};
        for (int i = 0; i < expectedLabels.size(); ++i) {
            QQuickItem *entry = menuItemAt(sortMenu, i);
            QVERIFY(entry);
            QCOMPARE(entry->property("text").toString(), expectedLabels.at(i));
            QCOMPARE(entry->property("checked").toBool(), i == 0);
        }

        // First open positions SortMenu cleanly above sortButton (never overlapping it).
        auto *firstBg = sortMenu->property("background").value<QQuickItem *>();
        QVERIFY(firstBg);
        QVERIFY2(firstBg->mapToScene(QPointF(0, firstBg->height())).y() <= sortBtn->mapToScene(QPointF(0, 0)).y() + 1,
                 qPrintable(QString("First-open SortMenu bottom %1 overlapped sortButton top %2")
                                .arg(firstBg->mapToScene(QPointF(0, firstBg->height())).y())
                                .arg(sortBtn->mapToScene(QPointF(0, 0)).y())));

        // Second click on sortButton closes SortMenu without changing sortMode.
        clickItem(f.window, sortBtn);
        QTRY_VERIFY(!sortMenu->property("visible").toBool());
        QVERIFY(!sortBtn->property("active").toBool());
        QCOMPARE(f.backend->folder()->sortMode(), QStringLiteral("name"));

        const auto chooseFromMenu = [&](int index, const QString &expectedMode,
                                        const QString &expectedGlyph, const QString &expectedTip) {
            clickItem(f.window, sortBtn);
            clickMenuItem(f.window, sortMenu, index);
            QTRY_VERIFY(!sortMenu->property("visible").toBool());
            QTRY_COMPARE(f.backend->folder()->sortMode(), expectedMode);
            QCOMPARE(sortBtn->property("glyph").toString(), expectedGlyph);
            QCOMPARE(sortBtn->property("text").toString(), expectedTip);
        };

        // 2. Selecting each sort order updates sortMode, button glyph/tip, checked state,
        //    and reorders files while keeping folders first (zdir stays at index 0).
        chooseFromMenu(4, QStringLiteral("size"), QStringLiteral("sort-size"), QStringLiteral("Biggest first"));
        QTRY_COMPARE(folderNames(), (QStringList{"zdir", "gamma.txt", "beta.png", "alpha.txt"}));

        // Re-open to verify active checked indicator moved to Size.
        clickItem(f.window, sortBtn);
        QTRY_VERIFY(sortMenu->property("visible").toBool());
        QQuickItem *nameItem = menuItemAt(sortMenu, 0);
        QQuickItem *sizeItem = menuItemAt(sortMenu, 4);
        QVERIFY(nameItem && sizeItem);
        QVERIFY(!nameItem->property("checked").toBool());
        QVERIFY(sizeItem->property("checked").toBool());
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!sortMenu->property("visible").toBool());

        chooseFromMenu(2, QStringLiteral("modified"), QStringLiteral("sort-newest"), QStringLiteral("Newest first"));
        QTRY_COMPARE(folderNames(), (QStringList{"zdir", "beta.png", "gamma.txt", "alpha.txt"}));

        chooseFromMenu(3, QStringLiteral("oldest"), QStringLiteral("sort-oldest"), QStringLiteral("Oldest first"));
        QTRY_COMPARE(folderNames(), (QStringList{"zdir", "alpha.txt", "gamma.txt", "beta.png"}));

        chooseFromMenu(1, QStringLiteral("kind"), QStringLiteral("sort-kind"), QStringLiteral("Sorted by kind"));
        QTRY_COMPARE(folderNames(), (QStringList{"zdir", "beta.png", "alpha.txt", "gamma.txt"}));

        chooseFromMenu(0, QStringLiteral("name"), QStringLiteral("sort-name"), QStringLiteral("Sorted by name"));
        QTRY_COMPARE(folderNames(), (QStringList{"zdir", "alpha.txt", "beta.png", "gamma.txt"}));

        // 3. Keyboard sort stepping: S steps forward, Shift+S steps backward.
        QMetaObject::invokeMethod(f.pane, "focusView");
        QTRY_VERIFY(f.pane->property("keys").toBool());
        const QList<QPair<QString, QString>> cycle{
            {QStringLiteral("kind"), QStringLiteral("sort-kind")},
            {QStringLiteral("modified"), QStringLiteral("sort-newest")},
            {QStringLiteral("oldest"), QStringLiteral("sort-oldest")},
            {QStringLiteral("size"), QStringLiteral("sort-size")},
            {QStringLiteral("name"), QStringLiteral("sort-name")},
        };
        for (const auto &[mode, glyph] : cycle) {
            QTest::keyClick(f.window, Qt::Key_S);
            QTRY_COMPARE(f.backend->folder()->sortMode(), mode);
            QCOMPARE(sortBtn->property("glyph").toString(), glyph);
        }
        QTest::keyClick(f.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_COMPARE(f.backend->folder()->sortMode(), QStringLiteral("size"));
        QCOMPARE(sortBtn->property("glyph").toString(), QStringLiteral("sort-size"));

        // 4. Opening SortMenu while editing the path (Ctrl+L) dismisses path editing first
        //    so PathBar's focus-loss handler cannot steal focus out from under the menu.
        QTest::keyClick(f.window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(f.pane->property("editingPath").toBool());
        clickItem(f.window, sortBtn);
        QTRY_VERIFY(!f.pane->property("editingPath").toBool());
        QTRY_VERIFY(sortMenu->property("visible").toBool());
        QVERIFY(sortBtn->property("active").toBool());

        // Keyboard navigation inside SortMenu (Down + Return) selects an entry cleanly.
        QTest::keyClick(f.window, Qt::Key_Down);
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_VERIFY(!sortMenu->property("visible").toBool());
        QTRY_COMPARE(f.backend->folder()->sortMode(), QStringLiteral("name"));

        // 5. RTL positioning: openMenu anchors the menu above the button aligned to its right edge.
        const Qt::LayoutDirection savedDir = QGuiApplication::layoutDirection();
        const auto restoreDir = qScopeGuard([savedDir] { QGuiApplication::setLayoutDirection(savedDir); });
        QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        QTRY_VERIFY(f.window->property("contentItem").value<QQuickItem *>() != nullptr);
        QTRY_VERIFY(f.sidebar->mapToScene(QPointF(0, 0)).x() > f.window->width() / 2);

        clickItem(f.window, sortBtn);
        QTRY_VERIFY(sortMenu->property("visible").toBool());
        auto *menuBg = sortMenu->property("background").value<QQuickItem *>();
        QVERIFY(menuBg);
        const QPointF btnTopLeft = sortBtn->mapToScene(QPointF(0, 0));
        const qreal btnRight = btnTopLeft.x() + sortBtn->width();
        const QPointF menuTopLeft = menuBg->mapToScene(QPointF(0, 0));
        const qreal menuRight = menuTopLeft.x() + menuBg->width();
        QVERIFY2(menuTopLeft.y() + menuBg->height() <= btnTopLeft.y() + 2,
                 qPrintable(QString("RTL SortMenu bottom %1 not above button top %2")
                                .arg(menuTopLeft.y() + menuBg->height()).arg(btnTopLeft.y())));
        QVERIFY2(qAbs(menuRight - btnRight) <= 4.0,
                 qPrintable(QString("RTL SortMenu right %1 not aligned with button right %2")
                                .arg(menuRight).arg(btnRight)));
        QVERIFY2(menuTopLeft.x() >= 0 && menuRight <= f.window->width() + 2,
                 qPrintable(QString("RTL SortMenu [%1, %2] outside window width %3")
                                .arg(menuTopLeft.x()).arg(menuRight).arg(f.window->width())));
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_VERIFY(!sortMenu->property("visible").toBool());
    }

    void viewButtonsSplitPaneAndSearchInteraction()
    {
        QTemporaryDir home, dir;
        write(dir.filePath("doc_a_small.txt"), QByteArray(10, 's'));
        write(dir.filePath("doc_z_big.txt"), QByteArray(400, 'b'));
        write(dir.filePath("other.txt"), QByteArray(50, 'o'));

        SplitFixture f(home.path(), dir.path(), QStringLiteral("columns"), QSize(1280, 680), 3, 400);
        QVERIFY(f.ready);

        QQuickItem *buttons = findViewButtons(f.sidebar);
        QVERIFY(buttons);
        QTRY_VERIFY(buttons->mapToScene(QPointF(0, buttons->height())).y() <= f.window->height());
        QQuickItem *viewBtn = findViewButton(buttons);
        QQuickItem *sortBtn = findSortButton(buttons);
        QQuickItem *sortLoader = findSortMenuLoader(buttons);
        QVERIFY(viewBtn && sortBtn && sortLoader);

        // 1. Focus leftPane: ViewButtons controls ONLY leftPane, leaving rightPane untouched.
        QMetaObject::invokeMethod(f.leftPane, "focusView");
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.leftPane);
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("columns"));
        QCOMPARE(sortBtn->property("glyph").toString(), QStringLiteral("sort-name"));

        clickItem(f.window, viewBtn);
        QTRY_COMPARE(f.leftPane->property("viewMode").toString(), QStringLiteral("list"));
        QCOMPARE(f.rightPane->property("viewMode").toString(), QStringLiteral("columns"));

        clickItem(f.window, sortBtn);
        QTRY_VERIFY(sortLoader->property("active").toBool());
        QObject *sortMenu = sortLoader->property("item").value<QObject *>();
        QVERIFY(sortMenu);
        clickMenuItem(f.window, sortMenu, 4); // Size
        QTRY_VERIFY(!sortMenu->property("visible").toBool());
        QTRY_COMPARE(f.leftBackend->folder()->sortMode(), QStringLiteral("size"));
        QCOMPARE(f.rightBackend->folder()->sortMode(), QStringLiteral("name"));
        QCOMPARE(sortBtn->property("glyph").toString(), QStringLiteral("sort-size"));

        // 2. Focus rightPane: ViewButtons immediately reflects rightPane and controls ONLY rightPane.
        QMetaObject::invokeMethod(f.rightPane, "focusView");
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.rightPane);
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("columns"));
        QCOMPARE(sortBtn->property("glyph").toString(), QStringLiteral("sort-name"));

        clickItem(f.window, viewBtn);
        QTRY_COMPARE(f.rightPane->property("viewMode").toString(), QStringLiteral("list"));
        clickItem(f.window, viewBtn);
        QTRY_COMPARE(f.rightPane->property("viewMode").toString(), QStringLiteral("grid"));
        QCOMPARE(f.leftPane->property("viewMode").toString(), QStringLiteral("list"));

        clickItem(f.window, sortBtn);
        QTRY_VERIFY(sortMenu->property("visible").toBool());
        QQuickItem *rightNameItem = menuItemAt(sortMenu, 0);
        QQuickItem *rightSizeItem = menuItemAt(sortMenu, 4);
        QVERIFY(rightNameItem && rightSizeItem);
        QVERIFY(rightNameItem->property("checked").toBool());
        QVERIFY(!rightSizeItem->property("checked").toBool());
        clickMenuItem(f.window, sortMenu, 2); // Newest
        QTRY_VERIFY(!sortMenu->property("visible").toBool());
        QTRY_COMPARE(f.rightBackend->folder()->sortMode(), QStringLiteral("modified"));
        QCOMPARE(f.leftBackend->folder()->sortMode(), QStringLiteral("size"));

        // Switching back to leftPane reflects leftPane's list + size state again.
        QMetaObject::invokeMethod(f.leftPane, "focusView");
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.leftPane);
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("list"));
        QCOMPARE(sortBtn->property("glyph").toString(), QStringLiteral("sort-size"));

        // 3. Closing the active right split pane (Ctrl+W) rebinds ViewButtons cleanly to leftPane.
        QMetaObject::invokeMethod(f.rightPane, "focusView");
        QTRY_COMPARE(f.window->property("activePane").value<QQuickItem *>(), f.rightPane);
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("grid"));
        QCOMPARE(sortBtn->property("glyph").toString(), QStringLiteral("sort-newest"));
        QTest::keyClick(f.window, Qt::Key_W, Qt::ControlModifier);
        QTRY_VERIFY(!f.window->property("split").toBool());
        QCOMPARE(f.window->property("activePane").value<QQuickItem *>(), f.leftPane);
        QCOMPARE(viewBtn->property("glyph").toString(), QStringLiteral("list"));
        QCOMPARE(sortBtn->property("glyph").toString(), QStringLiteral("sort-size"));

        // 4. Cross-PR flow: Search bar (/) + ViewButtons view switch + SortMenu sort order.
        QMetaObject::invokeMethod(f.leftPane, "focusView");
        QTRY_VERIFY(f.leftPane->property("paneKeys").toBool());
        QTest::keyClick(f.window, Qt::Key_Slash);
        QTRY_VERIFY(f.window->activeFocusItem() != nullptr && f.leftPane->property("typing").toBool());
        for (const char ch : QByteArray("doc"))
            QTest::keyClick(f.window, ch);
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_COMPARE(f.leftBackend->folder()->query(), QStringLiteral("doc"));
        QTRY_VERIFY(f.leftBackend->folder()->count() == 2
                    && f.leftBackend->folder()->get(0).value("name").toString() == QStringLiteral("doc_z_big.txt")
                    && f.leftBackend->folder()->get(1).value("name").toString() == QStringLiteral("doc_a_small.txt"));

        // Switching view mode and sort order via ViewButtons preserves active search results
        // and flips their order from Size (doc_z_big, doc_a_small) to Name (doc_a_small, doc_z_big).
        clickItem(f.window, viewBtn);
        QTRY_COMPARE(f.leftPane->property("viewMode").toString(), QStringLiteral("grid"));
        QCOMPARE(f.leftBackend->folder()->query(), QStringLiteral("doc"));
        QCOMPARE(f.leftBackend->folder()->count(), 2);

        clickItem(f.window, sortBtn);
        clickMenuItem(f.window, sortMenu, 0); // Name
        QTRY_VERIFY(!sortMenu->property("visible").toBool());
        QTRY_COMPARE(f.leftBackend->folder()->sortMode(), QStringLiteral("name"));
        QCOMPARE(f.leftBackend->folder()->query(), QStringLiteral("doc"));
        QTRY_VERIFY(f.leftBackend->folder()->count() == 2
                    && f.leftBackend->folder()->get(0).value("name").toString() == QStringLiteral("doc_a_small.txt")
                    && f.leftBackend->folder()->get(1).value("name").toString() == QStringLiteral("doc_z_big.txt"));

        // Escape clears the search while preserving the chosen view mode and sort order.
        QMetaObject::invokeMethod(f.leftPane, "focusView");
        QTRY_VERIFY(f.leftPane->property("keys").toBool());
        QTest::keyClick(f.window, Qt::Key_Escape);
        QTRY_COMPARE(f.leftBackend->folder()->query(), QString());
        QTRY_COMPARE(f.leftBackend->folder()->count(), 3);
        QCOMPARE(f.leftPane->property("viewMode").toString(), QStringLiteral("grid"));
        QCOMPARE(f.leftBackend->folder()->sortMode(), QStringLiteral("name"));

        // 5. Tab navigation moves between sidebar and pane, skipping ViewButtons (Qt.NoFocus).
        QTest::keyClick(f.window, Qt::Key_Tab);
        QTRY_VERIFY(f.sidebar->hasActiveFocus());
        QVERIFY(!viewBtn->hasActiveFocus() && !sortBtn->hasActiveFocus());
        QTest::keyClick(f.window, Qt::Key_Tab);
        QTRY_VERIFY(f.leftPane->hasActiveFocus());
        QVERIFY(!f.sidebar->hasActiveFocus());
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

private:
    static void closeAndFlush(QQuickWindow *window)
    {
        if (!window)
            return;
        QPointer<QQuickWindow> guard(window);
        window->close();
        QTRY_VERIFY(!guard);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    static QQuickItem *findVisibleItem(QQuickItem *root, const std::function<bool(QQuickItem *)> &match)
    {
        if (!root || !root->isVisible())
            return nullptr;
        if (match(root))
            return root;
        for (QQuickItem *child : root->childItems())
            if (QQuickItem *found = findVisibleItem(child, match))
                return found;
        return nullptr;
    }

    static QQuickItem *findViewButtons(QQuickItem *sidebar)
    {
        return findVisibleItem(sidebar, [](QQuickItem *item) {
            return item->metaObject()->indexOfProperty("buttonSize") >= 0;
        });
    }

    static QQuickItem *findViewButton(QQuickItem *buttons)
    {
        for (QQuickItem *child : buttons->findChildren<QQuickItem *>()) {
            const QString glyph = child->property("glyph").toString();
            if (glyph == QLatin1String("columns") || glyph == QLatin1String("list") || glyph == QLatin1String("grid"))
                return child;
        }
        return nullptr;
    }

    static QQuickItem *findSortButton(QQuickItem *buttons)
    {
        for (QQuickItem *child : buttons->findChildren<QQuickItem *>()) {
            if (child->property("glyph").toString().startsWith(QLatin1String("sort-")))
                return child;
        }
        return nullptr;
    }

    static QQuickItem *findSortMenuLoader(QQuickItem *buttons)
    {
        for (QQuickItem *child : buttons->findChildren<QQuickItem *>()) {
            if (child->property("source").toUrl().toString().endsWith(QLatin1String("SortMenu.qml")))
                return child;
        }
        return nullptr;
    }

    static QQuickItem *menuItemAt(QObject *menu, int index)
    {
        QQuickItem *entry = nullptr;
        QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem *, entry), Q_ARG(int, index));
        return entry;
    }

    static void clickItem(QQuickWindow *window, QQuickItem *item)
    {
        QVERIFY(window && item);
        QTRY_VERIFY(item->isVisible() && item->width() > 0 && item->height() > 0);
        QPointF center;
        QTRY_VERIFY(([&] {
            center = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
            return center.x() >= 0 && center.x() <= window->width()
                   && center.y() >= 0 && center.y() <= window->height();
        }()));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, center.toPoint());
    }

    static void clickMenuItem(QQuickWindow *window, QObject *menu, int index)
    {
        QVERIFY(window && menu);
        QTRY_VERIFY(menu->property("opened").toBool());
        QQuickItem *entry = menuItemAt(menu, index);
        QVERIFY(entry);
        auto *bg = menu->property("background").value<QQuickItem *>();
        QVERIFY(bg);
        QPointF center;
        QTRY_VERIFY(([&] {
            if (!entry->isVisible() || entry->width() <= 0 || entry->height() <= 0)
                return false;
            if (index > 0 && entry->y() <= 0)
                return false;
            center = entry->mapToScene(QPointF(entry->width() / 2, entry->height() / 2));
            const QRectF bgRect(bg->mapToScene(QPointF(0, 0)), QSizeF(bg->width(), bg->height()));
            if (!bgRect.contains(center) || center.x() < 0 || center.x() > window->width()
                || center.y() < 0 || center.y() > window->height())
                return false;
            QTest::mouseMove(window, center.toPoint());
            return entry->property("hovered").toBool();
        }()));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, center.toPoint());
    }

    struct MainFixture {
        QTemporaryDir support;
        Translator translator;
        Theme theme;
        Places places;
        Thumbnails thumbnails;
        Plugins plugins{QStringLiteral("en"), {}};
        QQmlEngine engine;
        std::unique_ptr<Windows> windows;
        QQuickWindow *window = nullptr;
        QQuickItem *pane = nullptr;
        QQuickItem *sidebar = nullptr;
        Backend *backend = nullptr;
        bool ready = false;

        MainFixture(const QString &homeDir, const QString &startDir, const QString &viewMode,
                    const QSize &size, int expectedCount)
            : theme(support.filePath("theme")), places(homeDir), thumbnails(support.filePath("cache"))
        {
            engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
            engine.addImageProvider("plugin-icon", new PluginIconProvider);
            engine.rootContext()->setContextProperty("translator", &translator);
            engine.rootContext()->setContextProperty("theme", &theme);
            engine.rootContext()->setContextProperty("places", &places);
            engine.rootContext()->setContextProperty("plugins", &plugins);
            windows = std::make_unique<Windows>(&engine, &plugins);
            backend = windows->open(startDir);
            if (!backend || !QTest::qWaitFor([&] { return backend->folder()->count() == expectedCount; }))
                return;
            window = qobject_cast<QQuickWindow *>(windows->findChildren<QQuickWindow *>().isEmpty()
                                                  ? QGuiApplication::topLevelWindows().last()
                                                  : windows->findChildren<QQuickWindow *>().first());
            if (!window)
                return;
            window->setProperty("viewMode", viewMode);
            window->setProperty("settled", true);
            window->resize(size);
            window->show();
            window->requestActivate();
            if (!QTest::qWaitForWindowExposed(window) || !QTest::qWaitForWindowFocused(window))
                return;
            pane = window->property("activePane").value<QQuickItem *>();
            sidebar = findVisibleItem(window->contentItem(), [](QQuickItem *item) {
                return item->metaObject()->indexOfMethod("focusSidebar()") >= 0;
            });
            if (!pane || !sidebar)
                return;
            ready = QTest::qWaitFor([&] {
                QQuickItem *btns = findViewButtons(sidebar);
                return btns && btns->mapToScene(QPointF(0, btns->height())).y() <= window->height();
            });
        }

        ~MainFixture()
        {
            if (window) {
                window->setProperty("viewMode", QStringLiteral("columns"));
                window->close();
                QCoreApplication::processEvents();
            }
        }
    };

    struct SplitFixture {
        QTemporaryDir config;
        Translator translator;
        Theme theme;
        Places places;
        Thumbnails thumbnails;
        Plugins plugins;
        QQmlEngine engine;
        std::unique_ptr<Windows> windows;
        QPointer<QQuickWindow> window;
        QQuickItem *leftPane = nullptr;
        QQuickItem *rightPane = nullptr;
        QQuickItem *sidebar = nullptr;
        Backend *leftBackend = nullptr;
        Backend *rightBackend = nullptr;
        bool ready = false;

        SplitFixture(const QString &homeDir, const QString &startDir, const QString &viewMode,
                     const QSize &size, int expectedCount, int minRightWidth)
            : translator(config.filePath("language"), config.path()),
              theme(config.filePath("theme")),
              places(homeDir),
              thumbnails(config.filePath("cache")),
              plugins(QStringLiteral("en"), {}, config.filePath("folio.conf"))
        {
            engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
            engine.addImageProvider("plugin-icon", new PluginIconProvider);
            engine.rootContext()->setContextProperty("translator", &translator);
            engine.rootContext()->setContextProperty("theme", &theme);
            engine.rootContext()->setContextProperty("places", &places);
            engine.rootContext()->setContextProperty("plugins", &plugins);
            windows = std::make_unique<Windows>(&engine, &plugins);
            leftBackend = windows->open(startDir);
            if (!leftBackend || !QTest::qWaitFor([&] { return leftBackend->folder()->count() == expectedCount; }))
                return;
            window = qobject_cast<QQuickWindow *>(windows->findChildren<QQuickWindow *>().isEmpty()
                                                  ? QGuiApplication::topLevelWindows().last()
                                                  : windows->findChildren<QQuickWindow *>().first());
            if (!window)
                return;
            window->setProperty("viewMode", viewMode);
            window->setProperty("settled", true);
            window->resize(size);
            window->show();
            window->requestActivate();
            if (!QTest::qWaitForWindowExposed(window) || !QTest::qWaitForWindowFocused(window))
                return;
            leftPane = window->property("activePane").value<QQuickItem *>();
            if (!leftPane)
                return;
            QMetaObject::invokeMethod(window, "openSplit");
            rightPane = window->property("rightPane").value<QQuickItem *>();
            if (!rightPane)
                return;
            rightBackend = rightPane->property("paneBackend").value<Backend *>();
            if (!rightBackend || !QTest::qWaitFor([&] {
                    return rightBackend->folder()->count() == expectedCount && rightPane->width() >= minRightWidth;
                }))
                return;
            sidebar = findVisibleItem(window->contentItem(), [](QQuickItem *item) {
                return item->metaObject()->indexOfMethod("focusSidebar()") >= 0;
            });
            ready = sidebar != nullptr;
        }

        ~SplitFixture()
        {
            if (window) {
                window->close();
                [[maybe_unused]] const bool closed = QTest::qWaitFor([&] { return !window; });
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            }
        }

        void clickInPane(QQuickItem *pane, QQuickItem *target, Qt::MouseButton button = Qt::LeftButton) const
        {
            const QPointF origin = pane->mapToScene(QPointF(0, 0));
            const QPointF center = target->mapToScene(QPointF(target->width() / 2, target->height() / 2));
            QVERIFY2(center.x() >= origin.x() && center.x() <= origin.x() + pane->width(),
                     qPrintable(QString("target center x=%1 outside pane [%2, %3]")
                                    .arg(center.x()).arg(origin.x()).arg(origin.x() + pane->width())));
            QTest::mouseClick(window, button, Qt::NoModifier, center.toPoint());
        }
    };

    struct LazyDialogHost {
        std::unique_ptr<QObject> root;
        QQuickWindow *window = nullptr;
        QQuickItem *loader = nullptr;
        QQuickItem *fallback = nullptr;
    };

    static LazyDialogHost createLazyDialogHost(QQmlEngine &engine, const QString &source,
                                               const QString &activeExpr, bool bindVisible)
    {
        LazyDialogHost host;
        QQmlComponent component(&engine);
        const QString qml = QStringLiteral(R"(
            import QtQuick
            Window {
                width: 720; height: 520; visible: true
                Item { id: fallback; objectName: "fallback"; anchors.fill: parent; focus: true }
                Loader {
                    objectName: "loader"
                    anchors.fill: parent
                    active: %1
                    %2
                    source: "%3"
                    onActiveChanged: if (!active) fallback.forceActiveFocus()
                }
            }
        )").arg(activeExpr, bindVisible ? QStringLiteral("visible: active") : QString(), source);
        component.setData(qml.toUtf8(), QUrl("qrc:/FolioUI/LazyDialogHost.qml"));
        if (!component.isReady())
            return host;
        host.root.reset(component.create());
        host.window = qobject_cast<QQuickWindow *>(host.root.get());
        if (!host.window)
            return host;
        host.window->show();
        host.window->requestActivate();
        if (!QTest::qWaitForWindowExposed(host.window) || !QTest::qWaitForWindowActive(host.window))
            return {};
        QCoreApplication::processEvents();
        host.loader = host.window->findChild<QQuickItem *>("loader");
        host.fallback = host.window->findChild<QQuickItem *>("fallback");
        return host;
    }

    static QQuickItem *findChildProp(QQuickItem *parent, const char *prop, const QString &value, bool checkableOnly = false)
    {
        for (QQuickItem *child : parent->findChildren<QQuickItem *>()) {
            if (child->property(prop).toString() == value && (!checkableOnly || child->property("checkable").toBool()))
                return child;
        }
        return nullptr;
    }
    // Packs `items`, from `folder`, into `archive`, its kind from its name.
    static void pack(const QString &archive, const QString &folder, const QStringList &items)
    {
        QProcess tar;
        tar.start("bsdtar", QStringList{"-acf", archive, "-C", folder} + items);
        QVERIFY(tar.waitForFinished() && tar.exitCode() == 0);
    }

    // Everything in a folder, the hidden too, by name.
    static QStringList everything(const QString &folder)
    {
        return QDir(folder).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name);
    }

    static QByteArray contents(const QString &path)
    {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }

    static void write(const QString &path, const QByteArray &contents)
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(contents);
    }
};

QTEST_MAIN(FolioTests)
#include "folio_tests.moc"
