#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QGuiApplication>
#include <QHash>
#include <QLocale>
#include <QPointer>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest>

#include <fcntl.h>
#include <functional>
#include <memory>
#include <signal.h>
#include <unistd.h>

#include "backend.h"
#include "disks.h"
#include "dragpicture.h"
#include "fileops.h"
#include "foldermodel.h"
#include "helddrag.h"
#include "inputmode.h"
#include "kineticscroll.h"
#include "notifications.h"
#include "places.h"
#include "plugins.h"
#include "theme.h"
#include "thumbnails.h"
#include "translator.h"
#include "windows.h"

// Temporarily sets environment variable `name` to `value` (or unsets it when
// `value` is null) and restores its prior state when the returned guard exits.
[[nodiscard]] inline auto envGuard(const char *name, const QByteArray &value)
{
    const QByteArray key(name);
    const bool wasSet = qEnvironmentVariableIsSet(name);
    const QByteArray old = wasSet ? qgetenv(name) : QByteArray();
    if (value.isNull())
        qunsetenv(name);
    else
        qputenv(name, value);
    return qScopeGuard([key, wasSet, old] {
        if (!wasSet)
            qunsetenv(key.constData());
        else
            qputenv(key.constData(), old);
    });
}

[[nodiscard]] inline auto envGuard(const char *name, const QString &path)
{
    return envGuard(name, QFile::encodeName(path));
}

// Puts XDG_DATA_HOME, where the trash and recent files live, in `path` for
// as long as the returned guard does.
[[nodiscard]] inline auto dataHomeAt(const QString &path)
{
    return envGuard("XDG_DATA_HOME", path);
}

// Puts PATH at `path` for as long as the returned guard does.
[[nodiscard]] inline auto pathAt(const QString &path)
{
    return envGuard("PATH", path);
}

// A temporary folder on another drive than QTemporaryDir's, for what has to
// cross drives: beside the tests, when they're on another drive. Null when
// they aren't.
inline std::unique_ptr<QTemporaryDir> elsewhere()
{
    auto dir = std::make_unique<QTemporaryDir>(QDir::current().filePath("drive-XXXXXX"));
    if (!dir->isValid() || FileOps::sameDrive(dir->path(), QDir::tempPath()))
        return {};
    return dir;
}

// `tailscale status --json`, trimmed to what the Tailscale plugin reads, for
// a made-up tailnet: three desktops online, one offline, one expired, one
// sharee, and a phone.
inline QByteArray tailnet()
{
    return R"({"BackendState":"Running","Self":{"Online":true},"Peer":{
        "a":{"HostName":"studio","DNSName":"studio.example.ts.net.","OS":"linux","Online":true},
        "b":{"HostName":"nas","DNSName":"nas.example.ts.net.","OS":"linux","Online":false},
        "c":{"HostName":"Conference-Room","DNSName":"conference-room.example.ts.net.","OS":"macOS","Online":true},
        "d":{"HostName":"phone","DNSName":"phone.example.ts.net.","OS":"android","Online":true},
        "e":{"HostName":"build","DNSName":"build.example.ts.net.","OS":"windows","Online":true},
        "f":{"HostName":"old-laptop","DNSName":"old-laptop.example.ts.net.","OS":"linux","Online":true,"Expired":true},
        "g":{"HostName":"guest","DNSName":"guest.example.ts.net.","OS":"macOS","Online":true,"ShareeNode":true}}})";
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
    // Mount paths returned by mount() for each filesystem object path.
    QHash<QString, QString> mountPoints;
    QString mount(const QString &filesystem, QString *mountPoint = nullptr,
                  const QStringList &options = {}) override {
        const QString error = made("mount " + filesystem
                                       + (options.isEmpty() ? QString() : " " + options.join(",")),
                                   "mount");
        if (error.isEmpty() && mountPoint)
            *mountPoint = mountPoints.value(filesystem);
        return error;
    }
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
inline Disk sanDisk()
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
inline Disk otherStick()
{
    Disk disk = sanDisk();
    disk.identity = disk.block + " Kingston-DataTraveler-0019E06B";
    disk.vendor = "Kingston";
    disk.model = "DataTraveler";
    return disk;
}

// Puts a fake in udisks' place for the test, and for the tests after it.
inline std::shared_ptr<FakeDisks> fakeDisks(const QList<Disk> &disks = {sanDisk()})
{
    auto fake = std::make_shared<FakeDisks>();
    fake->disks = disks;
    Disks::replace(fake);
    return fake;
}

// `bytes` of made-up content at `path`.
inline QByteArray writeImageFile(const QString &path, qint64 bytes)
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
inline QString sourceFolder()
{
    return QFileInfo(QFINDTESTDATA("../src/Format.js")).absolutePath();
}

// Writes a plugin into `folder`: its manifest and, by name, its files,
// the ones starting with #! executable.
inline void writePlugin(const QString &folder, const QString &id, const QByteArray &manifest,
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

// A folder of programs for PATH: these scripts, beside the few real tools the
// bundled plugins use, so a test never runs the real tailscale or Dropbox.
inline QString binWith(const QString &folder, const QHash<QString, QByteArray> &scripts)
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

// Whether a process has ended. Killed, it can stay a zombie until whoever
// adopted it reaps it, which in a container's bare PID 1 is never.
inline bool ended(pid_t pid)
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
inline QString bundled()
{
    return QStringLiteral(FOLIO_PLUGINS);
}

// Packs `items`, from `folder`, into `archive`, its kind from its name.
inline void pack(const QString &archive, const QString &folder, const QStringList &items)
{
    QProcess tar;
    tar.start("bsdtar", QStringList{"-acf", archive, "-C", folder} + items);
    QVERIFY(tar.waitForFinished() && tar.exitCode() == 0);
}

// Everything in a folder, the hidden too, by name.
inline QStringList everything(const QString &folder)
{
    return QDir(folder).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name);
}

inline QByteArray contents(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

inline void write(const QString &path, const QByteArray &data)
{
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(data);
}

inline void closeAndFlush(QQuickWindow *window)
{
    if (!window)
        return;
    QPointer<QQuickWindow> guard(window);
    window->close();
    QTRY_VERIFY(!guard);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

inline QQuickItem *findVisibleItem(QQuickItem *root, const std::function<bool(QQuickItem *)> &match)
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

inline QQuickItem *findChildProp(QQuickItem *parent, const char *prop, const QString &value, bool checkableOnly = false)
{
    for (QQuickItem *child : parent->findChildren<QQuickItem *>()) {
        if (child->property(prop).toString() == value && (!checkableOnly || child->property("checkable").toBool()))
            return child;
    }
    return nullptr;
}

inline QQuickItem *findViewButtons(QQuickItem *sidebar)
{
    return findVisibleItem(sidebar, [](QQuickItem *item) {
        return item->metaObject()->indexOfProperty("buttonSize") >= 0;
    });
}

inline QQuickItem *findViewButton(QQuickItem *buttons)
{
    for (QQuickItem *child : buttons->findChildren<QQuickItem *>()) {
        const QString glyph = child->property("glyph").toString();
        if (glyph == QLatin1String("columns") || glyph == QLatin1String("list") || glyph == QLatin1String("grid"))
            return child;
    }
    return nullptr;
}

inline QQuickItem *findSortButton(QQuickItem *buttons)
{
    for (QQuickItem *child : buttons->findChildren<QQuickItem *>()) {
        if (child->property("glyph").toString().startsWith(QLatin1String("sort-")))
            return child;
    }
    return nullptr;
}

inline QQuickItem *findSortMenuLoader(QQuickItem *buttons)
{
    for (QQuickItem *child : buttons->findChildren<QQuickItem *>()) {
        if (child->property("source").toUrl().toString().endsWith(QLatin1String("SortMenu.qml")))
            return child;
    }
    return nullptr;
}

inline QQuickItem *menuItemAt(QObject *menu, int index)
{
    QQuickItem *entry = nullptr;
    QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem *, entry), Q_ARG(int, index));
    return entry;
}

inline void clickItem(QQuickWindow *window, QQuickItem *item)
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

inline void clickMenuItem(QQuickWindow *window, QObject *menu, int index)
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

// Hosts an ad-hoc QML component/window for tests: auto-wires the `thumb` and
// `plugin-icon` image providers, captures engine warnings, and tears down the
// window cleanly before destroying the engine.
struct QmlTestHost {
    QQmlEngine engine;
    QStringList warnings;
    std::unique_ptr<QObject> root;
    QPointer<QQuickWindow> window;
    QString lastError;

    explicit QmlTestHost(Thumbnails *thumbnails = nullptr, bool pluginIcons = true)
    {
        if (thumbnails)
            engine.addImageProvider("thumb", new ThumbnailProvider(thumbnails));
        if (pluginIcons)
            engine.addImageProvider("plugin-icon", new PluginIconProvider);
        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [this](const QList<QQmlError> &list) {
            for (const QQmlError &w : list)
                warnings << w.toString();
        });
    }

    ~QmlTestHost()
    {
        reset();
    }

    QmlTestHost(const QmlTestHost &) = delete;
    QmlTestHost &operator=(const QmlTestHost &) = delete;

    void setContextProperty(const QString &name, QObject *value)
    {
        engine.rootContext()->setContextProperty(name, value);
    }

    void setContextProperty(const QString &name, const QVariant &value)
    {
        engine.rootContext()->setContextProperty(name, value);
    }

    bool loadUrl(const QUrl &url, bool activate = false)
    {
        QQmlComponent component(&engine, url);
        return createFrom(component, activate);
    }

    bool loadData(const QByteArray &qml, const QUrl &url = QUrl(QStringLiteral("qrc:/FolioUI/Test.qml")),
                  bool activate = false)
    {
        QQmlComponent component(&engine);
        component.setData(qml, url);
        return createFrom(component, activate);
    }

    void reset()
    {
        if (window) {
            window->close();
            QCoreApplication::processEvents();
        }
        root.reset();
        window = nullptr;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
    }

private:
    bool createFrom(QQmlComponent &component, bool activate)
    {
        reset();
        lastError.clear();
        if (!component.isReady()) {
            lastError = component.errorString();
            return false;
        }
        root.reset(component.create());
        if (!root) {
            lastError = component.errorString();
            return false;
        }
        window = qobject_cast<QQuickWindow *>(root.get());
        if (window) {
            if (activate) {
                window->show();
                window->requestActivate();
            }
            if (window->isVisible() && !QTest::qWaitForWindowExposed(window))
                return false;
            if (activate && !QTest::qWaitForWindowActive(window))
                return false;
            QCoreApplication::processEvents();
        }
        return true;
    }
};

// Opens a full Main.qml window in single-pane or split-pane mode (when
// `minRightWidth > 0`) with isolated support directories and clean teardown.
// Types `text` into `window` a key at a time, each with its text, as a
// keyboard does: QTest's keyClicks is only for widgets.
inline void typeText(QWindow *window, const QString &text)
{
    for (const QChar c : text) {
        const Qt::KeyboardModifiers modifiers = c.isUpper() ? Qt::ShiftModifier : Qt::NoModifier;
        const QChar upper = c.toUpper();
        const Qt::Key key = upper.unicode() < 0x80 ? Qt::Key(upper.unicode()) : Qt::Key_unknown;
        QTest::sendKeyEvent(QTest::Click, window, key, QString(c), modifiers);
    }
}

struct FolioWindowFixture {
    QTemporaryDir config;
    Translator translator;
    Theme theme;
    Places places;
    Thumbnails thumbnails;
    Plugins plugins;
    QQmlEngine engine;
    std::unique_ptr<Windows> windows;
    QPointer<QQuickWindow> window;
    QQuickItem *pane = nullptr;
    QQuickItem *leftPane = nullptr;
    QQuickItem *rightPane = nullptr;
    QQuickItem *sidebar = nullptr;
    Backend *backend = nullptr;
    Backend *leftBackend = nullptr;
    Backend *rightBackend = nullptr;
    bool ready = false;

    FolioWindowFixture(const QString &homeDir, const QString &startDir, const QString &viewMode,
                       const QSize &size, int expectedCount, int minRightWidth = 0)
        : translator(config.filePath("language")),
          theme(config.filePath("theme")),
          places(homeDir),
          thumbnails(config.filePath("cache")),
          plugins(QStringLiteral("en"), {}, config.filePath("folio.conf"))
    {
        if (!config.isValid())
            return;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        engine.addImageProvider("plugin-icon", new PluginIconProvider);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("places", &places);
        engine.rootContext()->setContextProperty("plugins", &plugins);
        windows = std::make_unique<Windows>(&engine, &plugins);
        backend = leftBackend = windows->open(startDir);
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
        pane = leftPane = window->property("activePane").value<QQuickItem *>();
        if (!leftPane)
            return;
        if (minRightWidth > 0) {
            QMetaObject::invokeMethod(window, "openSplit");
            rightPane = window->property("rightPane").value<QQuickItem *>();
            if (!rightPane)
                return;
            rightBackend = rightPane->property("paneBackend").value<Backend *>();
            if (!rightBackend || !QTest::qWaitFor([&] {
                    return rightBackend->folder()->count() == expectedCount && rightPane->width() >= minRightWidth;
                }))
                return;
        }
        sidebar = findVisibleItem(window->contentItem(), [](QQuickItem *item) {
            return item->metaObject()->indexOfMethod("focusSidebar()") >= 0;
        });
        if (!sidebar)
            return;
        if (minRightWidth > 0) {
            ready = true;
        } else {
            ready = QTest::qWaitFor([&] {
                QQuickItem *btns = findViewButtons(sidebar);
                return btns && btns->mapToScene(QPointF(0, btns->height())).y() <= window->height();
            });
        }
    }

    ~FolioWindowFixture()
    {
        if (window) {
            window->setProperty("viewMode", QStringLiteral("columns"));
            window->close();
            [[maybe_unused]] const bool closed = QTest::qWaitFor([&] { return !window; });
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
    }

    void clickInPane(QQuickItem *targetPane, QQuickItem *target, Qt::MouseButton button = Qt::LeftButton) const
    {
        const QPointF origin = targetPane->mapToScene(QPointF(0, 0));
        const QPointF center = target->mapToScene(QPointF(target->width() / 2, target->height() / 2));
        QVERIFY2(center.x() >= origin.x() && center.x() <= origin.x() + targetPane->width(),
                 qPrintable(QString("target center x=%1 outside pane [%2, %3]")
                                .arg(center.x()).arg(origin.x()).arg(origin.x() + targetPane->width())));
        QTest::mouseClick(window, button, Qt::NoModifier, center.toPoint());
    }
};

struct LazyDialogHost {
    std::unique_ptr<QObject> root;
    QQuickWindow *window = nullptr;
    QQuickItem *loader = nullptr;
    QQuickItem *fallback = nullptr;
};

inline LazyDialogHost createLazyDialogHost(QQmlEngine &engine, const QString &source,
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

class FolioTestBase : public QObject {
    Q_OBJECT

protected:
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

protected slots:
    void initTestCase()
    {
        qmlRegisterType<FolderModel>("Folio", 1, 0, "FolderModel");
        qmlRegisterType<DragPicture>("Folio", 1, 0, "DragPicture");
        qmlRegisterType<KineticScroll>("Folio", 1, 0, "KineticScroll");
        qmlRegisterType<HeldDrag>("Folio", 1, 0, "HeldDrag");
        InputMode::registerQml();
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
};
