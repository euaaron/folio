#include "test_helpers.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusServer>
#include <QDBusVariant>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>

#include <sys/stat.h>
#include <thread>

#include "mounter.h"
#include "phonewebcam.h"

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

struct UDisksConfigItem {
    QString kind;
    QVariantMap details;
};
using UDisksConfiguration = QList<UDisksConfigItem>;
using UDisksInterfaces = QMap<QString, QVariantMap>;
using UDisksManagedObjects = QMap<QDBusObjectPath, UDisksInterfaces>;

Q_DECLARE_METATYPE(UDisksConfigItem)
Q_DECLARE_METATYPE(UDisksConfiguration)
Q_DECLARE_METATYPE(UDisksInterfaces)
Q_DECLARE_METATYPE(UDisksManagedObjects)

static QDBusArgument &operator<<(QDBusArgument &arg, const UDisksConfigItem &item)
{
    arg.beginStructure();
    arg << item.kind << item.details;
    arg.endStructure();
    return arg;
}

static const QDBusArgument &operator>>(const QDBusArgument &arg, UDisksConfigItem &item)
{
    arg.beginStructure();
    arg >> item.kind >> item.details;
    arg.endStructure();
    return arg;
}

class FakeObjectManager : public QObject {
    Q_OBJECT

public:
    UDisksManagedObjects wire;

public slots:
    UDisksManagedObjects GetManagedObjects() const { return wire; }
};

static Disks::Objects decodeManagedObjectsOverDBus(const UDisksManagedObjects &wireObjects)
{
    qDBusRegisterMetaType<QByteArrayList>();
    qDBusRegisterMetaType<UDisksConfigItem>();
    qDBusRegisterMetaType<UDisksConfiguration>();
    qDBusRegisterMetaType<UDisksInterfaces>();
    qDBusRegisterMetaType<UDisksManagedObjects>();

    QDBusServer server;
    FakeObjectManager manager;
    manager.wire = wireObjects;
    QString peer;
    QObject::connect(&server, &QDBusServer::newConnection, &manager, [&](const QDBusConnection &connection) {
        QDBusConnection(connection).registerObject("/org/freedesktop/UDisks2", &manager,
                                                   QDBusConnection::ExportAllSlots);
        peer = connection.name();
    });
    QDBusConnection client = QDBusConnection::connectToPeer(server.address(), "udisks-decode-test-client");
    if (!QTest::qWaitFor([&] { return !peer.isEmpty(); }))
        return {};
    const QDBusMessage call = QDBusMessage::createMethodCall({}, "/org/freedesktop/UDisks2", {}, "GetManagedObjects");
    QDBusPendingCallWatcher watcher(client.asyncCall(call));
    const bool finished = QTest::qWaitFor([&] { return watcher.isFinished(); });
    Disks::Objects decoded;
    if (finished) {
        const QDBusMessage reply = watcher.reply();
        if (reply.type() != QDBusMessage::ErrorMessage && !reply.arguments().isEmpty())
            decoded = Disks::decodeObjects(reply.arguments().constFirst().value<QDBusArgument>());
    }
    QDBusConnection::disconnectFromPeer("udisks-decode-test-client");
    QDBusConnection::disconnectFromPeer(peer);
    return decoded;
}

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

    void importingPinsReportsWhenFolioCannotSaveThem()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        QVERIFY(QDir().mkpath(home.filePath(".config/gtk-3.0")));
        QFile legacy(home.filePath(".config/gtk-3.0/bookmarks"));
        QVERIFY(legacy.open(QIODevice::WriteOnly));
        legacy.write(QUrl::fromLocalFile(home.filePath("Projects")).toEncoded() + " Projects\n");
        legacy.close();
        QVERIFY(QDir().mkpath(home.filePath("Projects")));
        QFile obstruction(home.filePath(".config/folio"));
        QVERIFY(obstruction.open(QIODevice::WriteOnly));
        obstruction.write("not a directory");
        obstruction.close();

        Places places(home.path());
        QSignalSpy failed(&places, &Places::failed);
        places.refresh();
        QTRY_COMPARE(failed.count(), 1);
        QVERIFY(failed.first().first().toString().contains("Couldn't import pins"));
        QVERIFY(places.pinned().isEmpty());
        QVERIFY(QFileInfo::exists(legacy.fileName()));
    }

    void freshHomeWithoutGtkBookmarksDoesNotWriteOrFailOnStartup()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        QVERIFY(QDir().mkpath(home.filePath(".config")));
        write(home.filePath(".config/folio"), "not a directory");

        Places places(home.path());
        QSignalSpy failed(&places, &Places::failed);
        places.refresh();
        QCoreApplication::processEvents();
        QCOMPARE(failed.count(), 0);
        QVERIFY(places.pinned().isEmpty());
        QVERIFY(!QFileInfo::exists(home.filePath(".config/folio/bookmarks.json")));
    }

    void existingFolioBookmarksAreNotOverwrittenByGtkBookmarks()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        for (const char *dir : {"Work/folio", "Work/gtk-only", "Work/my #1 100% café"})
            QVERIFY(QDir(home.path()).mkpath(dir));

        const QString legacyPath = home.filePath(".config/gtk-3.0/bookmarks");
        const QString jsonPath = home.filePath(".config/folio/bookmarks.json");
        QVERIFY(QDir().mkpath(QFileInfo(legacyPath).absolutePath()));
        QVERIFY(QDir().mkpath(QFileInfo(jsonPath).absolutePath()));

        // Existing Folio bookmarks (even with omitted "label" or empty array)
        // win over GTK bookmarks, and later GTK edits are ignored.
        write(legacyPath, QUrl::fromLocalFile(home.filePath("Work/gtk-only")).toEncoded() + " GTK Only\n");
        const QString special = home.filePath("Work/my #1 100% café");
        const QJsonArray initial{
            QJsonObject{{"uri", QString::fromLatin1(QUrl::fromLocalFile(special).toEncoded())}},
        };
        write(jsonPath, QJsonDocument(initial).toJson());

        Places places(home.path());
        QCOMPARE(places.pinned().size(), 1);
        QCOMPARE(places.pinned().at(0).toMap().value("path").toString(), special);
        QCOMPARE(places.pinned().at(0).toMap().value("name").toString(), QString("my #1 100% café"));
        QVERIFY(!places.isPinned(home.filePath("Work/gtk-only")));

        // Corrupt Folio bookmarks are never silently overwritten on pin/unpin/rename.
        const QByteArray corrupt = "{not valid json";
        write(jsonPath, corrupt);
        QSignalSpy failed(&places, &Places::failed);
        QVERIFY(!places.pin(home.filePath("Work/folio")).isEmpty());
        places.unpin(special);
        QCOMPARE(failed.count(), 1);
        QVERIFY(QDir(home.path()).rename("Work", "Projects"));
        places.renamed(home.filePath("Work"), home.filePath("Projects"));
        QCOMPARE(failed.count(), 2);

        QFile file(jsonPath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), corrupt);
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

    void placesPinFoldersAsFolioBookmarks()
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
        QFile file(home.filePath(".config/folio/bookmarks.json"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray saved = file.readAll();
        QVERIFY(saved.contains("sftp://studio/srv"));
        QVERIFY(saved.contains("Downloads"));
        QVERIFY(saved.contains("Work/folio"));
        QVERIFY(!saved.contains("Work/hype"));
        QFile legacyFile(bookmarks);
        QVERIFY(legacyFile.open(QIODevice::ReadOnly));
        QVERIFY(legacyFile.readAll().contains("Work/hype"));
        QCOMPARE(places.pinned().size(), 1);
    }

    void placesReorderPinsInFolioBookmarks()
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
        const QByteArray remote = "sftp://studio/srv Studio\n";
        const QByteArray downloadsLine = QUrl::fromLocalFile(home.filePath("Downloads")).toEncoded() + " Downloads\n";
        write(bookmarks, firstLine + duplicate + downloadsLine + secondLine + remote);
        Places places(home.path());
        QCOMPARE(places.pinned().size(), 2);

        // Other Folio writes can add entries between sidebar refreshes.
        // Moving a pin keeps untouched bookmarks in place and duplicates together.
        const QString jsonPath = home.filePath(".config/folio/bookmarks.json");
        const auto jsonBookmark = [](const QString &uri, const QString &label) {
            return QJsonObject{{"uri", uri}, {"label", label}};
        };
        QJsonArray initial;
        initial << jsonBookmark(QString::fromLatin1(QUrl::fromLocalFile(first).toEncoded()), "Folio Notes")
                << jsonBookmark(QString::fromLatin1(QUrl::fromLocalFile(first + "/").toEncoded()), "Duplicate label")
                << jsonBookmark(QString::fromLatin1(QUrl::fromLocalFile(home.filePath("Downloads")).toEncoded()), "Downloads")
                << jsonBookmark(QString::fromLatin1(QUrl::fromLocalFile(second).toEncoded()), "Slides")
                << jsonBookmark("sftp://studio/srv", "Studio")
                << jsonBookmark(QString::fromLatin1(QUrl::fromLocalFile(third).toEncoded()), "")
                << jsonBookmark(QString::fromLatin1(QUrl::fromLocalFile(home.filePath("Work/missing")).toEncoded()), "");
        write(jsonPath, QJsonDocument(initial).toJson());
        QVERIFY(places.movePin(first, third));
        QFile file(jsonPath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QJsonParseError parseError;
        QJsonDocument reordered = QJsonDocument::fromJson(file.readAll(), &parseError);
        QCOMPARE(parseError.error, QJsonParseError::NoError);
        QVERIFY(reordered.isArray());
        const QJsonArray entries = reordered.array();
        QCOMPARE(entries.size(), 7);
        QCOMPARE(entries.at(0).toObject().value("label").toString(), QString("Downloads"));
        QCOMPARE(entries.at(1).toObject().value("label").toString(), QString("Slides"));
        QCOMPARE(entries.at(2).toObject().value("uri").toString(), QString("sftp://studio/srv"));
        QCOMPARE(entries.at(3).toObject().value("uri").toString(), QString::fromLatin1(QUrl::fromLocalFile(third).toEncoded()));
        QCOMPARE(entries.at(4).toObject().value("label").toString(), QString("Folio Notes"));
        QCOMPARE(entries.at(5).toObject().value("label").toString(), QString("Duplicate label"));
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

        // Folio reports a failed save without changing its in-memory order.
        if (::geteuid() != 0) {
            const QString folder = QFileInfo(jsonPath).absolutePath();
            const auto permissions = QFile::permissions(folder);
            QVERIFY(QFile::setPermissions(folder, QFile::ReadOwner | QFile::ExeOwner));
            const auto restore = qScopeGuard([&] { QFile::setPermissions(folder, permissions); });
            QSignalSpy failed(&places, &Places::failed);
            QVERIFY(!places.movePin(first, second));
            QCOMPARE(failed.count(), 1);
            QCOMPARE(places.pinned(), reloaded.pinned());
        }

        // Moving back up places the moved pin before the destination.
        QVERIFY(places.movePin(first, second));
        QVERIFY(file.open(QIODevice::ReadOnly));
        reordered = QJsonDocument::fromJson(file.readAll(), &parseError);
        QCOMPARE(parseError.error, QJsonParseError::NoError);
        QCOMPARE(reordered.array().at(1).toObject().value("label").toString(), QString("Folio Notes"));
        QCOMPARE(reordered.array().at(2).toObject().value("label").toString(), QString("Duplicate label"));
        QCOMPARE(reordered.array().at(3).toObject().value("label").toString(), QString("Slides"));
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

        const QString folioDir = home.filePath(".config/folio");
        QVERIFY(QFile::setPermissions(folioDir, QFile::ReadOwner | QFile::ExeOwner));
        const auto restore = qScopeGuard([folioDir] {
            QFile::setPermissions(folioDir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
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
        const QByteArray legacyContents =
              QUrl::fromLocalFile(home.filePath("Work/direct")).toEncoded() + " Direct  \n"
              + QUrl::fromLocalFile(home.filePath("Work/sub/deep")).toEncoded() + " Deep\n"
              + QUrl::fromLocalFile(home.filePath("Work/sub/my space")).toEncoded() + "\n"
              + QUrl::fromLocalFile(home.filePath("Work2/other")).toEncoded() + " Sibling\n"
              + QUrl::fromLocalFile(home.filePath("OldFolder/child")).toEncoded() + " Stale\n"
              + "sftp://studio/Work/remote Remote\n";
        write(bookmarks, legacyContents);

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

        QFile file(home.filePath(".config/folio/bookmarks.json"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray saved = file.readAll();
        QVERIFY(saved.contains(QUrl::fromLocalFile(home.filePath("Projects/direct")).toEncoded()));
        QVERIFY(saved.contains("\"label\": \"Direct\""));
        QVERIFY(saved.contains("sftp://studio/Work/remote"));
        QVERIFY(saved.contains("Work2/other"));
        QVERIFY(saved.contains("OldFolder/child"));
        QVERIFY(!saved.contains("RenamedFile/child"));
        QVERIFY(!saved.contains("Work/direct"));
        QVERIFY(!saved.contains("Work/sub"));
        QFile legacyFile(bookmarks);
        QVERIFY(legacyFile.open(QIODevice::ReadOnly));
        QCOMPARE(legacyFile.readAll(), legacyContents);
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
        QTemporaryDir home, data;
        const auto restoreData = dataHomeAt(data.path());
        Backend backend(home.path());
        backend.navigate(FolderModel::recentPath());
        QVERIFY(backend.goTyped(backend.typedPath()));
        QCOMPARE(backend.path(), FolderModel::recentPath());
        QVERIFY(backend.message().isEmpty());
        backend.navigate(home.path());
        QVERIFY(backend.goTyped(" recent: "));
        QCOMPARE(backend.path(), FolderModel::recentPath());
        QTRY_VERIFY(!backend.folder()->loading());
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
                signal mounted(string volume, string root, string identity, string volumeKey)
                function unpin(path) {}
                function hideFromHome(path) {}
                function pin(path) { return "" }
                function eject(path) {}
                function mount(volume, identity, volumeKey) {}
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
        QList<Places::Mount> mounts{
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
            {"/run/media/me/Backup", "/dev/sdb2", "ext4", "Backup"},
            {"/run/user/1000/gvfs", "gvfsd-fuse", "fuse.gvfsd-fuse", ""},
        };
        mounts[9].identity = mounts[10].identity = mounts[11].identity = "whole-usb-drive";
        const auto drives = Places::physicalDrives(mounts);
        QCOMPARE(drives.size(), 3);
        QCOMPARE(drives.at(0).toMap().value("name").toString(), QString("archive"));
        QCOMPARE(drives.at(1).toMap().value("name").toString(), QString("Photos"));
        QCOMPARE(drives.at(1).toMap().value("path").toString(), QString("/run/media/me/Photos"));
        QCOMPARE(drives.at(2).toMap().value("name").toString(), QString("Backup"));
        QCOMPARE(drives.at(1).toMap().value("identity").toString(), QString("whole-usb-drive"));
        QCOMPARE(drives.at(2).toMap().value("identity").toString(), QString("whole-usb-drive"));
    }

    void drivesSayHowTheyreLetGoOf()
    {
        // A stick or card is ejected, so it's safe to pull out; a disk that
        // can only be unmounted is unmounted; one UDisks can't release has
        // no button at all.
        Places::Mount stick{"/run/media/me/Photos", "/dev/sdb1", "exfat", "Photos"};
        stick.canEject = stick.canUnmount = true;
        stick.free = 120'000'000'000;
        Places::Mount disk{"/run/media/me/Backup", "/dev/sdc1", "ext4", "Backup"};
        disk.canUnmount = true;
        const Places::Mount fixed{"/mnt/archive", "/dev/sda1", "ext4", ""};
        const auto drives = Places::physicalDrives({stick, disk, fixed});
        QCOMPARE(drives.size(), 3);
        QCOMPARE(drives.at(0).toMap().value("release").toString(), QString("eject"));
        QCOMPARE(drives.at(1).toMap().value("release").toString(), QString("unmount"));
        QCOMPARE(drives.at(2).toMap().value("release").toString(), QString());
        QCOMPARE(drives.at(0).toMap().value("free").toLongLong(), 120'000'000'000);
        QCOMPARE(drives.at(2).toMap().value("free").toLongLong(), -1);
    }

    void driveRowsKeepUDisksIdentityAndMounts()
    {
        Places::Mount stick{"/run/media/me/Photos", "/dev/sdb1", "exfat", "Photos"};
        stick.canEject = true;
        stick.identity = "stable-drive-id";
        stick.mounts = {"/run/media/me/Photos", "/run/media/me/Backup"};

        const auto drives = Places::physicalDrives({stick});
        QCOMPARE(drives.size(), 1);
        const QVariantMap drive = drives.first().toMap();
        QCOMPARE(drive.value("identity").toString(), QString("stable-drive-id"));
        QCOMPARE(drive.value("mounts").toStringList(), stick.mounts);
    }

    void gvfsDevicesListPhonesAndCameras()
    {
        // Android over MTP and an iPad over AFC are Devices rows; a
        // server and a shadow mount of a device already listed are not.
        // The iPad is one row for its two AFC volumes (media, and app
        // documents on port 3), opening a staging folder that links to
        // both mounts; here only its documents are mounted, so the row
        // keeps its volume for a click to complete the pair.
        const QList<Places::GvfsVolume> volumes{
            {"mtp://SAMSUNG_Android_RQCXA08VBFB/", "SAMSUNG Android",
             "/run/user/1000/gvfs/mtp:host=SAMSUNG_Android_RQCXA08VBFB", {"phone"}, false, true},
            {"mtp://SAMSUNG_Android_RQCXA08VBFB/", "SAMSUNG Android",
             "/run/user/1000/gvfs/mtp:host=SAMSUNG_Android_RQCXA08VBFB", {"phone"}, false, true},
            {"afc://00008103-000A1B2C3D4E5F6A/", "iPad", {}, {"phone"}, false, false},
            {"afc://00008103-000A1B2C3D4E5F6A:3/", "Documents on iPad",
             "/run/user/1000/gvfs/afc:host=00008103-000A1B2C3D4E5F6A,port=3", {"phone"}, true, true},
            {"gphoto2://[usb:001,005]/", "Canon Camera", {}, {"camera-photo"}, false, false},
            {"sftp://studio.example.ts.net/", "studio", {}, {}, false, false},
            {"file:///run/media/me/Photos", "Photos", "/run/media/me/Photos", {}, true, true},
        };
        const QVariantList rows = Places::gvfsDevices(volumes, "/run/user/1000");
        QCOMPARE(rows.size(), 3);
        // Mounted first, each saying how it's let go of.
        QCOMPARE(rows.at(0).toMap().value("name").toString(), QString("SAMSUNG Android"));
        QCOMPARE(rows.at(0).toMap().value("release").toString(), QString("unmount"));
        QVERIFY(!rows.at(0).toMap().contains("volume"));
        const QVariantMap ipad = rows.at(1).toMap();
        QCOMPARE(ipad.value("name").toString(), QString("iPad"));
        QCOMPARE(ipad.value("path").toString(),
                 QString("/run/user/1000/folio/devices/00008103-000a1b2c3d4e5f6a"));
        QCOMPARE(ipad.value("identity").toString(),
                 QString("afc://00008103-000a1b2c3d4e5f6a/"));
        QCOMPARE(ipad.value("volume").toString(), QString("afc://00008103-000a1b2c3d4e5f6a/"));
        QCOMPARE(ipad.value("release").toString(), QString("unmount"));
        QCOMPARE(ipad.value("mediaUri").toString(),
                 QString("afc://00008103-000A1B2C3D4E5F6A/"));
        QCOMPARE(ipad.value("appsUri").toString(),
                 QString("afc://00008103-000A1B2C3D4E5F6A:3/"));
        QVERIFY(ipad.value("mediaPath").toString().isEmpty());
        QCOMPARE(ipad.value("appsPath").toString(),
                 QString("/run/user/1000/gvfs/afc:host=00008103-000A1B2C3D4E5F6A,port=3"));
        // Unmounted ones follow, carrying their URI to mount by.
        QCOMPARE(rows.at(2).toMap().value("name").toString(), QString("Canon Camera"));
        QCOMPARE(rows.at(2).toMap().value("volume").toString(),
                 QString("gphoto2://[usb:001,005]/"));
        // Glyphs: phone for MTP/AFC, camera for PTP unless GIO calls the
        // PTP device a phone.
        QCOMPARE(rows.at(0).toMap().value("icon").toString(), QString("phone"));
        QCOMPARE(ipad.value("icon").toString(), QString("phone"));
        QCOMPARE(rows.at(2).toMap().value("icon").toString(), QString("camera"));
        QCOMPARE(Places::gvfsGlyph("gphoto2://[usb:001,005]/", {"phone"}), QString("phone"));
        // The device's name from either volume, the staging folder's
        // place, and its links for whichever volumes are mounted.
        QCOMPARE(Places::afcDeviceName("Documents on iPad"), QString("iPad"));
        QCOMPARE(Places::afcDeviceName("iPad"), QString("iPad"));
        QCOMPARE(Places::afcStagingPath("/run/user/1000", "afc://00008103-000A1B2C3D4E5F6A:3/"),
                 QString("/run/user/1000/folio/devices/00008103-000a1b2c3d4e5f6a"));
        QCOMPARE(Places::afcStagingPath("/run/user/1000", "afc://../"),
                 QString("/run/user/1000/folio/devices/device"));
        const auto links = Places::afcStagingLinks("/gvfs/media", "/gvfs/apps");
        QCOMPARE(links.size(), 2);
        QCOMPARE(links.at(0), qMakePair(QString("Media"), QString("/gvfs/media")));
        QCOMPARE(links.at(1), qMakePair(QString("Apps"), QString("/gvfs/apps")));
        QCOMPARE(Places::afcStagingLinks({}, "/gvfs/apps").size(), 1);
        QVERIFY(Places::isGvfsDeviceUri("mtp://phone/"));
        QVERIFY(!Places::isGvfsDeviceUri("smb://nas/photos"));
        QVERIFY(!Places::isGvfsDeviceUri("/org/freedesktop/UDisks2/block_devices/sdb1"));
    }

    void deviceInfoKindsAndPartitions()
    {
        // Device Info reads each kind of row its own way: an Apple
        // device by its two AFC volumes, a phone or camera by its
        // GVfs URI, a drive by what udisks and its mount point say.
        QCOMPARE(Places::deviceInfoKind({{"identity", "afc://udid/"}, {"mediaUri", "afc://udid/"}}),
                 QString("afc"));
        QCOMPARE(Places::deviceInfoKind({{"uri", "mtp://phone/"}, {"identity", "mtp://phone/"}}),
                 QString("gvfs"));
        QCOMPARE(Places::deviceInfoKind({{"identity", "gphoto2://[usb:001,005]/"}}),
                 QString("gvfs"));
        QCOMPARE(Places::deviceInfoKind({{"identity", "stable-drive-id"}, {"device", "/dev/sdb1"}}),
                 QString("physical"));
        const QVariantMap partition = Places::partitionInfo("Internal storage", 512000, 64000);
        QCOMPARE(partition.value("name").toString(), QString("Internal storage"));
        QCOMPARE(partition.value("total").toLongLong(), qint64(512000));
        QCOMPARE(partition.value("free").toLongLong(), qint64(64000));
        QVERIFY(partition.value("note").toString().isEmpty());
        const QVariantMap unmounted = Places::partitionInfo("Photos", 32000, -1, "Not mounted");
        QCOMPARE(unmounted.value("free").toLongLong(), qint64(-1));
        QCOMPARE(unmounted.value("note").toString(), QString("Not mounted"));
    }

    void readOnlyMountFallbackAndBanner()
    {
        // A mount that fails for a filesystem reason (a dirty NTFS
        // volume) is retried read-only; permission, busy and gone are
        // answers read-only cannot change.
        QVERIFY(Places::mountRetryReadOnly("wrong fs type, bad option, bad superblock"));
        QVERIFY(!Places::mountRetryReadOnly(""));
        QVERIFY(!Places::mountRetryReadOnly(Disks::tr("Permission was refused.")));
        QVERIFY(!Places::mountRetryReadOnly(Disks::tr("Something is still using it.")));
        QVERIFY(!Places::mountRetryReadOnly(Disks::tr("The drive is gone.")));

        // The banner shows on a read-only physical device and inside
        // it, never on a writable one, a phone, or elsewhere.
        const QVariantList devices{
            QVariantMap{{"name", "arceus"}, {"path", "/run/media/me/arceus"},
                        {"filesystem", "/org/freedesktop/UDisks2/block_devices/sda1"},
                        {"readOnly", true}},
            QVariantMap{{"name", "loki"}, {"path", "/run/media/me/loki"},
                        {"filesystem", "/org/freedesktop/UDisks2/block_devices/nvme0n1p1"},
                        {"readOnly", false}},
            QVariantMap{{"name", "S24"}, {"path", "/run/user/1000/gvfs/mtp:host=s24"},
                        {"readOnly", true}},
        };
        QCOMPARE(Places::readOnlyDevice(devices, "/run/media/me/arceus")
                     .value("name").toString(),
                 QString("arceus"));
        QCOMPARE(Places::readOnlyDevice(devices, "/run/media/me/arceus/Filmes")
                     .value("name").toString(),
                 QString("arceus"));
        QVERIFY(Places::readOnlyDevice(devices, "/run/media/me/loki").isEmpty());
        QVERIFY(Places::readOnlyDevice(devices, "/run/media/me/arceus2").isEmpty());
        QVERIFY(Places::readOnlyDevice(devices, "/run/user/1000/gvfs/mtp:host=s24").isEmpty());
        QVERIFY(Places::readOnlyDevice(devices, "/home/me").isEmpty());
    }

    void deviceInfoDonutFractionsAndApfs()
    {
        // The donut's used slice: clamped, and -1 (no chart) when
        // either number is unknown.
        QCOMPARE(Places::usedFraction(1000, 250), 0.75);
        QCOMPARE(Places::usedFraction(1000, 1000), 0.0);
        QCOMPARE(Places::usedFraction(1000, 1200), 0.0);
        QCOMPARE(Places::usedFraction(1000, -1), -1.0);
        QCOMPARE(Places::usedFraction(-1, 0), -1.0);
        // An unmounted partition still draws its share of the disk.
        const QVariantMap share = Places::partitionInfo("loki", 1400, -1, "Not mounted", 2000);
        QCOMPARE(share.value("usedFraction").toDouble(), -1.0);
        QCOMPARE(share.value("shareFraction").toDouble(), 0.7);

        // apfsutil lists the container's volumes; the Data one is
        // where a person's files are, by role or by its "- Data" name.
        const QString listed = QStringLiteral(
            "Volume 0 1111\n    Role:               System\n    Name:               Macintosh HD\n"
            "Volume 1 2222\n    Role:               Preboot\n    Name:               Preboot\n"
            "Volume 4 3333\n    Role:               Data\n    Name:               Macintosh HD - Data\n");
        QCOMPARE(Places::apfsDataVolume(listed), 4);
        QCOMPARE(Places::apfsDataVolume(QStringLiteral(
                     "Volume 2 4444\n    Name:               Hackintosh - Data\n")), 2);
        QCOMPARE(Places::apfsDataVolume(QString()), -1);
        QCOMPARE(Places::apfsMountPoint("/run/user/1000", "Macintosh HD"),
                 QString("/run/user/1000/folio/apfs/Macintosh HD"));
        QCOMPARE(Places::apfsMountPoint("/run/user/1000", "../etc"), QString("/run/user/1000/folio/apfs/---etc"));
        QCOMPARE(Places::apfsMountPoint("/run/user/1000", ""), QString("/run/user/1000/folio/apfs/APFS"));
    }

    void gvfsDevicesGroupAnAppleDeviceAlone()
    {
        // Only one AFC volume visible is still one row: unmounted it
        // carries its volume to mount, mounted it opens the staging
        // folder with the one link it has.
        const QList<Places::GvfsVolume> unmounted{
            {"afc://udid:3/", "Documents on iPhone", {}, {"phone"}, false, false},
        };
        const QVariantList waiting = Places::gvfsDevices(unmounted, "/run/user/1000");
        QCOMPARE(waiting.size(), 1);
        QCOMPARE(waiting.at(0).toMap().value("name").toString(), QString("iPhone"));
        QVERIFY(waiting.at(0).toMap().value("path").toString().isEmpty());
        QCOMPARE(waiting.at(0).toMap().value("volume").toString(), QString("afc://udid/"));

        const QList<Places::GvfsVolume> mounted{
            {"afc://udid/", "iPhone", "/run/user/1000/gvfs/afc:host=udid", {"phone"}, false, true},
            {"afc://udid:3/", "Documents on iPhone", "/run/user/1000/gvfs/afc:host=udid,port=3",
             {"phone"}, false, true},
        };
        const QVariantList ready = Places::gvfsDevices(mounted, "/run/user/1000");
        QCOMPARE(ready.size(), 1);
        QCOMPARE(ready.at(0).toMap().value("name").toString(), QString("iPhone"));
        QCOMPARE(ready.at(0).toMap().value("path").toString(),
                 QString("/run/user/1000/folio/devices/udid"));
        QVERIFY(!ready.at(0).toMap().contains("volume"));
        QCOMPARE(ready.at(0).toMap().value("mounts").toStringList().size(), 2);
    }

    void gvfsDevicesGroupAppleCameraWithAfc()
    {
        // The same iPad as AFC documents and as a gphoto2 camera is
        // one row, named by AFC, with the camera mount as its Media:
        // GVfs offers no AFC media volume for it, and the camera is
        // where photos and the storage size live. The UDID spellings
        // differ only by the dash AFC keeps.
        QCOMPARE(Places::appleDeviceKey("afc://00008112-00160986342BC01E:3/"),
                 QString("0000811200160986342bc01e"));
        QCOMPARE(Places::appleDeviceKey(
                     "gphoto2://Apple_Inc._iPad_0000811200160986342BC01E/"),
                 QString("0000811200160986342bc01e"));
        QVERIFY(Places::appleDeviceKey("gphoto2://[usb:001,005]/").isEmpty());
        QVERIFY(Places::appleDeviceKey("mtp://SAMSUNG_Android_RQCXA08VBFB/").isEmpty());

        const QList<Places::GvfsVolume> volumes{
            {"afc://00008112-00160986342BC01E:3/", "Documents on Aaron's iPad",
             "/run/user/1000/gvfs/afc:host=00008112-00160986342BC01E,port=3", {"phone"},
             false, true},
            {"gphoto2://Apple_Inc._iPad_0000811200160986342BC01E/", "iPad",
             "/run/user/1000/gvfs/gphoto2:host=Apple_Inc._iPad_0000811200160986342BC01E",
             {"camera-photo"}, true, true},
        };
        const QVariantList rows = Places::gvfsDevices(volumes, "/run/user/1000");
        QCOMPARE(rows.size(), 1);
        const QVariantMap ipad = rows.at(0).toMap();
        QCOMPARE(ipad.value("name").toString(), QString("Aaron's iPad"));
        QCOMPARE(ipad.value("icon").toString(), QString("phone"));
        QCOMPARE(ipad.value("cameraUri").toString(),
                 QString("gphoto2://Apple_Inc._iPad_0000811200160986342BC01E/"));
        QCOMPARE(ipad.value("mediaPath").toString(),
                 QString("/run/user/1000/gvfs/gphoto2:host=Apple_Inc._iPad_"
                         "0000811200160986342BC01E"));
        QCOMPARE(ipad.value("mounts").toStringList().size(), 2);
        QVERIFY(!ipad.contains("volume"));

        // A different Apple device's camera is its own row, and an
        // Apple camera alone (locked, no AFC yet) is a phone row.
        const QList<Places::GvfsVolume> other{
            {"afc://00008112-00160986342BC01E:3/", "Documents on Aaron's iPad", {},
             {"phone"}, false, false},
            {"gphoto2://Apple_Inc._iPhone_00008110000A1B2C3D4E5F6A/", "iPhone", {},
             {"camera-photo"}, false, false},
        };
        const QVariantList separate = Places::gvfsDevices(other, "/run/user/1000");
        QCOMPARE(separate.size(), 2);
        QCOMPARE(separate.at(1).toMap().value("name").toString(), QString("iPhone"));
        QCOMPARE(separate.at(1).toMap().value("icon").toString(), QString("phone"));
    }

    void controlDeviceSerialAndArguments()
    {
        // The adb serial rides in the MTP host's last part.
        QCOMPARE(Places::androidSerial("mtp://SAMSUNG_SAMSUNG_Android_RQCXA08VBFB/"),
                 QString("RQCXA08VBFB"));
        QCOMPARE(Places::androidSerial("mtp://Google_Pixel_8_3A281FDJG00123/"),
                 QString("3A281FDJG00123"));
        // No serial to take: another scheme, or a host ending in a
        // word too short or not one word of letters and digits.
        QVERIFY(Places::androidSerial("afc://00008112-00160986342BC01E:3/").isEmpty());
        QVERIFY(Places::androidSerial("mtp://SAMSUNG_Android/").isEmpty());
        QVERIFY(Places::androidSerial("mtp://phone/").isEmpty());

        // Ctrl held as the menu opened is the only difference in
        // what scrcpy is asked to do.
        QCOMPARE(Places::scrcpyArguments("RQCXA08VBFB", "SAMSUNG Android", false),
                 QStringList({"--serial", "RQCXA08VBFB", "--window-title",
                              "SAMSUNG Android"}));
        QCOMPARE(Places::scrcpyArguments("RQCXA08VBFB", "SAMSUNG Android", true),
                 QStringList({"--serial", "RQCXA08VBFB", "--window-title",
                              "SAMSUNG Android", "--turn-screen-off"}));
        QCOMPARE(Places::scrcpyArguments("", "", true),
                 QStringList({"--turn-screen-off"}));
        // A proportional window, so a tiling manager doesn't stretch
        // scrcpy wide around a portrait phone.
        QCOMPARE(Places::scrcpyArguments("RQCXA08VBFB", "SAMSUNG Android", false,
                                         QSize(450, 975)),
                 QStringList({"--serial", "RQCXA08VBFB", "--window-title",
                              "SAMSUNG Android", "--window-width", "450",
                              "--window-height", "975"}));
        QCOMPARE(Places::parseWmSize("Physical size: 1080x2340\n"),
                 QSize(1080, 2340));
        QCOMPARE(Places::parseWmSize("Physical size: 1440x3120\n"
                                     "Override size: 1080x2340\n"),
                 QSize(1080, 2340));
        QVERIFY(!Places::parseWmSize("").isValid());
        // Portrait phone on an ultrawide: height-bound at 90%.
        QCOMPARE(Places::scrcpyWindowSize(QSize(1080, 2340), QSize(2560, 1080)),
                 QSize(448, 972));
        // Landscape phone: width-bound.
        QCOMPARE(Places::scrcpyWindowSize(QSize(2340, 1080), QSize(1920, 1080)),
                 QSize(1728, 797));
        QVERIFY(!Places::scrcpyWindowSize(QSize(), QSize(1920, 1080)).isValid());
    }

    void phoneWebcamService()
    {
        // As scrcpy 5.0.1 lists an S24 Ultra: two backs, two fronts,
        // no lens names to tell them apart beyond size.
        const QString listing =
            "[server] INFO: List of cameras:\n"
            "    --camera-id=0    (back, 4080x3060, fps={15, 24, 30, 60}, zoom-range=[0,6, 10])\n"
            "    --camera-id=1    (front, 4000x3000, fps={15, 24, 30, 60}, zoom-range=[1, 8])\n"
            "    --camera-id=2    (back, 4000x3000, fps={15, 24, 30, 60}, zoom-range=[1, 8])\n"
            "    --camera-id=3    (front, 3392x2544, fps={15, 24, 30, 60}, zoom-range=[1, 8])\n";
        const auto cameras = Places::parseListCameras(listing);
        QCOMPARE(cameras.size(), 4);
        QCOMPARE(cameras.at(0).id, QString("0"));
        QCOMPARE(cameras.at(0).facing, QString("back"));
        QCOMPARE(cameras.at(0).size, QSize(4080, 3060));
        QVERIFY(Places::parseListCameras("no cameras here").isEmpty());

        // Their loopback labels: the phone's model and facing, a
        // repeated facing numbered, so apps list four webcams.
        QList<PhoneWebcam::CameraInfo> infos;
        for (const auto &camera : cameras)
            infos << PhoneWebcam::CameraInfo{camera.id, camera.facing};
        const QStringList labels = PhoneWebcam::labelsFor("SM S928B", infos);
        QCOMPARE(labels, QStringList({"SM S928B Back", "SM S928B Front",
                                      "SM S928B Back 2", "SM S928B Front 2"}));
        // The MTP name names no phone; "Phone" does, stably.
        QCOMPARE(PhoneWebcam::labelsFor("SAMSUNG Android", infos).first(),
                 QString("Phone Back"));

        // Missing loopbacks are the ones no card carries. The
        // one-time setup loads the module with no devices of its
        // own and grants the seated user the control device; the
        // service then creates exactly the enabled cameras.
        const QMap<QString, QString> devices{{"/dev/video0", "HD Webcam C920"},
                                             {"/dev/video10", "SM S928B Back"}};
        QCOMPARE(PhoneWebcam::missingLabels(labels, devices),
                 QStringList({"SM S928B Front", "SM S928B Back 2", "SM S928B Front 2"}));
        const QString setup = PhoneWebcam::setupCommands();
        QVERIFY(setup.contains("options v4l2loopback devices=0"));
        QVERIFY(setup.contains("/etc/modprobe.d/folio-phone-webcam.conf"));
        QVERIFY(setup.contains("/etc/modules-load.d/folio-phone-webcam.conf"));
        QVERIFY(setup.contains("/etc/udev/rules.d/70-folio-phone-webcam.rules"));
        QVERIFY(PhoneWebcam::udevRule().contains("uaccess"));
        // The uaccess ACL lands asynchronously; the setup grants
        // it directly so access holds the moment it returns.
        QVERIFY(setup.contains("setfacl -m u:$USER:rw /dev/v4l2loopback"));
        QCOMPARE(PhoneWebcam::modprobeOptions(), QString("devices=0"));

        // Dynamic setup is done only when the saved config, the
        // udev rule and a usable control device all line up.
        QTemporaryDir etc;
        QVERIFY(etc.isValid());
        const QString confPath = etc.filePath("folio-phone-webcam.conf");
        const QString udevPath = etc.filePath("70-folio-phone-webcam.rules");
        const QString controlPath = etc.filePath("v4l2loopback");
        QVERIFY(!PhoneWebcam::dynamicSetupDone(confPath, udevPath, controlPath));
        auto writeFile = [](const QString &path, const QString &contents) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly)
                && file.write(contents.toUtf8()) == contents.size();
        };
        QVERIFY(writeFile(confPath, "options v4l2loopback devices=0\n"));
        QVERIFY(writeFile(udevPath, PhoneWebcam::udevRule()));
        QVERIFY(writeFile(controlPath, ""));
        QVERIFY(PhoneWebcam::dynamicSetupDone(confPath, udevPath, controlPath));
        // An earlier setup's per-camera devices config doesn't count.
        QVERIFY(writeFile(confPath, "options v4l2loopback devices=4 "
                                    "video_nr=10,11,12,13 exclusive_caps=0\n"));
        QVERIFY(!PhoneWebcam::dynamicSetupDone(confPath, udevPath, controlPath));
        // A hostile or odd model string can't smuggle config or
        // shell syntax into the root helper's labels.
        const QStringList odd = PhoneWebcam::labelsFor(
            "Evil\"; rm -rf / # $(reboot),x", infos);
        for (const QString &label : odd) {
            QVERIFY(PhoneWebcam::validLabel(label));
            QVERIFY(!label.contains('"') && !label.contains(';')
                    && !label.contains(',') && !label.contains('$'));
        }
        QVERIFY(!PhoneWebcam::validLabel("Bad\"Label"));
        QVERIFY(!PhoneWebcam::validLabel("a,b"));
        QVERIFY(!PhoneWebcam::validLabel(""));
        QCOMPARE(PhoneWebcam::labelsFor("", infos).first(), QString("Phone Back"));

        // Config round-trips; the unit runs this binary's daemon.
        PhoneWebcam::Config config;
        config.serial = "RQCXA08VBFB";
        config.name = "SM S928B";
        for (int i = 0; i < cameras.size(); ++i)
            config.cameras << PhoneWebcam::Camera{cameras.at(i).id, labels.at(i)};
        PhoneWebcam::Config parsed;
        QVERIFY(PhoneWebcam::parseConfig(PhoneWebcam::configJson(config), &parsed));
        QCOMPARE(parsed.serial, config.serial);
        QCOMPARE(parsed.cameras.size(), 4);
        QCOMPARE(parsed.cameras.at(1).label, QString("SM S928B Front"));
        QVERIFY(!PhoneWebcam::parseConfig("{}", &parsed));
        QVERIFY(PhoneWebcam::unitContents("/usr/local/bin/folio")
                    .contains("ExecStart=/usr/local/bin/folio phone-webcam"));

        // The stream itself: windowless, into the picked camera's
        // own loopback device.
        QCOMPARE(PhoneWebcam::scrcpyArguments("RQCXA08VBFB", "1", "/dev/video11"),
                 QStringList({"--serial", "RQCXA08VBFB", "--no-window", "--no-audio",
                              "--video-source=camera", "--camera-id=1",
                              "--camera-ar=16:9", "--max-size=1920",
                              "--camera-fps=30", "--v4l2-sink=/dev/video11"}));

        // Consumers are whoever holds a device open in /proc, minus
        // the service, its producer, and any other scrcpy.
        QTemporaryDir proc;
        QVERIFY(proc.isValid());
        auto fakeProcess = [&](const QString &pid, const QString &comm,
                               const QStringList &targets) {
            QDir().mkpath(proc.filePath(pid + "/fd"));
            QFile commFile(proc.filePath(pid + "/comm"));
            QVERIFY(commFile.open(QIODevice::WriteOnly));
            commFile.write(comm.toUtf8());
            commFile.close();
            for (int i = 0; i < targets.size(); ++i)
                QVERIFY(QFile::link(targets.at(i),
                                    proc.filePath(pid + "/fd/" + QString::number(i))));
        };
        fakeProcess("100", "folio", {"/dev/video10"});   // the service itself
        fakeProcess("101", "scrcpy", {"/dev/video10"});  // the producer
        fakeProcess("102", "obs", {"/dev/video11"});     // an app picking Front
        fakeProcess("103", "pipewire", {"/dev/video12"}); // portal picking Back 2
        fakeProcess("104", "browser", {"/dev/video0"});  // a real webcam, not ours
        const QSet<QString> ours{"/dev/video10", "/dev/video11", "/dev/video12",
                                 "/dev/video13"};
        QCOMPARE(PhoneWebcam::consumerDevices(proc.path(), ours, {100, 101}),
                 QSet<QString>({"/dev/video11", "/dev/video12"}));

        // Selection: one front camera by default. Only enabled
        // cameras get a device, so shrinking the selection
        // deletes devices instead of leaving dead entries in app
        // lists — no setup, no reload, no admin prompt.
        QCOMPARE(PhoneWebcam::defaultCamera(infos), 1);
        QCOMPARE(PhoneWebcam::defaultCamera({{"0", "back"}}), 0);
        QCOMPARE(PhoneWebcam::defaultCamera({}), -1);
        // One enabled camera is always on; several rotate. The
        // disabled ones stay in the config, without a device.
        PhoneWebcam::Config single = config;
        for (auto &camera : single.cameras)
            camera.enabled = camera.label == "SM S928B Front";
        QCOMPARE(PhoneWebcam::enabledCameras(single).size(), 1);
        QVERIFY(PhoneWebcam::alwaysOn(single));
        QVERIFY(!PhoneWebcam::alwaysOn(config));
        QVERIFY(PhoneWebcam::parseConfig(PhoneWebcam::configJson(single), &parsed));
        QCOMPARE(parsed.cameras.size(), 4);
        QCOMPARE(PhoneWebcam::enabledCameras(parsed).first().label,
                 QString("SM S928B Front"));
        // A config from before the flag stored just the enabled
        // cameras; those read as enabled.
        QVERIFY(PhoneWebcam::parseConfig(
            R"({"serial":"RQCXA08VBFB","name":"SM S928B","cameras":[{"id":"1","label":"SM S928B Front","facing":"front"}]})",
            &parsed));
        QVERIFY(parsed.cameras.first().enabled);

        // Reconciling devices to the selection: enabled cameras
        // are added, disabled ones' devices deleted, other
        // devices (a real webcam) never touched. Stopping removes
        // every camera's device.
        QMap<QString, QString> allPresent{{"/dev/video0", "HD Webcam C920"}};
        for (int i = 0; i < labels.size(); ++i)
            allPresent.insert(QString("/dev/video%1").arg(10 + i), labels.at(i));
        const auto shrink = PhoneWebcam::reconcilePlan(single, allPresent);
        QVERIFY(shrink.addLabels.isEmpty());
        QCOMPARE(shrink.removeDevices,
                 QStringList({"/dev/video10", "/dev/video12", "/dev/video13"}));
        const auto grow = PhoneWebcam::reconcilePlan(
            config, {{"/dev/video11", "SM S928B Front"}});
        QCOMPARE(grow.addLabels, QStringList({"SM S928B Back", "SM S928B Back 2",
                                              "SM S928B Front 2"}));
        QVERIFY(grow.removeDevices.isEmpty());
        const auto stop = PhoneWebcam::reconcilePlan(single, allPresent, true);
        QCOMPARE(stop.removeDevices.size(), 4);
        QVERIFY(!stop.removeDevices.contains("/dev/video0"));

        // A delete refused as busy names the holder: whoever
        // holds a device in /proc, producer included.
        QCOMPARE(PhoneWebcam::deviceHolders(ours, proc.path()),
                 QStringList({"folio (pid 100) holds /dev/video10",
                              "obs (pid 102) holds /dev/video11",
                              "pipewire (pid 103) holds /dev/video12",
                              "scrcpy (pid 101) holds /dev/video10"}));

        // The switch (several cameras): starts the first update a
        // device is held, the newest pick wins, three idle seconds
        // to stop.
        PhoneWebcam::Switch webcamSwitch({"/dev/video10", "/dev/video11"});
        QCOMPARE(webcamSwitch.update({"/dev/video10"}), QString("/dev/video10"));
        // Picking Front while Back streams switches to Front.
        QCOMPARE(webcamSwitch.update({"/dev/video10", "/dev/video11"}),
                 QString("/dev/video11"));
        QCOMPARE(webcamSwitch.update({"/dev/video11"}), QString("/dev/video11"));
        // Letting go stops after the grace, not at once.
        QCOMPARE(webcamSwitch.update({}), QString("/dev/video11"));
        QCOMPARE(webcamSwitch.update({}), QString("/dev/video11"));
        QCOMPARE(webcamSwitch.update({}), QString());
        // A producer that died restarts while still picked.
        QCOMPARE(webcamSwitch.update({"/dev/video11"}), QString("/dev/video11"));
        webcamSwitch.producerDied();
        QCOMPARE(webcamSwitch.update({"/dev/video11"}), QString("/dev/video11"));
    }

    void adbWirelessDiscoveryAndRows()
    {
        const QString devices =
            "List of devices attached\n"
            "RQCXA08VBFB\tdevice usb:1-2 product:e3qxxx model:SM_S928B device:e3q\n"
            "192.168.100.64:37123 device product:e3qxxx model:SM_S928B device:e3q\n"
            "192.168.100.65:37123 unauthorized\n"
            "192.168.100.66:37123 offline\n";
        const auto phones = Places::parseAdbDevices(devices);
        QCOMPARE(phones.size(), 1);
        QCOMPARE(phones.first().endpoint, QString("192.168.100.64:37123"));
        QCOMPARE(phones.first().model, QString("SM S928B"));

        const QString mdns =
            "List of discovered mdns services\n"
            "adb-RQCXA08VBFB-x _adb-tls-connect._tcp 192.168.100.64:37123\n"
            "adb-RQCXA08VBFB-y _adb-tls-pairing._tcp 192.168.100.64:40000\n";
        QCOMPARE(Places::parseAdbMdns(mdns), QStringList({"192.168.100.64:37123"}));
        QCOMPARE(Places::parseAdbPairing(mdns), QStringList({"192.168.100.64:40000"}));

        Places::AdbWireless phone = phones.first();
        phone.serial = "RQCXA08VBFB";
        // The same phone on USB MTP: no wireless row, cable wins.
        QVERIFY(Places::adbWirelessDevices({phone}, {"RQCXA08VBFB"}, "/run/user/1000", {})
                    .isEmpty());
        // Wireless only, unmounted: a row a click mounts, carrying
        // the endpoint scrcpy needs.
        const QVariantList rows =
            Places::adbWirelessDevices({phone}, {}, "/run/user/1000", {});
        QCOMPARE(rows.size(), 1);
        const QVariantMap row = rows.first().toMap();
        QCOMPARE(row.value("name").toString(), QString("SM S928B (WiFi)"));
        QCOMPARE(row.value("adbSerial").toString(), QString("192.168.100.64:37123"));
        QCOMPARE(row.value("volume").toString(),
                 QString("adb-wireless://192.168.100.64:37123"));
        QVERIFY(row.value("path").toString().isEmpty());
        // Mounted through adbfs: path and unmount, no volume.
        const QVariantList mountedRows = Places::adbWirelessDevices(
            {phone}, {}, "/run/user/1000", {"192.168.100.64:37123"});
        const QVariantMap mountedRow = mountedRows.first().toMap();
        QCOMPARE(mountedRow.value("path").toString(),
                 QString("/run/user/1000/folio/adb/192.168.100.64-37123"));
        QCOMPARE(mountedRow.value("release").toString(), QString("unmount"));
        QVERIFY(!mountedRow.contains("volume"));
        QCOMPARE(Places::adbfsArguments("/run/user/1000/folio/adb/x"),
                 QStringList({"/run/user/1000/folio/adb/x", "-o", "modules=subdir",
                              "-o", "subdir=/storage/self/primary"}));
    }

    void placesFilterUDisksVolumesAndNamePartitions()
    {
        const QString at = "/org/freedesktop/UDisks2/block_devices/";
        const QString drv = "/org/freedesktop/UDisks2/drives/";
        Disks::Objects objects;

        // 1. System NVMe disk: must never appear.
        objects[at + "nvme0n1"] = {{"Block", {{"Device", "/dev/nvme0n1"}, {"Drive", drv + "sys"}, {"Size", 500'000'000'000LL}, {"HintSystem", true}}}};
        objects[at + "nvme0n1p1"] = {{"Block", {{"Device", "/dev/nvme0n1p1"}, {"Drive", drv + "sys"}, {"Size", 499'000'000'000LL}, {"IdUsage", "filesystem"}}},
                                     {"Partition", {{"Table", at + "nvme0n1"}}},
                                     {"Filesystem", {{"MountPoints", QStringList{"/"}}}}};
        objects[drv + "sys"] = {{"Drive", {{"Model", "System NVMe"}}}};

        // 2. Whole disk with HintIgnore: excluded from sidebar.
        objects[at + "sdd"] = {{"Block", {{"Device", "/dev/sdd"}, {"Drive", drv + "ignored"}, {"Size", 16'000'000'000LL}, {"HintIgnore", true}}}};
        objects[at + "sdd1"] = {{"Block", {{"Device", "/dev/sdd1"}, {"Drive", drv + "ignored"}, {"Size", 15'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "Hidden"}}},
                                {"Partition", {{"Table", at + "sdd"}}},
                                {"Filesystem", {{"MountPoints", QStringList{"/mnt/hidden"}}}}};
        objects[drv + "ignored"] = {{"Drive", {{"Model", "Hidden Disk"}}}};

        // 3. Internal data disk (HintSystem=true, non-system mounts): two unlabeled data
        //    partitions keep their mount folder names, and a HintIgnore recovery partition is skipped.
        objects[at + "sda"] = {{"Block", {{"Device", "/dev/sda"}, {"Drive", drv + "data"}, {"Size", 2'000'000'000'000LL}, {"HintSystem", true}}}};
        objects[at + "sda1"] = {{"Block", {{"Device", "/dev/sda1"}, {"Drive", drv + "data"}, {"Size", 1'000'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdType", "ext4"}, {"IdUUID", "uuid-1"}}},
                                {"Partition", {{"Table", at + "sda"}}},
                                {"Filesystem", {{"MountPoints", QStringList{"/mnt/archive"}}}}};
        objects[at + "sda2"] = {{"Block", {{"Device", "/dev/sda2"}, {"Drive", drv + "data"}, {"Size", 900'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdType", "ext4"}, {"IdUUID", "uuid-2"}}},
                                {"Partition", {{"Table", at + "sda"}}},
                                {"Filesystem", {{"MountPoints", QStringList{"/mnt/games"}}}}};
        objects[at + "sda3"] = {{"Block", {{"Device", "/dev/sda3"}, {"Drive", drv + "data"}, {"Size", 500'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "RECOVERY"}, {"HintIgnore", true}}},
                                {"Partition", {{"Table", at + "sda"}}},
                                {"Filesystem", {{"MountPoints", QStringList{"/mnt/recovery"}}}}};
        objects[drv + "data"] = {{"Drive", {{"Id", "SAMSUNG-870-EVO"}, {"Model", "Samsung 870 EVO"}}}};

        // 4. Removable USB stick: one labeled partition (mounted twice), one unlabeled UUID-mounted partition.
        objects[at + "sdb"] = {{"Block", {{"Device", "/dev/sdb"}, {"Drive", drv + "usb"}, {"Size", 64'000'000'000LL}}}};
        objects[at + "sdb1"] = {{"Block", {{"Device", "/dev/sdb1"}, {"Drive", drv + "usb"}, {"Size", 32'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "Photos"}, {"IdType", "exfat"}}},
                                {"Partition", {{"Table", at + "sdb"}}},
                                {"Filesystem", {{"MountPoints", QStringList{"/run/media/me/Photos/again", "/run/media/me/Photos"}}}}};
        objects[at + "sdb2"] = {{"Block", {{"Device", "/dev/sdb2"}, {"Drive", drv + "usb"}, {"Size", 32'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdType", "ext4"}, {"IdUUID", "7c4f9b2a-1234"}}},
                                {"Partition", {{"Table", at + "sdb"}}},
                                {"Filesystem", {{"MountPoints", QStringList{"/run/media/me/7c4f9b2a-1234"}}}}};
        objects[drv + "usb"] = {{"Drive", {{"Id", "SanDisk-Ultra-1"}, {"Vendor", "SanDisk"}, {"Model", "Ultra"}, {"Removable", true}, {"CanPowerOff", true}, {"ConnectionBus", "usb"}}}};

        // 5. LUKS USB stick: visible unlocked volume + ignored LUKS backing partition.
        objects[at + "sdc"] = {{"Block", {{"Device", "/dev/sdc"}, {"Drive", drv + "luks"}, {"Size", 64'000'000'000LL}}}};
        objects[at + "sdc1"] = {{"Block", {{"Device", "/dev/sdc1"}, {"Drive", drv + "luks"}, {"Size", 32'000'000'000LL}, {"IdUsage", "crypto"}, {"IdUUID", "luks-1"}}},
                                {"Partition", {{"Table", at + "sdc"}}},
                                {"Encrypted", {}}};
        objects[at + "dm_2d2"] = {{"Block", {{"Device", "/dev/dm-2"}, {"Drive", "/"}, {"Size", 31'900'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "Vault"}, {"CryptoBackingDevice", at + "sdc1"}}},
                                  {"Filesystem", {{"MountPoints", QStringList{"/run/media/me/Vault"}}}}};
        objects[at + "sdc2"] = {{"Block", {{"Device", "/dev/sdc2"}, {"Drive", drv + "luks"}, {"Size", 1'000'000'000LL}, {"IdUsage", "crypto"}, {"HintIgnore", true}}},
                                {"Partition", {{"Table", at + "sdc"}}},
                                {"Encrypted", {}}};
        objects[at + "dm_2d3"] = {{"Block", {{"Device", "/dev/dm-3"}, {"Drive", "/"}, {"Size", 900'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "SecretIgnored"}, {"CryptoBackingDevice", at + "sdc2"}}},
                                  {"Filesystem", {{"MountPoints", QStringList{"/run/media/me/SecretIgnored"}}}}};
        objects[drv + "luks"] = {{"Drive", {{"Id", "Kingston-1"}, {"Model", "Kingston"}, {"Removable", true}, {"CanPowerOff", true}, {"ConnectionBus", "usb"}}}};

        // 6. Optical DVD drive (ejectable, cannot power off).
        objects[at + "sr0"] = {{"Block", {{"Device", "/dev/sr0"}, {"Drive", drv + "dvd"}, {"Size", 4'700'000'000LL}, {"ReadOnly", true}, {"IdUsage", "filesystem"}, {"IdLabel", "MY_DVD"}}},
                               {"Filesystem", {{"MountPoints", QStringList{"/run/media/me/MY_DVD"}}}}};
        objects[drv + "dvd"] = {{"Drive", {{"Id", "DVD-1"}, {"Model", "DVD-RW"}, {"Optical", true}, {"Removable", true}, {"Ejectable", true}, {"CanPowerOff", false}}}};

        const QList<Disk> disks = Disks::parse(objects);
        const QList<Places::Mount> mounted{
            {"/", "/dev/nvme0n1p1", "ext4", ""},
            {"/mnt/hidden", "/dev/sdd1", "ext4", "Hidden"},
            {"/mnt/archive", "/dev/sda1", "ext4", ""},
            {"/mnt/games", "/dev/sda2", "ext4", ""},
            {"/mnt/recovery", "/dev/sda3", "vfat", "RECOVERY"},
            {"/run/media/me/Photos", "/dev/sdb1", "exfat", "Photos"},
            {"/run/media/me/Photos/again", "/dev/sdb1", "exfat", "Photos"},
            {"/run/media/me/7c4f9b2a-1234", "/dev/sdb2", "ext4", ""},
            {"/run/media/me/Vault", "/dev/dm-2", "ext4", "Vault"},
            {"/run/media/me/SecretIgnored", "/dev/dm-3", "ext4", "SecretIgnored"},
            {"/run/media/me/MY_DVD", "/dev/sr0", "iso9660", "MY_DVD"},
            // Unmatched LVM logical volume (no UDisks Drive) stays navigable;
            // another mount of the root device is excluded.
            {"/mnt/lvm-data", "/dev/mapper/vgdata-archive", "ext4", ""},
            {"/mnt/root-subvol", "/dev/mapper/vgsys-root", "btrfs", ""},
        };

        const QVariantList rows = Places::physicalDrives(Places::mountsForDisks(disks, mounted, "/dev/mapper/vgsys-root"));
        QCOMPARE(rows.size(), 7);

        // Internal data disk: separate mount-folder names, unmount only their own mount.
        QCOMPARE(rows.at(0).toMap().value("name").toString(), QString("archive"));
        QCOMPARE(rows.at(0).toMap().value("release").toString(), QString("unmount"));
        QCOMPARE(rows.at(0).toMap().value("mounts").toStringList(), QStringList{"/mnt/archive"});
        QCOMPARE(rows.at(1).toMap().value("name").toString(), QString("games"));
        QCOMPARE(rows.at(1).toMap().value("release").toString(), QString("unmount"));
        QCOMPARE(rows.at(1).toMap().value("mounts").toStringList(), QStringList{"/mnt/games"});

        // USB stick: labeled partition collapses bind mount; unlabeled UUID partition gets drive name;
        // both carry the whole disk's mounts for eject.
        QCOMPARE(rows.at(2).toMap().value("name").toString(), QString("Photos"));
        QCOMPARE(rows.at(2).toMap().value("path").toString(), QString("/run/media/me/Photos"));
        QCOMPARE(rows.at(2).toMap().value("release").toString(), QString("eject"));
        QCOMPARE(rows.at(3).toMap().value("name").toString(), QString("SanDisk Ultra"));
        QCOMPARE(rows.at(3).toMap().value("path").toString(), QString("/run/media/me/7c4f9b2a-1234"));
        QCOMPARE(rows.at(3).toMap().value("identity").toString(), rows.at(2).toMap().value("identity").toString());
        QVERIFY(rows.at(2).toMap().value("mounts").toStringList().contains("/run/media/me/7c4f9b2a-1234"));

        // Unlocked LUKS volume (ignored backing partition filtered out).
        QCOMPARE(rows.at(4).toMap().value("name").toString(), QString("Vault"));
        QCOMPARE(rows.at(4).toMap().value("release").toString(), QString("eject"));

        // Optical DVD.
        QCOMPARE(rows.at(5).toMap().value("name").toString(), QString("MY_DVD"));
        QCOMPARE(rows.at(5).toMap().value("release").toString(), QString("eject"));

        // Unmatched LVM data volume stays visible without a release action.
        QCOMPARE(rows.at(6).toMap().value("name").toString(), QString("lvm-data"));
        QCOMPARE(rows.at(6).toMap().value("release").toString(), QString());

        // Overmounted path: only the topmost block device gets the sidebar row and identity.
        Disk under = sanDisk();
        under.identity = "under-disk";
        under.mounts = {"/mnt/shared"};
        under.volumes = {{at + "sdb1", "/dev/sdb1", "exfat", "Under", "u1", {"/mnt/shared"}, false}};
        Disk over = otherStick();
        over.block = at + "sdc";
        over.device = "/dev/sdc";
        over.identity = "over-disk";
        over.mounts = {"/mnt/shared"};
        over.volumes = {{at + "sdc1", "/dev/sdc1", "ext4", "Over", "u2", {"/mnt/shared"}, false}};
        const QVariantList stacked = Places::physicalDrives(Places::mountsForDisks(
            {under, over}, {{"/mnt/shared", "/dev/sdb1", "exfat", "Under"}, {"/mnt/shared", "/dev/sdc1", "ext4", "Over"}}));
        QCOMPARE(stacked.size(), 1);
        QCOMPARE(stacked.first().toMap().value("name").toString(), QString("Over"));
        QCOMPARE(stacked.first().toMap().value("identity").toString(), QString("over-disk"));
    }

    void placesEjectAndUnmountThroughUDisks()
    {
        QTemporaryDir home;
        const QString at = "/org/freedesktop/UDisks2/block_devices/";

        // Multi-partition ejectable USB stick with an unlocked LUKS partition.
        Disk stick = sanDisk();
        stick.mounts = {"/run/media/me/Photos", "/run/media/me/Vault"};
        stick.filesystems = {at + "sdb1", at + "dm_2d1"};
        stick.unlocked = {at + "sdb2"};
        stick.volumes = {
            {at + "sdb1", "/dev/sdb1", "exfat", "Photos", "u1", {"/run/media/me/Photos"}, false},
            {at + "dm_2d1", "/dev/dm-1", "ext4", "Vault", "u2", {"/run/media/me/Vault"}, false},
        };

        // Multi-partition non-ejectable internal disk.
        Disk internal;
        internal.block = at + "sda";
        internal.drive = "/org/freedesktop/UDisks2/drives/Samsung";
        internal.device = "/dev/sda";
        internal.identity = at + "sda Samsung-1";
        internal.hintSystem = true;
        internal.mounts = {"/mnt/archive", "/mnt/games"};
        internal.filesystems = {at + "sda1", at + "sda2"};
        internal.volumes = {
            {at + "sda1", "/dev/sda1", "ext4", "", "a1", {"/mnt/archive"}, false},
            {at + "sda2", "/dev/sda2", "ext4", "", "a2", {"/mnt/games"}, false},
        };

        auto fake = fakeDisks({stick, internal});
        Places places(home.path());
        QTRY_VERIFY(!places.m_mounts.isRunning());

        const QList<Places::Mount> mounted{
            {"/run/media/me/Photos", "/dev/sdb1", "exfat", "Photos"},
            {"/run/media/me/Vault", "/dev/dm-1", "ext4", "Vault"},
            {"/mnt/archive", "/dev/sda1", "ext4", ""},
            {"/mnt/games", "/dev/sda2", "ext4", ""},
        };
        const QVariantList rows = Places::physicalDrives(Places::mountsForDisks({stick, internal}, mounted));
        places.m_devices = rows;

        // 1. Stale identity from a menu before a swap does nothing.
        places.eject("/run/media/me/Photos", "stale-identity");
        QVERIFY(fake->calls.isEmpty());

        // 2. Ejecting one partition of the USB stick leaves all its mounts, blocks
        //    duplicate ejects from its sibling row, unmounts all filesystems, locks
        //    LUKS, and ejects the drive.
        std::atomic<bool> inUnmount = false, proceed = false;
        fake->during = [&](const QString &method) {
            if (method == "unmount" && !inUnmount.exchange(true)) {
                while (!proceed)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        };
        QSignalSpy releasing(&places, &Places::releasing), failed(&places, &Places::failed);
        places.eject("/run/media/me/Photos", stick.identity);
        QTRY_VERIFY(inUnmount);
        // Sibling row click while eject is in flight must be ignored.
        places.eject("/run/media/me/Vault", stick.identity);
        proceed = true;
        QTRY_VERIFY(places.m_releasingIdentities.isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(releasing.count(), 2);
        QCOMPARE(releasing.at(0).at(0).toString(), QString("/run/media/me/Photos"));
        QCOMPARE(releasing.at(1).at(0).toString(), QString("/run/media/me/Vault"));
        QCOMPARE(fake->calls, (QStringList{"unmount " + at + "sdb1", "unmount " + at + "dm_2d1",
                                           "lock " + at + "sdb2", "eject " + at + "sdb"}));

        // 3. Unmounting one partition on a fixed disk leaves and unmounts ONLY that partition.
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->calls.clear();
        fake->during = nullptr;
        releasing.clear();
        places.eject("/mnt/archive", internal.identity);
        QTRY_VERIFY(places.m_releasingRoots.isEmpty());
        QCOMPARE(failed.count(), 0);
        QCOMPARE(releasing.count(), 1);
        QCOMPARE(releasing.at(0).at(0).toString(), QString("/mnt/archive"));
        QCOMPARE(fake->calls, QStringList{"unmount " + at + "sda1"});

        // 4. Busy unmount reports the partition name with an Unmount error message.
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->calls.clear();
        fake->refuse["unmount"] = "Something is still using it.";
        places.eject("/mnt/archive", internal.identity);
        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(), QString("Couldn't unmount archive: Something is still using it."));

        // 5. Swapping the stick during the first unmount aborts before touching
        //    later partitions, lock(), or eject().
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->calls.clear();
        fake->refuse.clear();
        fake->during = [&](const QString &method) {
            if (method == "unmount")
                fake->disks = {otherStick(), internal};
        };
        places.eject("/run/media/me/Photos", stick.identity);
        QTRY_COMPARE(failed.count(), 2);
        QCOMPARE(failed.at(1).at(0).toString(), QString("Couldn't eject Photos: The drive was changed or removed."));
        QCOMPARE(fake->calls, QStringList{"unmount " + at + "sdb1"});

        // 6. A disk that acquired a system mount since refresh is never released.
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->calls.clear();
        fake->during = nullptr;
        Disk nowSystem = stick;
        nowSystem.mounts << "/srv";
        fake->disks = {nowSystem, internal};
        places.eject("/run/media/me/Photos", stick.identity);
        QTRY_COMPARE(failed.count(), 3);
        QCOMPARE(failed.at(2).at(0).toString(), QString("Couldn't eject Photos: The drive was changed or removed."));
        QVERIFY(fake->calls.isEmpty());

        // 7. Nested mounts on the same ejectable drive unmount children before parents.
        QTRY_VERIFY(!places.m_mounts.isRunning());
        Disk nested = sanDisk();
        nested.mounts = {"/mnt/usb", "/mnt/usb/backup"};
        nested.filesystems = {at + "sdb1", at + "sdb2"};
        nested.volumes = {
            {at + "sdb1", "/dev/sdb1", "exfat", "USB", "u1", {"/mnt/usb"}, false},
            {at + "sdb2", "/dev/sdb2", "ext4", "Backup", "u2", {"/mnt/usb/backup"}, false},
        };
        fake->disks = {nested};
        fake->calls.clear();
        places.m_devices = Places::physicalDrives(Places::mountsForDisks(
            {nested}, {{"/mnt/usb", "/dev/sdb1", "exfat", "USB"}, {"/mnt/usb/backup", "/dev/sdb2", "ext4", "Backup"}}));
        places.eject("/mnt/usb", nested.identity);
        QTRY_VERIFY(places.m_releasingIdentities.isEmpty());
        QCOMPARE(failed.count(), 3);
        QCOMPARE(fake->calls, (QStringList{"unmount " + at + "sdb2", "unmount " + at + "sdb1", "eject " + at + "sdb"}));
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
                        signal mounted(string volume, string root, string identity, string volumeKey)
                        property string home: "/tmp"
                        property var places: [{ name: "Docs", path: win.docsPath, icon: "folder" }]
                        property var pinned: []
                        property var views: []
                        property var devices: []
                        function unpin(p) {}
                        function hideFromHome(p) {}
                        function mount(volume, identity, volumeKey) {}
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
                    // What the stand-in file work says a drop did (MoveAction, CopyAction, or IgnoreAction).
                    property int dropResult: Qt.MoveAction
                    property var leftHover: []
                    property var rightHover: []
                    property QtObject fileOps: QtObject {
                        function canDrop(urls, folder) { win.leftCalls = win.leftCalls.concat(["canDrop:" + folder]); return true }
                        function dropInto(urls, folder) { win.leftCalls = win.leftCalls.concat(["dropInto:" + folder]); return win.dropResult }
                        function hoverDrop(urls, folder) { win.leftHover = win.leftHover.concat(["hover:" + folder]) }
                        function leaveDrop(folder) { win.leftHover = win.leftHover.concat(["leave:" + folder]) }
                        function localPaths(urls) { return urls.map(u => u.toString().replace("file:" + "/" + "/", "")) }
                        function trash(paths) { win.leftCalls = win.leftCalls.concat(["trash:" + paths.join(",")]) }
                    }
                    property QtObject rightOps: QtObject {
                        function canDrop(urls, folder) { win.rightCalls = win.rightCalls.concat(["canDrop:" + folder]); return true }
                        function dropInto(urls, folder) { win.rightCalls = win.rightCalls.concat(["dropInto:" + folder]); return win.dropResult }
                        function hoverDrop(urls, folder) { win.rightHover = win.rightHover.concat(["hover:" + folder]) }
                        function leaveDrop(folder) { win.rightHover = win.rightHover.concat(["leave:" + folder]) }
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
                        signal mounted(string volume, string root, string identity, string volumeKey)
                        property string home: "/tmp"
                        property var places: [{ name: "Documents", path: win.docsPath, icon: "folder" }]
                        property var pinned: []
                        property var views: [{ name: "Trash", path: "trash:", icon: "trash" }]
                        property var devices: []
                        function mount(volume, identity, volumeKey) {}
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

            // What the drop told the app the files came from.
            Qt::DropAction answered = Qt::IgnoreAction;
            auto dropFileOn = [&](QQuickItem *row, Qt::DropActions offered = Qt::MoveAction, bool expectAccepted = true) {
                QMimeData data;
                data.setUrls({QUrl::fromLocalFile(samplePath)});
                const QPointF at = row->mapToItem(window->contentItem(), QPointF(row->width() / 2.0, row->height() / 2.0));
                QDragEnterEvent enter(at, offered, &data, Qt::LeftButton, Qt::NoModifier);
                QGuiApplication::sendEvent(window, &enter);
                QVERIFY(enter.isAccepted());
                QDropEvent drop(at, offered, &data, Qt::LeftButton, Qt::NoModifier);
                QGuiApplication::sendEvent(window, &drop);
                QCOMPARE(drop.isAccepted(), expectAccepted);
                answered = drop.dropAction();
            };

            dropFileOn(docsRow);
            QVERIFY2(window->property("leftCalls").toStringList().isEmpty(),
                     qPrintable(window->property("leftCalls").toStringList().join(", ")));
            QVERIFY(window->property("rightCalls").toStringList().contains("canDrop:" + docsPath));
            QVERIFY(window->property("rightCalls").toStringList().contains("dropInto:" + docsPath));
            // Moved, the source hears of a move.
            QCOMPARE(answered, Qt::MoveAction);

            // Copied (Ctrl held, or onto another drive), a source that
            // offers both hears of a copy, and one that offers only a move
            // hears that nothing was done to its files: it never removes
            // originals that were only copied.
            window->setProperty("dropResult", int(Qt::CopyAction));
            dropFileOn(docsRow, Qt::MoveAction | Qt::CopyAction);
            QCOMPARE(answered, Qt::CopyAction);
            dropFileOn(docsRow, Qt::MoveAction);
            QCOMPARE(answered, Qt::IgnoreAction);
            // Refused (e.g. busy), the drop is not accepted at all.
            window->setProperty("dropResult", int(Qt::IgnoreAction));
            dropFileOn(docsRow, Qt::MoveAction, false);
            window->setProperty("dropResult", int(Qt::MoveAction));
            dropFileOn(docsRow, Qt::MoveAction | Qt::CopyAction);
            QCOMPARE(answered, Qt::MoveAction);

            dropFileOn(trashRow);
            QVERIFY2(window->property("leftCalls").toStringList().isEmpty(),
                     qPrintable(window->property("leftCalls").toStringList().join(", ")));
            QVERIFY(window->property("rightCalls").toStringList().contains("trash:" + samplePath));

            // Switching panes mid-drag leaves the drop hint on the old FileOps
            // and transfers it to the newly active pane.
            window->setProperty("leftHover", QVariantList());
            window->setProperty("rightHover", QVariantList());
            {
                QMimeData data;
                data.setUrls({QUrl::fromLocalFile(samplePath)});
                const QPointF at = docsRow->mapToItem(window->contentItem(), QPointF(docsRow->width() / 2.0, docsRow->height() / 2.0));
                QDragEnterEvent enter(at, Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
                QGuiApplication::sendEvent(window, &enter);
                QVERIFY(enter.isAccepted());
                QCOMPARE(window->property("rightHover").toStringList(), QStringList{"hover:" + docsPath});
                sidebar->setProperty("pane", QVariant::fromValue<QObject *>(nullptr));
                QCOMPARE(window->property("rightHover").toStringList(),
                         QStringList({"hover:" + docsPath, "leave:" + docsPath}));
                QCOMPARE(window->property("leftHover").toStringList(), QStringList{"hover:" + docsPath});
                QDragLeaveEvent leave;
                QGuiApplication::sendEvent(window, &leave);
                QCOMPARE(window->property("leftHover").toStringList(),
                         QStringList({"hover:" + docsPath, "leave:" + docsPath}));
            }

            // Null pane falls back safely to context fileOps.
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

    void sidebarRecentsContextMenuOpensAtPointerAndClearsRecents()
    {
        QTemporaryDir home;
        Theme theme(home.filePath("theme"));
        FileOps fileOps;
        QQmlEngine engine;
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
                property var places: [{ name: "Documents", path: "/tmp/home/Documents", icon: "folder" }]
                property var pinned: []
                property var views: [
                    { path: "recent:", icon: "recent" },
                    { path: "/tmp/trash", icon: "trash" }
                ]
                property var devices: []
                signal failed(string message)
                signal mounted(string volume, string root, string identity, string volumeKey)
                function unpin(path) {}
                function hideFromHome(path) {}
                function pin(path) { return "" }
                function eject(path) {}
                function mount(volume, identity, volumeKey) {}
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/MockRecentsPlaces.qml"));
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
                property int cleared: 0
                width: 800; height: 600; visible: true
                LayoutMirroring.enabled: mirrored
                LayoutMirroring.childrenInherit: true

                QtObject {
                    id: mockBackend
                    property string path: "/tmp/home/Documents"
                    function navigate(p) { path = p }
                    function open(p) { path = p }
                    function showMessage(m) {}
                    function clearRecents() { win.cleared++ }
                }

                RowLayout {
                    anchors.fill: parent
                    spacing: 0
                    Sidebar {
                        id: sidebar
                        objectName: "sidebar"
                        target: mockBackend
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
        )", QUrl::fromLocalFile(sourceFolder() + "/SidebarRecentsMenuTest.qml"));

        for (const bool mirrored : {false, true}) {
            std::unique_ptr<QObject> root(component.createWithInitialProperties({{"mirrored", mirrored}}));
            QVERIFY2(root, qPrintable(component.errorString()));
            auto *window = qobject_cast<QQuickWindow *>(root.get());
            QVERIFY(QTest::qWaitForWindowExposed(window));

            auto *sidebar = root->findChild<QQuickItem *>("sidebar");
            QVERIFY(sidebar);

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

            QQuickItem *recentLoader = loaderFor("RecentMenu.qml");
            QQuickItem *recentsRow = rowNamed("Recents");
            QQuickItem *trashRow = rowNamed("Trash");
            QVERIFY(recentLoader && recentsRow && trashRow);
            QTRY_VERIFY(recentsRow->y() > 0 && trashRow->y() > recentsRow->y());

            // Right-clicking Trash does not open RecentMenu.
            const QPointF trashClick = trashRow->mapToItem(nullptr, QPointF(trashRow->width() / 2.0, trashRow->height() / 2.0));
            QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, trashClick.toPoint());
            QCoreApplication::processEvents();
            QVERIFY(!recentLoader->property("active").toBool());

            // Right-clicking Recents opens RecentMenu at the pointer, not offset to row midpoint.
            const qreal localX = mirrored ? recentsRow->width() - 32.0 : 32.0;
            const QPointF recentClick = recentsRow->mapToItem(nullptr, QPointF(localX, recentsRow->height() / 2.0));
            QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, recentClick.toPoint());
            QTRY_VERIFY(recentLoader->property("active").toBool());
            QObject *recentMenu = recentLoader->property("item").value<QObject *>();
            QVERIFY(recentMenu);
            QTRY_VERIFY(recentMenu->property("visible").toBool());
            QCOMPARE(recentMenu->property("parent").value<QQuickItem *>(), recentLoader);
            QCOMPARE(recentMenu->property("trackShift").toBool(), false);
            const QRectF r = menuBounds(recentMenu);
            QVERIFY2(std::abs((mirrored ? r.right() : r.left()) - recentClick.x()) <= 2.0,
                     qPrintable(QString("RecentMenu mirrored=%1 edge=%2 clickX=%3")
                                    .arg(mirrored).arg(mirrored ? r.right() : r.left()).arg(recentClick.x())));

            // Triggering "Clear Recents" calls target.clearRecents().
            QTest::keyClick(window, Qt::Key_Return);
            QTRY_VERIFY(!recentMenu->property("visible").toBool());
            QCOMPARE(root->property("cleared").toInt(), 1);

            // Keyboard shortcut on Recents opens beside the row; on Trash it does not.
            QVERIFY(QMetaObject::invokeMethod(sidebar, "focusSidebar"));
            const int viewsAt = sidebar->property("viewsAt").toInt();
            sidebar->setProperty("cursor", viewsAt + 1);
            QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
            QCoreApplication::processEvents();
            QVERIFY(!recentMenu->property("visible").toBool());

            sidebar->setProperty("cursor", viewsAt);
            QTest::keyClick(window, Qt::Key_F10, Qt::ShiftModifier);
            QTRY_VERIFY(recentMenu->property("visible").toBool());
            QVERIFY(QMetaObject::invokeMethod(recentMenu, "close"));
            QTRY_VERIFY(!recentMenu->property("visible").toBool());
        }
    }

    void unmountedDrivesListedAfterMountedOnes()
    {
        const QString at = "/org/freedesktop/UDisks2/block_devices/";
        const QString drv = "/org/freedesktop/UDisks2/drives/";
        Disks::Objects objects;

        // 1. Dual-boot system NVMe: ESP (/boot, HintIgnore), LUKS root (/),
        //    active swap, a mounted non-system Linux partition (unmount-only,
        //    never ejectable), and an unmounted Windows partition.
        objects[at + "nvme0n1"] = {{"Block", {{"Device", "/dev/nvme0n1"}, {"Drive", drv + "sys"}, {"Size", 1'000'000'000'000LL}, {"HintSystem", true}}},
                                   {"PartitionTable", {{"Type", "gpt"}}}};
        objects[at + "nvme0n1p1"] = {{"Block", {{"Device", "/dev/nvme0n1p1"}, {"Drive", drv + "sys"}, {"Size", 1'000'000'000LL}, {"IdUsage", "filesystem"}, {"HintIgnore", true}}},
                                     {"Partition", {{"Table", at + "nvme0n1"}}},
                                     {"Filesystem", {{"MountPoints", QStringList{"/boot"}}}}};
        objects[at + "nvme0n1p2"] = {{"Block", {{"Device", "/dev/nvme0n1p2"}, {"Drive", drv + "sys"}, {"Size", 500'000'000'000LL}, {"IdUsage", "crypto"}}},
                                     {"Partition", {{"Table", at + "nvme0n1"}}},
                                     {"Encrypted", {}}};
        objects[at + "dm_2d0"] = {{"Block", {{"Device", "/dev/dm-0"}, {"Drive", "/"}, {"Size", 499'000'000'000LL}, {"IdUsage", "filesystem"}, {"CryptoBackingDevice", at + "nvme0n1p2"}}},
                                  {"Filesystem", {{"MountPoints", QStringList{"/", "/home"}}}}};
        objects[at + "nvme0n1p3"] = {{"Block", {{"Device", "/dev/nvme0n1p3"}, {"Drive", drv + "sys"}, {"Size", 200'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdType", "ntfs"}, {"IdLabel", "Windows"}, {"HintSystem", true}}},
                                     {"Partition", {{"Table", at + "nvme0n1"}}},
                                     {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[at + "nvme0n1p4"] = {{"Block", {{"Device", "/dev/nvme0n1p4"}, {"Drive", drv + "sys"}, {"Size", 200'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdType", "ext4"}, {"IdLabel", "LinuxD"}, {"HintSystem", true}, {"Configuration", QStringList{"/home/linuxd"}}}},
                                     {"Partition", {{"Table", at + "nvme0n1"}}},
                                     {"Filesystem", {{"MountPoints", QStringList{"/run/media/me/LinuxD"}}}}};
        objects[at + "nvme0n1p5"] = {{"Block", {{"Device", "/dev/nvme0n1p5"}, {"Drive", drv + "sys"}, {"Size", 8'000'000'000LL}, {"IdUsage", "other"}, {"IdType", "swap"}}},
                                     {"Partition", {{"Table", at + "nvme0n1"}}},
                                     {"Swapspace", {{"Active", true}}}};
        // Separate noauto /boot entry in fstab with HintIgnore=false: still excluded.
        objects[at + "nvme0n1p6"] = {{"Block", {{"Device", "/dev/nvme0n1p6"}, {"Drive", drv + "sys"}, {"Size", 1'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "BootNoAuto"}, {"Configuration", QStringList{"/boot"}}}},
                                     {"Partition", {{"Table", at + "nvme0n1"}}},
                                     {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[drv + "sys"] = {{"Drive", {{"Id", "NVME-SYS"}, {"Model", "System NVMe"}}}};

        // 2. Secondary internal disk: two unlabeled unmounted partitions stay distinct
        //    as device names (including one configured for a non-system /mnt/archive fstab
        //    mount); HintIgnore recovery and LVM PV are excluded.
        objects[at + "sda"] = {{"Block", {{"Device", "/dev/sda"}, {"Drive", drv + "data"}, {"Size", 2'000'000'000'000LL}, {"HintSystem", true}}},
                               {"PartitionTable", {{"Type", "gpt"}}}};
        objects[at + "sda1"] = {{"Block", {{"Device", "/dev/sda1"}, {"Drive", drv + "data"}, {"Size", 500'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdType", "ext4"}, {"Configuration", QStringList{"/mnt/archive"}}}},
                                {"Partition", {{"Table", at + "sda"}}},
                                {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[at + "sda2"] = {{"Block", {{"Device", "/dev/sda2"}, {"Drive", drv + "data"}, {"Size", 500'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdType", "ext4"}}},
                                {"Partition", {{"Table", at + "sda"}}},
                                {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[at + "sda3"] = {{"Block", {{"Device", "/dev/sda3"}, {"Drive", drv + "data"}, {"Size", 500'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "RECOVERY"}, {"HintIgnore", true}}},
                                {"Partition", {{"Table", at + "sda"}}},
                                {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[at + "sda4"] = {{"Block", {{"Device", "/dev/sda4"}, {"Drive", drv + "data"}, {"Size", 500'000'000'000LL}, {"IdUsage", "raid"}, {"IdType", "LVM2_member"}}},
                                {"Partition", {{"Table", at + "sda"}}}};
        objects[drv + "data"] = {{"Drive", {{"Id", "SAMSUNG-DATA"}, {"Model", "Samsung 870 EVO"}}}};

        // 3. Removable USB stick: hybrid whole-disk PartitionTable+Filesystem ignored,
        //    mounted "Photos", and one unlabeled unmounted partition named after the drive.
        objects[at + "sdb"] = {{"Block", {{"Device", "/dev/sdb"}, {"Drive", drv + "usb"}, {"Size", 64'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "ISO"}}},
                               {"PartitionTable", {{"Type", "gpt"}}},
                               {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[at + "sdb1"] = {{"Block", {{"Device", "/dev/sdb1"}, {"Drive", drv + "usb"}, {"Size", 32'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "Photos"}}},
                                {"Partition", {{"Table", at + "sdb"}}},
                                {"Filesystem", {{"MountPoints", QStringList{"/run/media/me/Photos"}}}}};
        objects[at + "sdb2"] = {{"Block", {{"Device", "/dev/sdb2"}, {"Drive", drv + "usb"}, {"Size", 32'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdType", "ext4"}}},
                                {"Partition", {{"Table", at + "sdb"}}},
                                {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[drv + "usb"] = {{"Drive", {{"Id", "SANDISK-1"}, {"Vendor", "SanDisk"}, {"Model", "Ultra"}, {"Removable", true}, {"CanPowerOff", true}, {"ConnectionBus", "usb"}}}};

        // 4. LUKS stick: locked Encrypted skipped; unlocked unmounted Vault listed;
        //    unlocked unmounted partition with HintIgnore backing skipped.
        objects[at + "sdc"] = {{"Block", {{"Device", "/dev/sdc"}, {"Drive", drv + "luks"}, {"Size", 64'000'000'000LL}}}};
        objects[at + "sdc1"] = {{"Block", {{"Device", "/dev/sdc1"}, {"Drive", drv + "luks"}, {"Size", 16'000'000'000LL}, {"IdUsage", "crypto"}}},
                                {"Partition", {{"Table", at + "sdc"}}},
                                {"Encrypted", {}}};
        objects[at + "sdc2"] = {{"Block", {{"Device", "/dev/sdc2"}, {"Drive", drv + "luks"}, {"Size", 32'000'000'000LL}, {"IdUsage", "crypto"}}},
                                {"Partition", {{"Table", at + "sdc"}}},
                                {"Encrypted", {}}};
        objects[at + "dm_2d2"] = {{"Block", {{"Device", "/dev/dm-2"}, {"Drive", "/"}, {"Size", 31'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "Vault"}, {"CryptoBackingDevice", at + "sdc2"}}},
                                  {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[at + "sdc3"] = {{"Block", {{"Device", "/dev/sdc3"}, {"Drive", drv + "luks"}, {"Size", 1'000'000'000LL}, {"IdUsage", "crypto"}, {"HintIgnore", true}}},
                                {"Partition", {{"Table", at + "sdc"}}},
                                {"Encrypted", {}}};
        objects[at + "dm_2d3"] = {{"Block", {{"Device", "/dev/dm-3"}, {"Drive", "/"}, {"Size", 900'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "SecretIgnored"}, {"CryptoBackingDevice", at + "sdc3"}}},
                                  {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[drv + "luks"] = {{"Drive", {{"Id", "KINGSTON-1"}, {"Model", "Kingston"}, {"Removable", true}, {"CanPowerOff", true}}}};

        // 5. Ignored whole disk and empty reader (Size=0) are excluded.
        objects[at + "sdd"] = {{"Block", {{"Device", "/dev/sdd"}, {"Drive", drv + "ignored"}, {"Size", 16'000'000'000LL}, {"HintIgnore", true}}}};
        objects[at + "sdd1"] = {{"Block", {{"Device", "/dev/sdd1"}, {"Drive", drv + "ignored"}, {"Size", 15'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "Hidden"}}},
                                {"Partition", {{"Table", at + "sdd"}}},
                                {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[drv + "ignored"] = {{"Drive", {{"Id", "IGNORED-1"}, {"Model", "Hidden"}}}};
        objects[at + "sde"] = {{"Block", {{"Device", "/dev/sde"}, {"Drive", drv + "empty"}, {"Size", 0LL}, {"IdUsage", "filesystem"}}},
                               {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[drv + "empty"] = {{"Drive", {{"Id", "EMPTY-1"}, {"Model", "Reader"}}}};

        // 6. Race deduplication: UDisks reports MountPoints empty while QStorageInfo
        //    already sees /dev/sdf1 mounted -> must appear only once as mounted.
        objects[at + "sdf"] = {{"Block", {{"Device", "/dev/sdf"}, {"Drive", drv + "race"}, {"Size", 16'000'000'000LL}}}};
        objects[at + "sdf1"] = {{"Block", {{"Device", "/dev/sdf1"}, {"Drive", drv + "race"}, {"Size", 15'000'000'000LL}, {"IdUsage", "filesystem"}, {"IdLabel", "Transition"}}},
                                {"Partition", {{"Table", at + "sdf"}}},
                                {"Filesystem", {{"MountPoints", QStringList()}}}};
        objects[drv + "race"] = {{"Drive", {{"Id", "RACE-1"}, {"Model", "Race Stick"}, {"Removable", true}}}};

        const QList<Disk> disks = Disks::parse(objects);
        const QList<Places::Mount> mounted{
            {"/", "/dev/dm-0", "ext4", ""},
            {"/boot", "/dev/nvme0n1p1", "vfat", "EFI"},
            {"/run/media/me/LinuxD", "/dev/nvme0n1p4", "ext4", "LinuxD"},
            {"/run/media/me/Photos", "/dev/sdb1", "exfat", "Photos"},
            {"/run/media/me/Transition", "/dev/sdf1", "ext4", "Transition"},
        };

        const QVariantList rows = Places::physicalDrives(Places::mountsForDisks(disks, mounted, "/dev/dm-0"));
        QCOMPARE(rows.size(), 8);

        // Mounted rows first: LinuxD (unmount only on system NVMe), Photos (eject), Transition (extra mounted).
        QCOMPARE(rows.at(0).toMap().value("name").toString(), QString("LinuxD"));
        QCOMPARE(rows.at(0).toMap().value("path").toString(), QString("/run/media/me/LinuxD"));
        QCOMPARE(rows.at(0).toMap().value("release").toString(), QString("unmount"));
        QVERIFY(!rows.at(0).toMap().contains("volume"));

        QCOMPARE(rows.at(1).toMap().value("name").toString(), QString("Photos"));
        QCOMPARE(rows.at(1).toMap().value("release").toString(), QString("eject"));
        QVERIFY(!rows.at(1).toMap().contains("volume"));

        QCOMPARE(rows.at(2).toMap().value("name").toString(), QString("Transition"));
        QCOMPARE(rows.at(2).toMap().value("path").toString(), QString("/run/media/me/Transition"));

        // Unmounted rows follow: Windows (on system NVMe), sda1, sda2, SanDisk Ultra (sdb2), Vault (dm-2).
        auto expectUnmounted = [&](int idx, const QString &name, const QString &volume) {
            const QVariantMap row = rows.at(idx).toMap();
            QCOMPARE(row.value("name").toString(), name);
            QCOMPARE(row.value("path").toString(), QString());
            QCOMPARE(row.value("release").toString(), QString());
            QCOMPARE(row.value("free").toLongLong(), -1);
            QCOMPARE(row.value("volume").toString(), volume);
            QVERIFY(!row.value("identity").toString().isEmpty());
        };
        expectUnmounted(3, "Windows", at + "nvme0n1p3");
        expectUnmounted(4, "sda1", at + "sda1");
        expectUnmounted(5, "sda2", at + "sda2");
        expectUnmounted(6, "SanDisk Ultra", at + "sdb2");
        expectUnmounted(7, "Vault", at + "dm_2d2");

        // physicalDrives also puts mounted rows before unmounted regardless of input order
        // and filters loop, zram, usb bus nodes, and duplicates.
        Places::Mount unmountedDup{"", "/dev/sdb1", "exfat", "Photos"};
        unmountedDup.filesystem = at + "sdb1";
        Places::Mount unmountedBackup{"", "/dev/sda1", "ext4", "Backup"};
        unmountedBackup.filesystem = at + "sda1";
        Places::Mount unmountedLoop{"", "/dev/loop3", "squashfs", "Snap"};
        unmountedLoop.filesystem = at + "loop3";
        Places::Mount unmountedZram{"", "/dev/zram0", "ext4", "Swap"};
        unmountedZram.filesystem = at + "zram0";
        Places::Mount unmountedBus{"", "/dev/bus/usb/001/002", "", "Phone"};
        unmountedBus.filesystem = at + "usb1";
        Places::Mount mountedPhotos{"/run/media/me/Photos", "/dev/sdb1", "exfat", "Photos"};
        mountedPhotos.canEject = true;
        const QVariantList ordered = Places::physicalDrives(
            {unmountedDup, unmountedBackup, unmountedBackup, unmountedLoop, unmountedZram, unmountedBus, mountedPhotos});
        QCOMPARE(ordered.size(), 2);
        QCOMPARE(ordered.at(0).toMap().value("name").toString(), QString("Photos"));
        QCOMPARE(ordered.at(0).toMap().value("path").toString(), QString("/run/media/me/Photos"));
        QCOMPARE(ordered.at(1).toMap().value("name").toString(), QString("Backup"));
        QCOMPARE(ordered.at(1).toMap().value("volume").toString(), at + "sda1");
    }

    void disksDecodeUdisksFstabConfigurationOverDBus()
    {
        // Round-trip real UDisks2 GetManagedObjects D-Bus wire types
        // (a{oa{sa{sv}}}, QDBusObjectPath, NUL-terminated ay, aay MountPoints,
        // and a(sa{sv}) Block.Configuration with fstab/crypttab entries) over a
        // real peer-to-peer D-Bus connection and verify fstab system mounts
        // (like noauto /boot) are decoded and hidden when unmounted while
        // non-system and mounted partitions stay visible.
        const QString at = "/org/freedesktop/UDisks2/block_devices/";
        const QString drv = "/org/freedesktop/UDisks2/drives/";
        const QString blockIface = "org.freedesktop.UDisks2.Block";
        const QString partIface = "org.freedesktop.UDisks2.Partition";
        const QString fsIface = "org.freedesktop.UDisks2.Filesystem";
        const QString driveIface = "org.freedesktop.UDisks2.Drive";

        auto nul = [](const char *s) { return QByteArray(s, qstrlen(s) + 1); };
        auto fstabEntry = [&](const char *dir) {
            return UDisksConfigItem{"fstab", {{"dir", nul(dir)}, {"opts", nul("noauto")}}};
        };

        UDisksManagedObjects wire;
        wire[QDBusObjectPath(drv + "nvme")] = {
            {driveIface, {{"Id", "NVME-WIRE"}, {"Model", "Wire NVMe"}}},
        };
        wire[QDBusObjectPath(at + "nvme0n1")] = {
            {blockIface, {{"Device", nul("/dev/nvme0n1")},
                          {"Drive", QVariant::fromValue(QDBusObjectPath(drv + "nvme"))},
                          {"Size", 1'000'000'000'000LL},
                          {"HintSystem", true}}},
            {"org.freedesktop.UDisks2.PartitionTable", {{"Type", "gpt"}}},
        };
        // Unmounted noauto /boot with HintIgnore=false: decoded from a(sa{sv}) and hidden.
        wire[QDBusObjectPath(at + "nvme0n1p1")] = {
            {blockIface, {{"Device", nul("/dev/nvme0n1p1")},
                          {"Drive", QVariant::fromValue(QDBusObjectPath(drv + "nvme"))},
                          {"Size", 1'000'000'000LL},
                          {"IdUsage", "filesystem"},
                          {"IdLabel", "BootNoAuto"},
                          {"HintIgnore", false},
                          {"Configuration", QVariant::fromValue(UDisksConfiguration{fstabEntry("/boot")})}}},
            {partIface, {{"Table", QVariant::fromValue(QDBusObjectPath(at + "nvme0n1"))}}},
            {fsIface, {{"MountPoints", QVariant::fromValue(QByteArrayList{})}}},
        };
        // Unmounted non-system /mnt/data plus a non-fstab crypttab entry: kept and visible.
        wire[QDBusObjectPath(at + "nvme0n1p2")] = {
            {blockIface, {{"Device", nul("/dev/nvme0n1p2")},
                          {"Drive", QVariant::fromValue(QDBusObjectPath(drv + "nvme"))},
                          {"Size", 200'000'000'000LL},
                          {"IdUsage", "filesystem"},
                          {"IdLabel", "Data"},
                          {"HintIgnore", false},
                          {"Configuration", QVariant::fromValue(UDisksConfiguration{
                              {"crypttab", {{"name", nul("ignored")}}},
                              fstabEntry("/mnt/data"),
                          })}}},
            {partIface, {{"Table", QVariant::fromValue(QDBusObjectPath(at + "nvme0n1"))}}},
            {fsIface, {{"MountPoints", QVariant::fromValue(QByteArrayList{})}}},
        };
        // Mounted at /run/media/me/Archive even though fstab mentions /home/archive: stays visible.
        wire[QDBusObjectPath(at + "nvme0n1p3")] = {
            {blockIface, {{"Device", nul("/dev/nvme0n1p3")},
                          {"Drive", QVariant::fromValue(QDBusObjectPath(drv + "nvme"))},
                          {"Size", 200'000'000'000LL},
                          {"IdUsage", "filesystem"},
                          {"IdLabel", "Archive"},
                          {"HintIgnore", false},
                          {"Configuration", QVariant::fromValue(UDisksConfiguration{fstabEntry("/home/archive")})}}},
            {partIface, {{"Table", QVariant::fromValue(QDBusObjectPath(at + "nvme0n1"))}}},
            {fsIface, {{"MountPoints", QVariant::fromValue(QByteArrayList{nul("/run/media/me/Archive")})}}},
        };

        const Disks::Objects decoded = decodeManagedObjectsOverDBus(wire);
        QCOMPARE(decoded.value(at + "nvme0n1p1").value("Block").value("Configuration").toStringList(),
                 QStringList{"/boot"});
        QCOMPARE(decoded.value(at + "nvme0n1p2").value("Block").value("Configuration").toStringList(),
                 QStringList{"/mnt/data"});
        QCOMPARE(decoded.value(at + "nvme0n1p3").value("Block").value("Configuration").toStringList(),
                 QStringList{"/home/archive"});
        QCOMPARE(decoded.value(at + "nvme0n1p3").value("Filesystem").value("MountPoints").toStringList(),
                 QStringList{"/run/media/me/Archive"});

        const QList<Disk> disks = Disks::parse(decoded);
        QCOMPARE(disks.size(), 1);
        const QList<Places::Mount> mounted{
            {"/run/media/me/Archive", "/dev/nvme0n1p3", "ext4", "Archive"},
        };
        const QVariantList rows = Places::physicalDrives(Places::mountsForDisks(disks, mounted));
        QCOMPARE(rows.size(), 2);
        QCOMPARE(rows.at(0).toMap().value("name").toString(), QString("Archive"));
        QCOMPARE(rows.at(0).toMap().value("path").toString(), QString("/run/media/me/Archive"));
        QCOMPARE(rows.at(1).toMap().value("name").toString(), QString("Data"));
        QCOMPARE(rows.at(1).toMap().value("path").toString(), QString());
        QCOMPARE(rows.at(1).toMap().value("volume").toString(), at + "nvme0n1p2");
    }

    void placesMountThroughUDisks()
    {
        QTemporaryDir home;
        const QString at = "/org/freedesktop/UDisks2/block_devices/";

        Disk stick = sanDisk();
        stick.mounts = {"/run/media/me/Photos"};
        stick.filesystems = {at + "sdb1"};
        stick.volumes = {
            {at + "sdb1", "/dev/sdb1", "exfat", "Photos", "u1", {"/run/media/me/Photos"}, false},
            {at + "sdb2", "/dev/sdb2", "ext4", "Backup", "u2", {}, false},
        };

        // Dual-boot system NVMe with an unmounted Windows partition and mounted root.
        Disk sysDisk;
        sysDisk.block = at + "nvme0n1";
        sysDisk.drive = "/org/freedesktop/UDisks2/drives/sys";
        sysDisk.device = "/dev/nvme0n1";
        sysDisk.identity = at + "nvme0n1 NVME-SYS";
        sysDisk.hintSystem = true;
        sysDisk.mounts = {"/", "/run/media/me/LinuxD"};
        sysDisk.filesystems = {at + "nvme0n1p2", at + "nvme0n1p4"};
        sysDisk.volumes = {
            {at + "nvme0n1p2", "/dev/nvme0n1p2", "ext4", "", "r1", {"/"}, false},
            {at + "nvme0n1p3", "/dev/nvme0n1p3", "ntfs", "Windows", "w1", {}, false},
            {at + "nvme0n1p4", "/dev/nvme0n1p4", "ext4", "LinuxD", "l1", {"/run/media/me/LinuxD"}, false},
        };

        auto fake = fakeDisks({stick, sysDisk});
        fake->mountPoints[at + "sdb2"] = "/run/media/me/Backup";
        fake->mountPoints[at + "nvme0n1p3"] = "/run/media/me/Windows";

        Places places(home.path());
        QTRY_VERIFY(!places.m_mounts.isRunning());

        const QList<Places::Mount> mounted{
            {"/run/media/me/Photos", "/dev/sdb1", "exfat", "Photos"},
            {"/run/media/me/LinuxD", "/dev/nvme0n1p4", "ext4", "LinuxD"},
        };
        const QVariantList rows = Places::physicalDrives(Places::mountsForDisks({stick, sysDisk}, mounted));
        places.m_devices = rows;

        QSignalSpy mountedSpy(&places, &Places::mounted);
        QSignalSpy failedSpy(&places, &Places::failed);
        QSignalSpy mountingSpy(&places, &Places::mountingChanged);

        // 1. Mounts an unmounted partition, deduplicates repeat clicks while in flight,
        //    blocks sibling eject while mounting, and emits mountingChanged + mounted(vol, root, id, key).
        auto inMount = std::make_shared<std::atomic<bool>>(false);
        auto proceed = std::make_shared<std::atomic<bool>>(false);
        auto workerDone = std::make_shared<std::atomic<bool>>(true);
        const auto releaseWorker = qScopeGuard([&] {
            *proceed = true;
            QElapsedTimer timer;
            timer.start();
            while (!*workerDone && timer.elapsed() < 2000)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        });
        fake->during = [inMount, proceed, workerDone](const QString &method) {
            if (method == "mount" && !inMount->exchange(true)) {
                *workerDone = false;
                QElapsedTimer timer;
                timer.start();
                while (!*proceed && timer.elapsed() < 2000)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                *workerDone = true;
            }
        };
        const QString sdb2Key = "\nu2";
        places.mount(at + "sdb2", stick.identity, sdb2Key);
        QTRY_VERIFY(*inMount);
        QCOMPARE(places.mounting(),
                 (QVariantMap{{at + "sdb2", QVariantMap{{"identity", stick.identity}, {"volumeKey", sdb2Key}}}}));
        QVERIFY(mountingSpy.count() >= 1);
        // Repeat mount click for the same identity+volumeKey and whole-disk eject while mount is in flight are ignored.
        places.mount(at + "sdb2", stick.identity, sdb2Key);
        places.eject("/run/media/me/Photos", stick.identity);
        // Stale identity or mismatched volumeKey against an in-flight mount at the same object path
        // resolves empty immediately instead of joining the active mount.
        places.mount(at + "sdb2", "stale-identity", sdb2Key);
        QCOMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString());
        QCOMPARE(mountedSpy.at(0).at(2).toString(), QString("stale-identity"));
        places.mount(at + "sdb2", stick.identity, at + "other-luks\nu9");
        QCOMPARE(mountedSpy.count(), 2);
        QCOMPARE(mountedSpy.at(1).at(1).toString(), QString());
        QCOMPARE(mountedSpy.at(1).at(3).toString(), at + "other-luks\nu9");
        // Exclusive disk write (format) on the same disk is serialized against the in-flight mount.
        std::atomic<bool> cancelled = false;
        const Disks::WorkResult blockedFormat = fake->formatDisk(stick, "exfat", "Photos", cancelled);
        QCOMPARE(blockedFormat.error, QString("Something is still using it."));
        *proceed = true;
        QTRY_COMPARE(mountedSpy.count(), 3);
        QCOMPARE(mountedSpy.at(2).at(0).toString(), at + "sdb2");
        QCOMPARE(mountedSpy.at(2).at(1).toString(), QString("/run/media/me/Backup"));
        QCOMPARE(mountedSpy.at(2).at(2).toString(), stick.identity);
        QCOMPARE(mountedSpy.at(2).at(3).toString(), sdb2Key);
        QVERIFY(places.mounting().isEmpty());
        QCOMPARE(failedSpy.count(), 0);
        QCOMPARE(fake->calls, QStringList{"mount " + at + "sdb2"});

        // 1b. Sidebar mount refuses while an exclusive write hold (format/burn) is active on the
        //     same physical disk, even if the disk's partition-UUID identity changed mid-format.
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->calls.clear();
        fake->during = nullptr;
        mountedSpy.clear();
        failedSpy.clear();
        {
            const Disks::Hold writeHold = Disks::acquire(Disks::activityKey(stick), Disks::Activity::Write);
            QVERIFY(bool(writeHold));
            // Simulate a refreshed row whose identity changed when another partition was wiped.
            Disk reformatted = stick;
            reformatted.identity = stick.block + " changed-partition-uuid";
            places.m_devices = Places::physicalDrives(Places::mountsForDisks({reformatted}, mounted));
            places.mount(at + "sdb2", reformatted.identity, sdb2Key);
            QCOMPARE(mountedSpy.count(), 1);
            QCOMPARE(mountedSpy.at(0).at(1).toString(), QString());
            QCOMPARE(failedSpy.count(), 1);
            QCOMPARE(failedSpy.at(0).at(0).toString(), QString("Couldn't mount Backup: Something is still using it."));
            QVERIFY(fake->calls.isEmpty());
        }

        // 1bb. formatDisk refreshes mount state and eligibility after acquiring its write hold:
        //      a newly mounted data partition is unmounted before wiping, while a disk that
        //      gained a system mount is refused without unmounting anything.
        {
            Disk staleSnapshot = stick;
            Disk freshlyMounted = stick;
            freshlyMounted.mounts << "/run/media/me/Backup";
            freshlyMounted.filesystems << at + "sdb2";
            freshlyMounted.volumes[1].mounts = {"/run/media/me/Backup"};
            fake->disks = {freshlyMounted, sysDisk};
            fake->calls.clear();
            const Disks::WorkResult formatted = fake->formatDisk(staleSnapshot, "exfat", "Photos", cancelled);
            QVERIFY(formatted.completed);
            QVERIFY(formatted.error.isEmpty());
            QVERIFY(fake->calls.contains("unmount " + at + "sdb1"));
            QVERIFY(fake->calls.contains("unmount " + at + "sdb2"));

            Disk gainedSystem = stick;
            gainedSystem.mounts << "/boot";
            gainedSystem.filesystems << at + "sdb2";
            fake->disks = {gainedSystem, sysDisk};
            fake->calls.clear();
            const Disks::WorkResult refusedSystem = fake->formatDisk(staleSnapshot, "exfat", "Photos", cancelled);
            QVERIFY(!refusedSystem.completed);
            QCOMPARE(refusedSystem.error, QString("The drive was changed or removed."));
            QVERIFY(fake->calls.isEmpty());

            fake->disks = {stick, sysDisk};
        }

        // 1c. If the drive mounted (e.g. via automounter) and refreshed before choosing Mount
        //     from an open DriveMenu, resolve the mounted row for the same identity+volumeKey,
        //     but never open a replacement disk or reused dm-N LUKS volume.
        fake->calls.clear();
        mountedSpy.clear();
        failedSpy.clear();
        places.m_devices = {QVariantMap{{"name", "Backup"}, {"path", "/run/media/me/Backup"},
                                        {"icon", "drive"}, {"release", "eject"}, {"free", qint64(1024)},
                                        {"identity", stick.identity}, {"disk", Disks::activityKey(stick)},
                                        {"filesystem", at + "sdb2"}, {"volumeKey", sdb2Key}}};
        places.mount(at + "sdb2", stick.identity, sdb2Key);
        QCOMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString("/run/media/me/Backup"));
        QCOMPARE(mountedSpy.at(0).at(2).toString(), stick.identity);
        QCOMPARE(failedSpy.count(), 0);
        QVERIFY(fake->calls.isEmpty());

        mountedSpy.clear();
        places.mount(at + "sdb2", "old-stick-identity", sdb2Key);
        QCOMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString());
        QCOMPARE(mountedSpy.at(0).at(2).toString(), QString("old-stick-identity"));
        QCOMPARE(failedSpy.count(), 0);
        QVERIFY(fake->calls.isEmpty());

        // 1d. Reused dm-N on the same disk (one LUKS partition locked, another unlocked at dm-2
        //     with unchanged Disk::identity): stale volumeKey refuses to mount the wrong volume.
        QTRY_VERIFY(!places.m_mounts.isRunning());
        Disk luksStick = stick;
        luksStick.volumes = {
            {at + "dm_2d2", "/dev/dm-2", "ext4", "VaultA", "uuid-a", {}, false, at + "sdb1"},
        };
        places.m_devices = Places::physicalDrives(Places::mountsForDisks({luksStick}, {}));
        Disk swappedLuks = luksStick;
        swappedLuks.volumes = {
            {at + "dm_2d2", "/dev/dm-2", "ext4", "VaultB", "uuid-b", {}, false, at + "sdb2"},
        };
        fake->disks = {swappedLuks, sysDisk};
        fake->calls.clear();
        mountedSpy.clear();
        failedSpy.clear();
        places.mount(at + "dm_2d2", luksStick.identity, at + "sdb1\nuuid-a");
        QTRY_COMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString());
        QCOMPARE(failedSpy.count(), 1);
        QCOMPARE(failedSpy.at(0).at(0).toString(), QString("Couldn't mount VaultA: The drive was changed or removed."));
        QVERIFY(fake->calls.isEmpty());
        fake->disks = {stick, sysDisk};

        // 2. Stale identity mismatch does nothing and resolves mounted(vol, "").
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->calls.clear();
        fake->during = nullptr;
        mountedSpy.clear();
        places.mount(at + "sdb2", "stale-identity");
        QCOMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString());
        QVERIFY(fake->calls.isEmpty());

        // 3. Missing row reports "%1 is no longer there." and emits mounted(vol, "").
        mountedSpy.clear();
        failedSpy.clear();
        places.mount(at + "sdz9", stick.identity);
        QCOMPARE(failedSpy.count(), 1);
        QCOMPARE(failedSpy.at(0).at(0).toString(), QString("sdz9 is no longer there."));
        QCOMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString());

        // 4. Already-mounted volume returns its shortest mount path directly without calling mount().
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        Disk alreadyMounted = stick;
        alreadyMounted.volumes[1].mounts = {"/run/media/me/Backup/sub", "/run/media/me/Backup"};
        fake->disks = {alreadyMounted, sysDisk};
        fake->calls.clear();
        mountedSpy.clear();
        failedSpy.clear();
        places.mount(at + "sdb2", stick.identity);
        QTRY_COMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString("/run/media/me/Backup"));
        QCOMPARE(failedSpy.count(), 0);
        QVERIFY(fake->calls.isEmpty());

        // 5. Fallback mount point lookup when disks->mount() succeeds without filling mountPoint
        //    (e.g. AlreadyMounted race).
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->disks = {stick, sysDisk};
        fake->mountPoints.remove(at + "sdb2");
        fake->during = [&](const QString &method) {
            if (method == "mount")
                fake->disks[0].volumes[1].mounts = {"/run/media/me/Fallback"};
        };
        fake->calls.clear();
        mountedSpy.clear();
        places.mount(at + "sdb2", stick.identity);
        QTRY_COMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString("/run/media/me/Fallback"));
        QCOMPARE(failedSpy.count(), 0);

        // 6. Refused mount emits failed("Couldn't mount Backup: ...") and mounted(vol, "").
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->disks = {stick, sysDisk};
        fake->during = nullptr;
        fake->refuse["mount"] = "Permission was refused.";
        mountedSpy.clear();
        failedSpy.clear();
        places.mount(at + "sdb2", stick.identity);
        QTRY_COMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString());
        QCOMPARE(failedSpy.count(), 1);
        QCOMPARE(failedSpy.at(0).at(0).toString(), QString("Couldn't mount Backup: Permission was refused."));

        // 7. Swapped disk before mount starts reports "The drive was changed or removed."
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->refuse.clear();
        fake->disks = {otherStick(), sysDisk};
        fake->calls.clear();
        mountedSpy.clear();
        failedSpy.clear();
        places.mount(at + "sdb2", stick.identity);
        QTRY_COMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString());
        QCOMPARE(failedSpy.count(), 1);
        QCOMPARE(failedSpy.at(0).at(0).toString(), QString("Couldn't mount Backup: The drive was changed or removed."));
        QVERIFY(fake->calls.isEmpty());

        // 8. Dual-boot partition on the system NVMe mounts AND unmounts cleanly without
        //    touching the system partition.
        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->disks = {stick, sysDisk};
        fake->mountPoints[at + "nvme0n1p3"] = "/run/media/me/Windows";
        fake->calls.clear();
        mountedSpy.clear();
        failedSpy.clear();
        places.mount(at + "nvme0n1p3", sysDisk.identity);
        QTRY_COMPARE(mountedSpy.count(), 1);
        QCOMPARE(mountedSpy.at(0).at(1).toString(), QString("/run/media/me/Windows"));
        QCOMPARE(failedSpy.count(), 0);
        QCOMPARE(fake->calls, QStringList{"mount " + at + "nvme0n1p3"});

        QTRY_VERIFY(!places.m_mounts.isRunning());
        places.m_devices = rows;
        fake->calls.clear();
        places.eject("/run/media/me/LinuxD", sysDisk.identity);
        QTRY_VERIFY(places.m_releasingRoots.isEmpty());
        QCOMPARE(failedSpy.count(), 0);
        QCOMPARE(fake->calls, QStringList{"unmount " + at + "nvme0n1p4"});
    }

    void sidebarUnmountedDriveMountingAndMenu()
    {
        QTemporaryDir dir;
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
                width: 600; height: 480; visible: true
                property var mountCalls: []
                property var mountIdentities: []
                property var driveAtCalls: []
                property QtObject fileOps: QtObject {
                    function driveAt(p) {
                        win.driveAtCalls = win.driveAtCalls.concat([p])
                        return { id: "disk-1" }
                    }
                    function canDrop() { return false }
                    function localPaths() { return [] }
                }
                property QtObject places: QtObject {
                    signal failed(string message)
                    signal mounted(string volume, string root, string identity, string volumeKey)
                    property var mounting: ({})
                    property string home: "/tmp/home"
                    property var places: [
                        { name: "Documents", path: "/tmp/home/Documents", icon: "folder" }
                    ]
                    property var pinned: []
                    property var views: []
                    property var devices: [
                        { name: "USB Drive", path: "/run/media/me/USB", icon: "drive", release: "eject", free: 2 * 1024 * 1024 * 1024, identity: "usb-1" },
                        { name: "Backup", path: "", icon: "drive", release: "", free: -1, identity: "disk-1", volume: "/org/freedesktop/UDisks2/block_devices/sda1" }
                    ]
                    function mount(volume, identity, volumeKey) {
                        win.mountCalls = win.mountCalls.concat([volume])
                        win.mountIdentities = win.mountIdentities.concat([identity || ""])
                    }
                    function eject(path, identity) {}
                    function unpin(path) {}
                    function hideFromHome(path) {}
                }
                property QtObject plugins: QtObject {
                    property var sections: []
                    property var marks: ({})
                }
                Component {
                    id: paneFactory
                    QtObject {
                        id: p
                        property var started: []
                        property var navigated: []
                        property string currentPath: "/etc"
                        property var paneFileOps: win.fileOps
                        property string viewMode: "list"
                        property var currentSort: ({ glyph: "sort-name", tip: "Sorted by name" })
                        property var sortOrders: []
                        property QtObject paneBackend: QtObject {
                            property string path: p.currentPath
                            function navigate(to) {
                                p.currentPath = to
                                p.navigated = p.navigated.concat([to])
                            }
                            function showMessage(m) {}
                        }
                        function startAt(to) { p.started = p.started.concat([to]) }
                        function focusView() {}
                    }
                }
                property var leftPane: paneFactory.createObject(win)
                property var rightPane: paneFactory.createObject(win)
                property var backend: leftPane.paneBackend
                Sidebar {
                    id: sidebar
                    objectName: "sidebar"
                    width: 220; height: parent.height
                    pane: win.leftPane
                }
                function makeEphemeralPane() { return paneFactory.createObject(win) }
                function pendingVolumes() { return sidebar.pendingMounts.map(m => m.volume) }
                function driveMenuLoader() {
                    return Array.from(sidebar.children).find(c => c.source && String(c.source).endsWith("DriveMenu.qml"))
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
            }
        )", QUrl::fromLocalFile(sourceFolder() + "/SidebarUnmountedDriveTest.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY(root);
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowExposed(window));

        auto *sidebar = window->findChild<QQuickItem *>("sidebar");
        auto *places = root->property("places").value<QObject *>();
        auto *leftPane = root->property("leftPane").value<QObject *>();
        auto *rightPane = root->property("rightPane").value<QObject *>();
        QVERIFY(sidebar && places && leftPane && rightPane);

        const QString vol1 = "/org/freedesktop/UDisks2/block_devices/sda1";
        const QString vol2 = "/org/freedesktop/UDisks2/block_devices/sdb1";
        const QVariantMap unmountedDrive{
            {"name", "Backup"}, {"path", ""}, {"icon", "drive"}, {"release", ""}, {"free", -1}, {"identity", "disk-1"}, {"volume", vol1}
        };
        const QVariantMap secondUnmountedDrive{
            {"name", "Archive"}, {"path", ""}, {"icon", "drive"}, {"release", ""}, {"free", -1}, {"identity", "disk-2"}, {"volume", vol2}
        };
        auto pendingVolumes = [&]() -> QStringList {
            QVariant out;
            QMetaObject::invokeMethod(root.get(), "pendingVolumes", Q_RETURN_ARG(QVariant, out));
            return out.toStringList();
        };

        // 1. Delayed mounted() navigates the requesting pane after sidebar.pane switches in split view,
        //    even if the other pane navigates from the sidebar while the mount is in flight.
        QVERIFY(QMetaObject::invokeMethod(sidebar, "openDrive", Q_ARG(QVariant, unmountedDrive)));
        QCOMPARE(root->property("mountCalls").toStringList(), QStringList({vol1}));
        QCOMPARE(root->property("mountIdentities").toStringList(), QStringList({"disk-1"}));
        QCOMPARE(pendingVolumes(), QStringList({vol1}));
        sidebar->setProperty("pane", QVariant::fromValue(rightPane));
        QVERIFY(QMetaObject::invokeMethod(sidebar, "go", Q_ARG(QVariant, QString("/tmp/home/Documents"))));
        QCOMPARE(pendingVolumes(), QStringList({vol1}));
        // A completion for a replacement disk at the same object path must not open in the old pane.
        QVERIFY(QMetaObject::invokeMethod(places, "mounted",
                                          Q_ARG(QString, vol1), Q_ARG(QString, "/run/media/me/WrongStick"),
                                          Q_ARG(QString, "disk-replacement"), Q_ARG(QString, "")));
        QVERIFY(leftPane->property("navigated").toStringList().isEmpty());
        QCOMPARE(pendingVolumes(), QStringList({vol1}));
        QVERIFY(QMetaObject::invokeMethod(places, "mounted",
                                          Q_ARG(QString, vol1), Q_ARG(QString, "/run/media/me/Backup"),
                                          Q_ARG(QString, "disk-1"), Q_ARG(QString, "")));
        QCOMPARE(leftPane->property("started").toStringList(), QStringList({"/run/media/me/Backup"}));
        QCOMPARE(leftPane->property("navigated").toStringList(), QStringList({"/run/media/me/Backup"}));
        QCOMPARE(rightPane->property("started").toStringList(), QStringList({"/tmp/home/Documents"}));
        QCOMPARE(rightPane->property("navigated").toStringList(), QStringList({"/tmp/home/Documents"}));
        QVERIFY(pendingVolumes().isEmpty());

        // 1b. Concurrent mounts in two split panes stay independent and each opens in its own pane.
        sidebar->setProperty("pane", QVariant::fromValue(leftPane));
        QVERIFY(QMetaObject::invokeMethod(sidebar, "openDrive", Q_ARG(QVariant, unmountedDrive)));
        sidebar->setProperty("pane", QVariant::fromValue(rightPane));
        QVERIFY(QMetaObject::invokeMethod(sidebar, "openDrive", Q_ARG(QVariant, secondUnmountedDrive)));
        QCOMPARE(pendingVolumes(), QStringList({vol1, vol2}));
        QVERIFY(QMetaObject::invokeMethod(places, "mounted",
                                          Q_ARG(QString, vol2), Q_ARG(QString, "/run/media/me/Archive"),
                                          Q_ARG(QString, "disk-2"), Q_ARG(QString, "")));
        QCOMPARE(rightPane->property("navigated").toStringList(),
                 QStringList({"/tmp/home/Documents", "/run/media/me/Archive"}));
        QCOMPARE(leftPane->property("navigated").toStringList(), QStringList({"/run/media/me/Backup"}));
        QCOMPARE(pendingVolumes(), QStringList({vol1}));
        QVERIFY(QMetaObject::invokeMethod(places, "mounted",
                                          Q_ARG(QString, vol1), Q_ARG(QString, "/run/media/me/BackupA"),
                                          Q_ARG(QString, "disk-1"), Q_ARG(QString, "")));
        QCOMPARE(leftPane->property("navigated").toStringList(),
                 QStringList({"/run/media/me/Backup", "/run/media/me/BackupA"}));
        QVERIFY(pendingVolumes().isEmpty());

        // 2. Delayed mounted() does NOT hijack surviving pane when requesting pane is destroyed.
        QVariant ephemeralVar;
        QVERIFY(QMetaObject::invokeMethod(root.get(), "makeEphemeralPane", Q_RETURN_ARG(QVariant, ephemeralVar)));
        QPointer<QObject> ephemeralPane = ephemeralVar.value<QObject *>();
        QVERIFY(ephemeralPane);
        sidebar->setProperty("pane", QVariant::fromValue(ephemeralPane.data()));
        QVERIFY(QMetaObject::invokeMethod(sidebar, "openDrive", Q_ARG(QVariant, unmountedDrive)));
        QCOMPARE(pendingVolumes(), QStringList({vol1}));
        sidebar->setProperty("pane", QVariant::fromValue(leftPane));
        QPointer<QObject> ephemeralBackend = ephemeralPane->property("paneBackend").value<QObject *>();
        QVERIFY(ephemeralBackend);
        ephemeralPane->deleteLater();
        QTRY_VERIFY(ephemeralPane.isNull());
        QVERIFY(ephemeralBackend.isNull());
        QVERIFY(QMetaObject::invokeMethod(places, "mounted",
                                          Q_ARG(QString, vol1), Q_ARG(QString, "/run/media/me/Backup2"),
                                          Q_ARG(QString, "disk-1"), Q_ARG(QString, "")));
        QCOMPARE(leftPane->property("navigated").toStringList(),
                 QStringList({"/run/media/me/Backup", "/run/media/me/BackupA"}));
        QVERIFY(pendingVolumes().isEmpty());

        // 3. Navigating elsewhere (via Sidebar.go or directly on the pane's backend) or
        //    empty-root mounted() cancels auto-open.
        QVERIFY(QMetaObject::invokeMethod(sidebar, "openDrive", Q_ARG(QVariant, unmountedDrive)));
        QCOMPARE(pendingVolumes(), QStringList({vol1}));
        QVERIFY(QMetaObject::invokeMethod(sidebar, "go", Q_ARG(QVariant, QString("/tmp/home/Documents"))));
        QVERIFY(pendingVolumes().isEmpty());
        QVERIFY(QMetaObject::invokeMethod(places, "mounted",
                                          Q_ARG(QString, vol1), Q_ARG(QString, "/run/media/me/Late"),
                                          Q_ARG(QString, "disk-1"), Q_ARG(QString, "")));
        QCOMPARE(leftPane->property("navigated").toStringList(),
                 QStringList({"/run/media/me/Backup", "/run/media/me/BackupA", "/tmp/home/Documents"}));

        auto *leftBackend = leftPane->property("paneBackend").value<QObject *>();
        QVERIFY(leftBackend);
        QVERIFY(QMetaObject::invokeMethod(sidebar, "openDrive", Q_ARG(QVariant, unmountedDrive)));
        QCOMPARE(pendingVolumes(), QStringList({vol1}));
        QVERIFY(QMetaObject::invokeMethod(leftBackend, "navigate", Q_ARG(QVariant, QString("/tmp/direct"))));
        QVERIFY(pendingVolumes().isEmpty());
        QVERIFY(QMetaObject::invokeMethod(leftBackend, "navigate", Q_ARG(QVariant, QString("/tmp/home/Documents"))));
        QVERIFY(QMetaObject::invokeMethod(places, "mounted",
                                          Q_ARG(QString, vol1), Q_ARG(QString, "/run/media/me/TooLate"),
                                          Q_ARG(QString, "disk-1"), Q_ARG(QString, "")));
        QVERIFY(pendingVolumes().isEmpty());
        QCOMPARE(leftPane->property("navigated").toStringList(),
                 QStringList({"/run/media/me/Backup", "/run/media/me/BackupA", "/tmp/home/Documents",
                              "/tmp/direct", "/tmp/home/Documents"}));

        QVERIFY(QMetaObject::invokeMethod(sidebar, "openDrive", Q_ARG(QVariant, unmountedDrive)));
        QCOMPARE(pendingVolumes(), QStringList({vol1}));
        QVERIFY(QMetaObject::invokeMethod(places, "mounted",
                                          Q_ARG(QString, vol1), Q_ARG(QString, ""),
                                          Q_ARG(QString, "disk-1"), Q_ARG(QString, "")));
        QVERIFY(pendingVolumes().isEmpty());
        QCOMPARE(leftPane->property("navigated").toStringList(),
                 QStringList({"/run/media/me/Backup", "/run/media/me/BackupA", "/tmp/home/Documents",
                              "/tmp/direct", "/tmp/home/Documents"}));

        // 4. focusSidebar() stays on index 0 when activePath is empty (e.g. viewing /etc),
        //    rather than matching the unmounted drive's empty path.
        leftPane->setProperty("currentPath", QString("/etc"));
        QCOMPARE(sidebar->property("activePath").toString(), QString());
        sidebar->setProperty("cursor", 2);
        QVERIFY(QMetaObject::invokeMethod(sidebar, "focusSidebar"));
        QCOMPARE(sidebar->property("cursor").toInt(), 0);

        // 4b. Unmounted drives render dimmed with no subtitle at rest, reveal a "mount"
        //     IconButton in place of the drive icon when focused/hovered, and show a spinner
        //     while mounting.
        auto rowNamed = [&](const QString &label) -> QQuickItem * {
            QVariant out;
            QMetaObject::invokeMethod(root.get(), "rowNamed", Q_RETURN_ARG(QVariant, out), Q_ARG(QVariant, label));
            return out.value<QQuickItem *>();
        };
        QQuickItem *mountedRow = rowNamed("USB Drive");
        QQuickItem *unmountedRow = rowNamed("Backup");
        QVERIFY(mountedRow && unmountedRow);
        QCOMPARE(mountedRow->property("dimmed").toBool(), false);
        QVERIFY(mountedRow->property("detail").toString().contains("free"));
        QCOMPARE(unmountedRow->property("dimmed").toBool(), true);
        QCOMPARE(unmountedRow->property("detail").toString(), QString());

        auto labelColor = [](QQuickItem *row, const QString &text) -> QColor {
            QQuickItem *label = findVisibleItem(row, [&](QQuickItem *it) {
                return it->property("text").toString() == text && it->metaObject()->indexOfProperty("color") >= 0;
            });
            return label ? label->property("color").value<QColor>() : QColor();
        };
        auto glyphItem = [](QQuickItem *row) -> QQuickItem * {
            return findVisibleItem(row, [](QQuickItem *it) {
                return it->property("name").toString() == "drive";
            });
        };
        auto actionButton = [](QQuickItem *row, const QString &glyphName) -> QQuickItem * {
            for (QQuickItem *child : row->findChildren<QQuickItem *>())
                if (child->property("glyph").toString() == glyphName)
                    return child;
            return nullptr;
        };
        QCOMPARE(labelColor(mountedRow, "USB Drive").rgba(), theme.foreground().rgba());
        QCOMPARE(labelColor(unmountedRow, "Backup").rgba(), theme.secondaryForeground().rgba());
        QQuickItem *mountedGlyph = glyphItem(mountedRow);
        QQuickItem *unmountedGlyph = glyphItem(unmountedRow);
        QVERIFY(mountedGlyph && unmountedGlyph);
        QCOMPARE(mountedGlyph->opacity(), 1.0);
        QCOMPARE(mountedGlyph->property("color").value<QColor>().rgba(), theme.foreground().rgba());
        QVERIFY(unmountedGlyph->opacity() < 1.0);
        QCOMPARE(unmountedGlyph->property("color").value<QColor>().rgba(), theme.secondaryForeground().rgba());

        QQuickItem *mountButton = actionButton(unmountedRow, "mount");
        QQuickItem *spinner = unmountedRow->findChild<QQuickItem *>("mountSpinner");
        QVERIFY(mountButton && spinner);
        QCOMPARE(mountButton->isVisible(), false);
        QCOMPARE(spinner->isVisible(), false);
        QCOMPARE(mountButton->property("text").toString(), QString("Mount"));

        // Focusing the unmounted row lifts its label and swaps the drive glyph for the mount button.
        sidebar->setProperty("cursor", sidebar->property("devicesAt").toInt() + 1);
        QCOMPARE(labelColor(unmountedRow, "Backup").rgba(), theme.foreground().rgba());
        QCOMPARE(mountButton->isVisible(), true);
        QCOMPARE(spinner->isVisible(), false);
        QCOMPARE(unmountedGlyph->opacity(), 0.0);

        // Clicking the mount button invokes places.mount(volume, identity) and swaps the button for the spinner.
        const int buttonMountsBefore = root->property("mountCalls").toStringList().size();
        QVERIFY(QMetaObject::invokeMethod(mountButton, "clicked"));
        QCOMPARE(root->property("mountCalls").toStringList().size(), buttonMountsBefore + 1);
        QCOMPARE(root->property("mountCalls").toStringList().last(), vol1);
        QCOMPARE(root->property("mountIdentities").toStringList().last(), QString("disk-1"));
        QCOMPARE(spinner->isVisible(), true);
        QCOMPARE(mountButton->isVisible(), false);
        QCOMPARE(unmountedRow->property("dimmed").toBool(), false);
        QVERIFY(QMetaObject::invokeMethod(places, "mounted",
                                          Q_ARG(QString, vol1), Q_ARG(QString, ""),
                                          Q_ARG(QString, "disk-1"), Q_ARG(QString, "")));
        QCOMPARE(spinner->isVisible(), false);
        QCOMPARE(mountButton->isVisible(), true);

        // 5. DriveMenu on an unmounted drive hides Eject/Unmount and Format and invokes places.mount(volume, identity).
        QTest::keyClick(window, Qt::Key_Return, Qt::AltModifier);
        QVariant loaderVar;
        QVERIFY(QMetaObject::invokeMethod(root.get(), "driveMenuLoader", Q_RETURN_ARG(QVariant, loaderVar)));
        auto *driveLoader = loaderVar.value<QQuickItem *>();
        QVERIFY(driveLoader);
        QTRY_VERIFY(driveLoader->property("active").toBool());
        QObject *driveMenu = driveLoader->property("item").value<QObject *>();
        QVERIFY(driveMenu);
        QTRY_VERIFY(driveMenu->property("visible").toBool());
        QVERIFY(root->property("driveAtCalls").toStringList().isEmpty());

        const int menuCount = driveMenu->property("count").toInt();
        QCOMPARE(menuCount, 8);
        auto menuItem = [&](int index) -> QQuickItem * {
            QQuickItem *item = nullptr;
            QMetaObject::invokeMethod(driveMenu, "itemAt", Q_RETURN_ARG(QQuickItem *, item), Q_ARG(int, index));
            return item;
        };
        QQuickItem *mountItem = menuItem(0);
        QQuickItem *releaseItem = menuItem(1);
        QQuickItem *controlItem = menuItem(2);
        QQuickItem *webcamItem = menuItem(3);
        QQuickItem *pairItem = menuItem(4);
        QQuickItem *infoItem = menuItem(5);
        QQuickItem *sepItem = menuItem(6);
        QQuickItem *formatItem = menuItem(7);
        QVERIFY(mountItem && releaseItem && controlItem && webcamItem
                && pairItem && infoItem && sepItem && formatItem);
        QCOMPARE(mountItem->property("text").toString(), QString("Mount"));
        QCOMPARE(mountItem->property("shown").toBool(), true);
        QCOMPARE(releaseItem->property("shown").toBool(), false);
        // Control Device and Use as Webcam are an Android phone's
        // entries, not a drive's.
        QCOMPARE(controlItem->property("text").toString(), QString("Control Device"));
        QCOMPARE(controlItem->property("shown").toBool(), false);
        QCOMPARE(webcamItem->property("text").toString(), QString("Use as Webcam"));
        QCOMPARE(webcamItem->property("shown").toBool(), false);
        QCOMPARE(pairItem->property("text").toString(), QString("Pair for WiFi…"));
        QCOMPARE(pairItem->property("shown").toBool(), false);
        QCOMPARE(infoItem->property("text").toString(), QString("Device Info…"));
        QCOMPARE(infoItem->property("shown").toBool(), true);
        QCOMPARE(sepItem->property("shown").toBool(), false);
        QCOMPARE(formatItem->property("shown").toBool(), false);

        const int mountsBefore = root->property("mountCalls").toStringList().size();
        QVERIFY(QMetaObject::invokeMethod(mountItem, "triggered"));
        QCOMPARE(root->property("mountCalls").toStringList().size(), mountsBefore + 1);
        QCOMPARE(root->property("mountCalls").toStringList().last(), vol1);
        QCOMPARE(root->property("mountIdentities").toStringList().last(), QString("disk-1"));
        QVERIFY(QMetaObject::invokeMethod(driveMenu, "close"));
        QTRY_VERIFY(!driveMenu->property("visible").toBool());
    }
};

QTEST_MAIN(PlacesDisksTests)
#include "test_places_disks.moc"
