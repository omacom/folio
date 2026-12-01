// folio — Omarchy's file manager: airy, keyboard-first, and following the theme.

#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQmlEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QUrl>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "chooser.h"
#include "dragpicture.h"
#include "filemanager1.h"
#include "foldermodel.h"
#include "kineticscroll.h"
#include "places.h"
#include "plugins.h"
#include "previewer.h"
#include "theme.h"
#include "thumbnails.h"
#include "translator.h"
#include "windows.h"

static constexpr const char *kPreviewSynopsis =
    "folio preview [--hidden] [--sort name|kind|modified|oldest|size] [--follow] FILE";

static void printPreviewUsage(FILE *out) {
    fprintf(out, "usage: %s\n", kPreviewSynopsis);
}

static void printUsage(FILE *out) {
    fprintf(out,
            "usage: folio [PATH|URI]\n"
            "       %s\n"
            "       folio chooser\n"
            "\n"
            "Options:\n"
            "  -h, --help    Show this help and exit\n",
            kPreviewSynopsis);
}

static bool isOption(const QString &arg) {
    return arg.size() > 1 && arg.startsWith('-');
}

static bool isHelp(const char *arg) {
    return qstrcmp(arg, "-h") == 0 || qstrcmp(arg, "--help") == 0;
}

static bool isHelp(const QString &arg) {
    return arg == "-h" || arg == "--help";
}

// Qt's own flags (`QGuiApplication` accepts both `-flag` and `--flag`), split
// into Pass 1 (`createPlatformIntegration`: `-platform`, `-platformpluginpath`,
// `-platformtheme`) and Pass 2 (`processCommandLine`).
static bool isQtPlatformPassFlag(const char *arg) {
    if (!arg || arg[0] != '-')
        return false;
    const char *name = arg + (arg[1] == '-' ? 2 : 1);
    return qstrcmp(name, "platform") == 0
           || qstrcmp(name, "platformpluginpath") == 0;
}

static bool isPlatformThemeFlag(const char *arg, bool *takesValue) {
    if (!arg || arg[0] != '-')
        return false;
    const char *name = arg + (arg[1] == '-' ? 2 : 1);
    if (qstrcmp(name, "platformtheme") == 0) {
        *takesValue = true;
        return true;
    }
    if (std::strncmp(name, "platformtheme=", 14) == 0) {
        *takesValue = false;
        return true;
    }
    return false;
}

static bool qtFlagTakesValue(const char *arg) {
    if (!arg || arg[0] != '-')
        return false;
    const char *name = arg + (arg[1] == '-' ? 2 : 1);
    static constexpr const char *const valued[] = {
        "plugin", "qmljsdebugger", "qwindowgeometry", "qwindowicon",
        "qwindowtitle", "session", "style",
    };
    for (const char *flag : valued)
        if (qstrcmp(name, flag) == 0)
            return true;
    return false;
}

static bool isQtFlag(const char *arg) {
    if (!arg || arg[0] != '-')
        return false;
    if (qtFlagTakesValue(arg))
        return true;
    const char *name = arg + (arg[1] == '-' ? 2 : 1);
    if (qstrcmp(name, "reverse") == 0 || qstrcmp(name, "testability") == 0)
        return true;
    return std::strncmp(name, "style=", 6) == 0
           || std::strncmp(name, "qmljsdebugger=", 14) == 0;
}

// Mirror Qt's Pass 1 scan (which runs over all of argv, even after `--`):
// either strip only `-platformtheme` (preserving other Pass-1 operands) or
// strip all Pass-1 flags before scanning Pass 2.
static std::vector<char *> filterQtPass1(int argc, char *argv[], bool platformThemeOnly) {
    std::vector<char *> out;
    out.reserve(size_t(argc) + 1);
    out.push_back(argv[0]);
    for (int i = 1; i < argc; ++i) {
        bool takesValue = false;
        if (isPlatformThemeFlag(argv[i], &takesValue)) {
            if (takesValue && i + 1 < argc)
                ++i;
            continue;
        }
        if (isQtPlatformPassFlag(argv[i])) {
            if (!platformThemeOnly) {
                if (i + 1 < argc)
                    ++i;
                continue;
            }
            out.push_back(argv[i]);
            if (i + 1 < argc)
                out.push_back(argv[++i]);
            continue;
        }
        out.push_back(argv[i]);
    }
    return out;
}

// Index of the first non-Qt argument in a Pass-1-filtered argv vector, or
// args.size() when none precedes `--` or the end of args.
static size_t firstAppArg(const std::vector<char *> &args) {
    for (size_t i = 1; i < args.size(); ++i) {
        if (qstrcmp(args[i], "--") == 0)
            return args.size();
        if (qtFlagTakesValue(args[i])) {
            ++i;
            continue;
        }
        if (isQtFlag(args[i]))
            continue;
        return i;
    }
    return args.size();
}

// Recognize -h/--help before constructing QGuiApplication so help works even
// without a display server, while respecting `--`, Qt flags, and option values.
static int checkHeadlessHelp(int argc, char *argv[]) {
    const std::vector<char *> pass2 = filterQtPass1(argc, argv, false);
    const size_t first = firstAppArg(pass2);
    if (first >= pass2.size())
        return -1;
    const bool isPreview = qstrcmp(pass2[first], "preview") == 0;
    const bool isChooser = qstrcmp(pass2[first], "chooser") == 0;
    for (size_t i = (isPreview || isChooser) ? first + 1 : first; i < pass2.size(); ++i) {
        if (qstrcmp(pass2[i], "--") == 0)
            return -1;
        if (isHelp(pass2[i])) {
            isPreview ? printPreviewUsage(stdout) : printUsage(stdout);
            return 0;
        }
        if (qtFlagTakesValue(pass2[i])) {
            ++i;
        } else if (isPreview && qstrcmp(pass2[i], "--sort") == 0) {
            if (i + 1 < pass2.size() && qstrcmp(pass2[i + 1], "--") != 0)
                ++i;
        }
    }
    return -1;
}

static void setUp(QGuiApplication &app) {
    app.setApplicationName("folio");
    // Settings (the chosen view) go to ~/.config/folio/folio.conf.
    app.setOrganizationName("folio");
    app.setWindowIcon(QIcon::fromTheme("folio"));
    QQuickStyle::setStyle("Material");
    // Creatable too: the column view lists each folder on the way here.
    qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
    qmlRegisterType<DragPicture>("Folio", 1, 0, "DragPicture");
    qmlRegisterType<KineticScroll>("Folio", 1, 0, "KineticScroll");
}

// `folio preview [--hidden] [--sort name|kind|modified|oldest|size] [--follow] FILE`:
// the large look at one file, stepping through its folder. Its own process,
// so a file that crashes a decoder only closes this window.
static int preview(QGuiApplication &app) {
    QStringList args = app.arguments().mid(2);
    bool showHidden = false;
    bool follow = false;
    bool endOfOptions = false;
    QString sort = "name";
    QString path;
    while (!args.isEmpty()) {
        const QString arg = args.takeFirst();
        if (!endOfOptions) {
            if (arg == "--") {
                endOfOptions = true;
                continue;
            }
            if (isHelp(arg)) {
                printPreviewUsage(stdout);
                return 0;
            }
            if (arg == "--hidden") {
                showHidden = true;
                continue;
            }
            if (arg == "--follow") {
                follow = true;
                continue;
            }
            if (arg == "--sort") {
                if (args.isEmpty()) {
                    fprintf(stderr, "folio: option requires an argument: --sort\n");
                    printPreviewUsage(stderr);
                    return 1;
                }
                sort = args.takeFirst();
                if (!FolderModel::sortModes().contains(sort)) {
                    fprintf(stderr, "folio: invalid sort mode: %s\n", qPrintable(sort));
                    printPreviewUsage(stderr);
                    return 1;
                }
                continue;
            }
            if (isOption(arg)) {
                fprintf(stderr, "folio: unknown option: %s\n", qPrintable(arg));
                printPreviewUsage(stderr);
                return 1;
            }
        }
        path = QUrl(arg).isLocalFile() ? QUrl(arg).toLocalFile() : arg;
    }
    if (!Previewer::canPreview(path)) {
        if (!path.isEmpty())
            fprintf(stderr, "folio: no such file: %s\n", qPrintable(path));
        printPreviewUsage(stderr);
        return 1;
    }

    setUp(app);

    // Qt's FFmpeg backend first tries every kind of video hardware it knows
    // (VDPAU, CUDA, VA-API, Vulkan), which takes seconds before the first
    // frame. A preview is a quick look, so it decodes in software and starts
    // at once, unless the user picked the hardware themselves. Set before
    // the multimedia plugin loads, when the window does.
    for (const char *name : {"QT_FFMPEG_DECODING_HW_DEVICE_TYPES", "QT_FFMPEG_ENCODING_HW_DEVICE_TYPES"})
        if (!qEnvironmentVariableIsSet(name))
            qputenv(name, "none");

    // Its own app id, so window rules can float it the way Omarchy floats
    // Sushi's previewer.
    app.setDesktopFileName("folio-preview");

    Translator translator;
    app.installTranslator(&translator);
    Theme theme;
    // The system's fixed-width font (Omarchy's pick) and its size, followed
    // live: Folio's own font.
    theme.followSystemFont();
    Thumbnails thumbnails;
    Previewer previewer;
    previewer.start(path, showHidden, sort);
    if (follow)
        previewer.connectToFolio();

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    QObject::connect(&translator, &Translator::changed, &previewer, &Previewer::relist);
    engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("previewer", &previewer);
    engine.load(QUrl("qrc:/FolioUI/PreviewWindow.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;
    return app.exec();
}

// Folio's shared UI and backend state, built lazily by `folio chooser` on
// its first dialog so D-Bus activation at login stays fast.
struct Session {
    Translator translator;
    Theme theme;
    Places places;
    Thumbnails thumbnails;
    Plugins plugins;
    QQmlEngine engine;
    Windows windows;

    Session() : plugins(translator.language()), windows(&engine, &plugins, &places) {
        // Installed before anything is translated, and every qsTr() binding is
        // re-evaluated when the Omarchy language changes.
        QCoreApplication::installTranslator(&translator);
        theme.followSystemFont();
        // Plugins' text follows the language too.
        QObject::connect(&translator, &Translator::changed, &plugins, [this] { plugins.setLanguage(translator.language()); });
        QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);
    }
};

int main(int argc, char *argv[]) {
    // Handle help before constructing QGuiApplication so `-h` / `--help` work
    // even without a display server (e.g. over SSH).
    if (const int helpExit = checkHeadlessHelp(argc, argv); helpExit >= 0)
        return helpExit;

    // `folio chooser`: other apps' Open and Save dialogs. xdg-desktop-portal
    // waits for it as the portal starts, so it mustn't wait on the portal,
    // as Omarchy's platform theme does; Folio sets its own look anyway.
    // Strip explicit `-platformtheme` flags too, since CLI flags override
    // `QT_QPA_PLATFORMTHEME`.
    const std::vector<char *> pass2 = filterQtPass1(argc, argv, false);
    const size_t first = firstAppArg(pass2);
    const bool chooserHint = first < pass2.size() && qstrcmp(pass2[first], "chooser") == 0;
    std::vector<char *> filteredArgv;
    int appArgc = argc;
    char **appArgv = argv;
    if (chooserHint) {
        qputenv("QT_QPA_PLATFORMTHEME", "generic");
        filteredArgv = filterQtPass1(argc, argv, true);
        appArgc = int(filteredArgv.size());
        filteredArgv.push_back(nullptr);
        appArgv = filteredArgv.data();
    }
    QGuiApplication app(appArgc, appArgv);

    // Inspect arguments after QGuiApplication has stripped Qt's own flags
    // (`-platform`, `-reverse`, etc.).
    const QStringList args = app.arguments().mid(1);
    const bool chooser = !args.isEmpty() && args.first() == "chooser";
    if (!chooser && !args.isEmpty() && args.first() == "preview")
        return preview(app);

    QString target;
    bool endOfOptions = false;
    for (int i = chooser ? 1 : 0; i < args.size(); ++i) {
        const QString &arg = args.at(i);
        if (!endOfOptions) {
            if (arg == "--") {
                endOfOptions = true;
                continue;
            }
            if (isHelp(arg)) {
                printUsage(stdout);
                return 0;
            }
            if (isOption(arg)) {
                fprintf(stderr, "folio: unknown option: %s\n", qPrintable(arg));
                printUsage(stderr);
                return 1;
            }
        }
        if (!chooser && target.isEmpty())
            target = arg;
    }

    setUp(app);

    // Matches the window to folio.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon. A chooser's windows have
    // their own, so a window rule can float them.
    app.setDesktopFileName(chooser ? "folio-chooser" : "folio");

    std::unique_ptr<Session> session;
    const auto ensureSession = [&]() -> Windows * {
        if (!session)
            session = std::make_unique<Session>();
        return &session->windows;
    };

    if (chooser) {
        // Its windows come and go with its dialogs; it quits a minute after
        // the last one instead (see Chooser).
        app.setQuitOnLastWindowClosed(false);
        QObject portal;
        if (!Chooser::registerOn(&portal, ensureSession))
            return 1;
        return app.exec();
    }

    Windows *windows = ensureSession();
    QString select;
    const QString start = Windows::startPath(target, &select);
    if (!windows->open(start, select))
        return 1;
    FileManager1::registerOn(windows);

    return app.exec();
}
