// folio — Omarchy's file manager: airy, keyboard-first, and following the theme.

#include <QCoreApplication>
#include <QDir>
#include <QEventLoopLocker>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQmlEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QTimer>
#include <QUrl>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "chooser.h"
#include "dragpicture.h"
#include "filemanager1.h"
#include "foldermodel.h"
#include "helddrag.h"
#include "inputmode.h"
#include "kineticscroll.h"
#include "phonewebcam.h"
#include "places.h"
#include "plugins.h"
#include "previewer.h"
#include "theme.h"
#include "thumbnails.h"
#include "translator.h"
#include "windows.h"

static constexpr const char *kPreviewSynopsis =
    "folio preview [--hidden] [--folders-first] [--sort name|kind|modified|oldest|size] [--follow] FILE";

static void printPreviewUsage(FILE *out) {
    fprintf(out, "usage: %s\n", kPreviewSynopsis);
}

static void printUsage(FILE *out) {
    fprintf(out,
            "usage: folio [PATH|URI]\n"
            "       %s\n"
            "       folio chooser\n"
            "       folio phone-webcam\n"
            "\n"
            "Options:\n"
            "  -h, --help    Show this help and exit\n",
            kPreviewSynopsis);
}

static bool isOption(const QString &arg) {
    return arg.size() > 1 && arg.startsWith('-');
}

static bool isHelp(const QString &arg) {
    return arg == "-h" || arg == "--help";
}

// Strips a leading `-` or `--` from a flag (`QGuiApplication` accepts both),
// or returns nullptr when `arg` does not start with `-`.
static const char *flagName(const char *arg) {
    return arg && arg[0] == '-' ? arg + (arg[1] == '-' ? 2 : 1) : nullptr;
}

// Qt Pass-2 (`processCommandLine`) flags that consume the following argument.
static bool isQtPass2Valued(const char *name) {
    static constexpr const char *const valued[] = {
        "plugin", "qmljsdebugger", "qwindowgeometry", "qwindowicon",
        "qwindowtitle", "session", "style",
    };
    for (const char *flag : valued)
        if (qstrcmp(name, flag) == 0)
            return true;
    return false;
}

struct PreQtArgs {
    int helpExit = -1;
    bool chooser = false;
    std::vector<char *> chooserArgv;
};

// Single pre-Qt scan mirroring Qt's Pass 1 (`createPlatformIntegration`) and
// Pass 2 (`processCommandLine`): handles `-h`/`--help` before constructing
// QGuiApplication (so help works without a display server) and detects
// `folio chooser` while stripping explicit `-platformtheme` flags for it.
static PreQtArgs parsePreQtArgs(int argc, char *argv[]) {
    PreQtArgs result;
    std::vector<char *> pass2;
    pass2.reserve(size_t(argc));
    result.chooserArgv.reserve(size_t(argc) + 1);
    pass2.push_back(argv[0]);
    result.chooserArgv.push_back(argv[0]);

    // Pass 1 runs over all of argv, even after `--`. Strip all Pass-1 flags
    // from `pass2` while keeping non-platformtheme Pass-1 pairs in `chooserArgv`.
    for (int i = 1; i < argc; ++i) {
        if (const char *name = flagName(argv[i])) {
            if (qstrcmp(name, "platformtheme") == 0) {
                if (i + 1 < argc)
                    ++i;
                continue;
            }
            if (std::strncmp(name, "platformtheme=", 14) == 0)
                continue;
            if (qstrcmp(name, "platform") == 0 || qstrcmp(name, "platformpluginpath") == 0) {
                result.chooserArgv.push_back(argv[i]);
                if (i + 1 < argc)
                    result.chooserArgv.push_back(argv[++i]);
                continue;
            }
        }
        pass2.push_back(argv[i]);
        result.chooserArgv.push_back(argv[i]);
    }

    // Pass 2 locates the subcommand and checks for pre-`--` `-h`/`--help`.
    bool hasSubcommand = false;
    bool isPreview = false;
    for (size_t i = 1; i < pass2.size(); ++i) {
        if (qstrcmp(pass2[i], "--") == 0)
            break;
        if (const char *name = flagName(pass2[i])) {
            if (isQtPass2Valued(name)) {
                ++i;
                continue;
            }
            if (qstrcmp(name, "reverse") == 0 || qstrcmp(name, "testability") == 0
                || std::strncmp(name, "style=", 6) == 0
                || std::strncmp(name, "qmljsdebugger=", 14) == 0)
                continue;
        }
        if (!hasSubcommand) {
            hasSubcommand = true;
            isPreview = qstrcmp(pass2[i], "preview") == 0;
            result.chooser = qstrcmp(pass2[i], "chooser") == 0;
            if (isPreview || result.chooser)
                continue;
        }
        if (qstrcmp(pass2[i], "-h") == 0 || qstrcmp(pass2[i], "--help") == 0) {
            isPreview ? printPreviewUsage(stdout) : printUsage(stdout);
            result.helpExit = 0;
            return result;
        }
        if (isPreview && qstrcmp(pass2[i], "--sort") == 0) {
            if (i + 1 < pass2.size() && qstrcmp(pass2[i + 1], "--") != 0)
                ++i;
        }
    }
    return result;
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
    qmlRegisterType<HeldDrag>("Folio", 1, 0, "HeldDrag");
    InputMode::registerQml();
}

// `folio preview [--hidden] [--folders-first] [--sort name|kind|modified|oldest|size] [--follow] FILE`:
// the large look at one file, stepping through its folder. Its own process,
// so a file that crashes a decoder only closes this window.
static int preview(QGuiApplication &app) {
    QStringList args = app.arguments().mid(2);
    bool showHidden = false;
    bool foldersFirst = false;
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
            if (arg == "--folders-first") {
                foldersFirst = true;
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
    previewer.start(path, showHidden, sort, foldersFirst);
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
    // Handle `-h`/`--help` before constructing QGuiApplication (so help works
    // without a display server) and detect `folio chooser`: xdg-desktop-portal
    // waits for it as the portal starts, so it mustn't wait on the portal, as
    // Omarchy's platform theme does. Strip its explicit `-platformtheme` flags
    // too, since CLI flags override `QT_QPA_PLATFORMTHEME`.
    PreQtArgs preQt = parsePreQtArgs(argc, argv);
    if (preQt.helpExit >= 0)
        return preQt.helpExit;

    // The phone-webcam service: no window, no display needed, so it
    // runs under a plain QCoreApplication before any GUI setup.
    if (argc > 1 && qstrcmp(argv[1], "phone-webcam") == 0) {
        QCoreApplication app(argc, argv);
        app.setApplicationName("folio");
        app.setOrganizationName("folio");
        return PhoneWebcam::runDaemon(app.arguments().mid(2));
    }
    // The one-time root setup for the virtual webcam devices, run
    // through pkexec the first time a phone is used as a webcam.
    if (argc > 1 && qstrcmp(argv[1], "phone-webcam-setup") == 0) {
        QCoreApplication app(argc, argv);
        app.setApplicationName("folio");
        app.setOrganizationName("folio");
        return PhoneWebcam::runSetup(app.arguments().mid(2));
    }

    // Folio sets its own style, fonts and colors; the session's platform theme
    // (qtengine on Omarchy) would only add KF6 libraries and a portal read.
    const bool sessionThemeSet = qEnvironmentVariableIsSet("QT_QPA_PLATFORMTHEME");
    const QByteArray sessionTheme = qgetenv("QT_QPA_PLATFORMTHEME");
    qputenv("QT_QPA_PLATFORMTHEME", "generic");

    int appArgc = argc;
    char **appArgv = argv;
    if (preQt.chooser) {
        appArgc = int(preQt.chooserArgv.size());
        preQt.chooserArgv.push_back(nullptr);
        appArgv = preQt.chooserArgv.data();
    }
    QGuiApplication app(appArgc, appArgv);
    // Apps opened from Folio keep the session's platform theme.
    if (sessionThemeSet)
        qputenv("QT_QPA_PLATFORMTHEME", sessionTheme);
    else
        qunsetenv("QT_QPA_PLATFORMTHEME");

    // Inspect arguments after QGuiApplication has stripped Qt's own flags
    // (`-platform`, `-reverse`, etc.).
    const QStringList args = app.arguments().mid(1);
    const bool chooser = !args.isEmpty() && args.first() == "chooser";
    if (!chooser && !args.isEmpty() && args.first() == "preview")
        return preview(app);

    bool fileManagerService = false;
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
            if (!chooser && arg == "--file-manager-service") {
                fileManagerService = true;
                continue;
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
    // D-Bus activation already has a FileManager1 request waiting; let that
    // request open the first window instead of opening Home before it arrives.
    if (fileManagerService) {
        if (!FileManager1::registerOn(windows))
            return 1;
        // Quit if activation never opens a window, without interrupting any
        // running FileOps jobs that hold their own QEventLoopLocker.
        QTimer::singleShot(30000, &app, [] { QEventLoopLocker idle; });
        return app.exec();
    }

    QString select;
    const QString start = Windows::startPath(target, &select);
    if (!windows->open(start, select))
        return 1;
    FileManager1::registerOn(windows);

    return app.exec();
}
