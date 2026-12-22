#include "test_helpers.h"

#include <QDragLeaveEvent>
#include <QWindow>

#include <QClipboard>
#include <QEventLoopLocker>
#include <QLockFile>
#include <QMimeData>
#include <QMimeDatabase>
#include <QSemaphore>
#include <QSignalSpy>
#include <QThread>
#include <QtConcurrent>

#include <algorithm>
#include <random>
#include <sys/stat.h>
#include <thread>

#include "filemanager1.h"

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

class FileOpsTests : public FolioTestBase {
    Q_OBJECT

private slots:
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

    void folderListsMixedByDefaultAndFoldersFirstWhenEnabled()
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
        // Mixed in natural order by default (like macOS Finder), so photo9
        // comes before photo10 and zeta sorts at the end.
        QCOMPARE(names, QStringList({"alpha.md", "photo9.jpg", "photo10.jpg", "zeta"}));
        QCOMPARE(entries.at(0).kind, QString("text"));
        QCOMPARE(entries.at(1).kind, QString("image"));
        QCOMPARE(entries.at(1).extension, QString("JPG"));
        QCOMPARE(entries.at(3).kind, QString("folder"));

        // With foldersFirst enabled, directories group ahead of files.
        const auto grouped = FolderModel::list(dir.path(), false, "name", &error, {}, QLocale(), true);
        QVERIFY(error.isEmpty());
        QStringList groupedNames;
        for (const auto &e : grouped) groupedNames << e.name;
        QCOMPARE(groupedNames, QStringList({"zeta", "alpha.md", "photo9.jpg", "photo10.jpg"}));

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

    void folderUnreadableCountIsUnknown()
    {
        if (::geteuid() == 0)
            QSKIP("root can read 0000 directories");

        QTemporaryDir dir;
        QDir(dir.path()).mkpath("a_locked");
        QDir(dir.path()).mkpath("b_empty");
        QDir(dir.path()).mkpath("c_full");
        write(dir.filePath("a_locked/secret.txt"), "x");
        write(dir.filePath("c_full/one.txt"), "x");
        write(dir.filePath("c_full/two.txt"), "x");

        const QString locked = dir.filePath("a_locked");
        const QByteArray encodedLocked = QFile::encodeName(locked);
        QCOMPARE(::chmod(encodedLocked.constData(), 0000), 0);
        const auto restore = qScopeGuard([encodedLocked] { ::chmod(encodedLocked.constData(), 0700); });

        QCOMPARE(FolderModel::itemCount(locked, false), -1);
        QCOMPARE(FolderModel::itemCount(dir.filePath("b_empty"), false), 0);
        QCOMPARE(FolderModel::itemCount(dir.filePath("c_full"), false), 2);

        FolderModel::Entry lockedEntry;
        lockedEntry.path = locked;
        lockedEntry.itemCount = 5;
        FolderModel::summarize(lockedEntry, false);
        QCOMPARE(lockedEntry.itemCount, -1);
        QVERIFY(lockedEntry.peek.isEmpty());

        FolderModel::Entry emptyEntry;
        emptyEntry.path = dir.filePath("b_empty");
        FolderModel::summarize(emptyEntry, false);
        QCOMPARE(emptyEntry.itemCount, 0);

        // An unreadable folder stays unknown (-1) without preventing later
        // siblings from getting their counts.
        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));
        QTRY_COMPARE(model.get(1).value("itemCount").toInt(), 0);
        QTRY_COMPARE(model.get(2).value("itemCount").toInt(), 2);
        QCOMPARE(model.get(0).value("itemCount").toInt(), -1);
    }

    void folderNarrowsToWhatsTyped()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("Beach photos/inside");
        write(dir.filePath("beach.txt"), "x");
        write(dir.filePath("notes.txt"), "x");
        write(dir.filePath("Beach photos/beach2.jpg"), "x");

        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 3);
        const auto names = [&] {
            QStringList out;
            for (int i = 0; i < model.count(); ++i)
                out << model.get(i).value("name").toString();
            return out.join(", ");
        };

        // A folder opened in place closes: narrowing looks at the folder's own items only.
        QVERIFY(model.expandable());
        model.setExpanded(model.indexOf("Beach photos"), true);
        QTRY_COMPARE(model.count(), 5);
        model.selectAll();
        QCOMPARE(model.selectedCount(), 5);

        QSignalSpy narrowed(&model, &FolderModel::narrowChanged);
        model.setNarrow("BEACH");
        QCOMPARE(narrowed.count(), 1);
        QCOMPARE(names(), QString("Beach photos, beach.txt"));
        QVERIFY(!model.expandable());
        // What's out of sight is let go of, so no file work reaches it.
        QCOMPARE(model.selectedCount(), 2);

        model.setNarrow("beach.");
        QCOMPARE(names(), QString("beach.txt"));
        model.setNarrow("nothing");
        QCOMPARE(model.count(), 0);

        // What's typed is only ever text a name has to contain: never a
        // pattern, a path or a command.
        write(dir.filePath("a*b [1] $(x).txt"), "x");
        model.reload();
        QVERIFY(loaded.wait(3000));
        for (const QString &literal : {QStringLiteral("*"), QStringLiteral("[1]"), QStringLiteral("$(x)"),
                                       QStringLiteral("a*b")}) {
            model.setNarrow(literal);
            QCOMPARE(names(), QString("a*b [1] $(x).txt"));
        }
        for (const QString &pattern : {QStringLiteral("a.b"), QStringLiteral("b*"), QStringLiteral(".*"),
                                       QStringLiteral("../"), QStringLiteral("$(touch pwned)")}) {
            model.setNarrow(pattern);
            QCOMPARE(model.count(), 0);
        }
        QVERIFY(!QFileInfo::exists(dir.filePath("pwned")));
        QVERIFY(!QFileInfo::exists("pwned"));
        // As long as the field takes, and nothing matches.
        model.setNarrow(QString(32767, QLatin1Char('a')));
        QCOMPARE(model.count(), 0);
        QFile::remove(dir.filePath("a*b [1] $(x).txt"));
        model.setNarrow("");
        model.reload();
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 3);

        // A file arriving while narrowed shows if it matches, and nothing is read
        // again just for narrowing.
        model.setNarrow("beach");
        write(dir.filePath("beach day.png"), "x");
        model.reload();
        QTRY_COMPARE(names(), QString("beach day.png, Beach photos, beach.txt"));

        // No longer narrowed, everything is back, the folder counts included.
        model.setNarrow("");
        QCOMPARE(names(), QString("beach day.png, Beach photos, beach.txt, notes.txt"));
        QTRY_COMPARE(model.get(model.indexOf("Beach photos")).value("itemCount").toInt(), 2);
        QVERIFY(model.expandable());

        // A search replaces the narrowing, and so does going elsewhere.
        model.setNarrow("notes");
        model.setQuery("beach");
        QCOMPARE(model.narrow(), QString());
        QVERIFY(loaded.wait(3000));
        model.setNarrow("x");
        QCOMPARE(model.narrow(), QString());
        model.setQuery("");
        QVERIFY(loaded.wait(3000));
        model.setNarrow("notes");
        model.setPath(dir.filePath("Beach photos"));
        QCOMPARE(model.narrow(), QString());
        QVERIFY(loaded.wait(3000));
        QCOMPARE(names(), QString("beach2.jpg, inside"));

        // Narrowing before an uncached folder finishes loading must not filter
        // stale rows from the folder just left, and applies once the new one loads.
        QVERIFY(QDir(dir.path()).mkpath("Beach photos/inside/nested"));
        write(dir.filePath("Beach photos/inside/beta.txt"), "x");
        model.setPath(dir.filePath("Beach photos/inside"));
        model.setNarrow("b");
        QCOMPARE(model.count(), 0);
        QVERIFY(loaded.wait(3000));
        QCOMPARE(names(), QString("beta.txt"));
        model.setNarrow("");
        QCOMPARE(names(), QString("beta.txt, nested"));
    }

    void narrowingStartsOnALetterOrADigit()
    {
        for (const QString &text : {QStringLiteral("a"), QStringLiteral("Z"), QStringLiteral("7"), QStringLiteral("ç"),
                                    QStringLiteral("á"), QStringLiteral("中"), QStringLiteral("ب"), QStringLiteral("𝒜")})
            QVERIFY2(FolderModel::startsNarrowing(text), qPrintable(text));
        for (const QString &text : {QString(), QStringLiteral("/"), QStringLiteral("?"), QStringLiteral(" "),
                                    QStringLiteral("-"), QStringLiteral("ab"), QStringLiteral("\t")})
            QVERIFY2(!FolderModel::startsNarrowing(text), qPrintable(text));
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
        QCOMPARE(model.indexOf("Photos"), 1);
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
        // omarchy-launch-editor reads it: Plain on a fresh install when
        // installed, falling back to Neovim when Plain or the picked editor
        // isn't installed.
        QTemporaryDir home, bin;
        const auto homeGuard = envGuard("HOME", home.path());
        const auto pathGuard = pathAt(bin.path());
        for (const char *name : {"code", "subl"}) {
            write(bin.filePath(name), "#!/bin/sh\n");
            QVERIFY(QFile::setPermissions(bin.filePath(name), QFile::ReadOwner | QFile::ExeOwner));
        }
        // Without defaults/editor and without plain on PATH, falls back to nvim.
        QCOMPARE(FileOps::omarchyEditor(), QString("nvim"));
        // With plain installed and no defaults/editor file (fresh install), picks plain.
        write(bin.filePath("plain"), "#!/bin/sh\n");
        QVERIFY(QFile::setPermissions(bin.filePath("plain"), QFile::ReadOwner | QFile::ExeOwner));
        QCOMPARE(FileOps::omarchyEditor(), QString("plain"));
        const QString setting = home.filePath(".local/state/omarchy/defaults/editor");
        QVERIFY(QDir().mkpath(QFileInfo(setting).path()));
        write(setting, "\n");
        QCOMPARE(FileOps::omarchyEditor(), QString("nvim"));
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
                                QVariantMap{{"executable", "/usr/bin/plain"}, {"name", "Plain"}},
                                QVariantMap{{"executable", "nvim"}, {"name", "Neovim"}}};
        QVERIFY(QFile::remove(setting));
        QCOMPARE(FileOps::editorAppName(apps), QString("Plain"));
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

    void fileOpsAllAppsListsLaunchableFileHandlers()
    {
        // GLib caches XDG_DATA_HOME/XDG_DATA_DIRS once per process, so run the
        // assertions in a child copy of this test binary with an isolated XDG
        // tree containing only synthetic .desktop entries.
        const QString isolatedDir = qEnvironmentVariable("FOLIO_TEST_ALL_APPS_DIR");
        if (isolatedDir.isEmpty()) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QString home = dir.filePath("home");
            const QString config = dir.filePath("config");
            const QString dataHome = dir.filePath("data-home");
            const QString dataSys = dir.filePath("data-sys");
            const QString bin = dir.filePath("bin");
            for (const QString &sub : {home + "/.local/state/omarchy/defaults", config,
                                       dataHome + "/applications", dataSys + "/applications", bin})
                QVERIFY(QDir().mkpath(sub));
            for (const char *exe : {"tool", "nvim"}) {
                const QString p = bin + "/" + exe;
                write(p, "#!/bin/sh\n");
                QVERIFY(QFile::setPermissions(p, QFile::ReadOwner | QFile::ExeOwner));
            }
            write(home + "/.local/state/omarchy/defaults/editor", "nvim\n");
            write(dir.filePath("note.txt"), "hello\n");

            const QString tool = bin + "/tool";
            const QString nvim = bin + "/nvim";
            const auto desktop = [&](const QString &base, const QString &id, const QString &body) {
                write(base + "/applications/" + id, "[Desktop Entry]\nType=Application\n" + body.toUtf8());
            };
            desktop(dataSys, "omarchy-launch-editor.desktop",
                    "Name=Editor\nNoDisplay=true\nExec=" + tool + " %F\nMimeType=text/plain;\n");
            desktop(dataSys, "nvim.desktop",
                    "Name=Neovim\nExec=" + nvim + " %F\nMimeType=text/plain;\n");
            desktop(dataSys, "file-one.desktop", "Name=Alpha File\nExec=" + tool + " %f\n");
            desktop(dataSys, "files-many.desktop", "Name=Beta Files\nExec=" + tool + " %F\n");
            desktop(dataSys, "uri-one.desktop", "Name=Gamma URI\nExec=" + tool + " %u\n");
            desktop(dataSys, "uris-many.desktop", "Name=Delta URIs\nExec=" + tool + " %U\n");
            desktop(dataSys, "no-args.desktop", "Name=Calculator\nExec=" + tool + "\n");
            desktop(dataSys, "nodisplay.desktop", "Name=Secret Tool\nExec=" + tool + " %f\nNoDisplay=true\n");
            desktop(dataSys, "hidden.desktop", "Name=Removed Tool\nExec=" + tool + " %f\nHidden=true\n");
            desktop(dataSys, "dupe.desktop", "Name=System Dupe\nExec=" + tool + " %f\n");
            desktop(dataHome, "dupe.desktop", "Name=User Dupe\nExec=" + tool + " %f\n");
            desktop(dataSys, "claimed.desktop",
                    "Name=Zeta Claimed\nExec=" + tool + " %f\nMimeType=text/plain;\n");
            desktop(dataSys, "claimed-mid.desktop",
                    "Name=Middle Claimed\nExec=" + tool + " %f\nMimeType=text/plain;\n");
            // Put claimed.desktop first in mimeinfo.cache (and out of alphabetical
            // order before claimed-mid.desktop) so the configured default in
            // mimeapps.list differs from the fallback and sorting is exercised.
            write(dataSys + "/applications/mimeinfo.cache",
                  "[MIME Cache]\ntext/plain=claimed.desktop;claimed-mid.desktop;omarchy-launch-editor.desktop;nvim.desktop;\n");
            // FolioTestBase::init() replaces XDG_CONFIG_HOME per slot, so place
            // mimeapps.list under XDG_DATA_HOME/applications/ where GIO reads it.
            write(dataHome + "/applications/mimeapps.list",
                  "[Default Applications]\ntext/plain=omarchy-launch-editor.desktop;\n");

            QProcess proc;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("HOME", home);
            env.insert("PATH", bin);
            env.insert("XDG_CONFIG_HOME", config);
            env.insert("XDG_DATA_HOME", dataHome);
            env.insert("XDG_DATA_DIRS", dataSys);
            env.insert("FOLIO_TEST_ALL_APPS_DIR", dir.path());
            env.insert("QT_QPA_PLATFORM", "offscreen");
            env.insert("QT_QPA_PLATFORMTHEME", "generic");
            proc.setProcessEnvironment(env);
            proc.start(QCoreApplication::applicationFilePath(), {"fileOpsAllAppsListsLaunchableFileHandlers"});
            QVERIFY2(proc.waitForFinished(10000), "isolated allApps child timed out");
            const QByteArray out = proc.readAllStandardOutput() + proc.readAllStandardError();
            QCOMPARE(proc.exitStatus(), QProcess::NormalExit);
            QVERIFY2(proc.exitCode() == 0, out.constData());
            return;
        }

        const auto namesOf = [](const QVariantList &list) {
            QStringList out;
            for (const QVariant &v : list)
                out << v.toMap().value("name").toString();
            return out;
        };
        const auto idsOf = [](const QVariantList &list) {
            QStringList out;
            for (const QVariant &v : list)
                out << v.toMap().value("id").toString();
            return out;
        };

        FileOps ops;
        // Plain allApps(): includes %f/%F/%u/%U, excludes NoDisplay/Hidden and
        // non-file apps, deduplicates across XDG_DATA_HOME/XDG_DATA_DIRS, sorted.
        const QVariantList base = ops.allApps();
        QCOMPARE(namesOf(base), QStringList({"Alpha File", "Beta Files", "Delta URIs", "Gamma URI",
                                             "Middle Claimed", "Neovim", "User Dupe", "Zeta Claimed"}));
        QCOMPARE(idsOf(base), QStringList({"file-one.desktop", "files-many.desktop", "uris-many.desktop",
                                           "uri-one.desktop", "claimed-mid.desktop", "nvim.desktop",
                                           "dupe.desktop", "claimed.desktop"}));

        // Combined allApps(path, mime): default on top, then other apps claiming
        // the type sorted by name, followed by remaining apps by name, folding
        // Neovim into Omarchy's default editor handler instead of listing it twice.
        const QString note = QDir(isolatedDir).filePath("note.txt");
        const QVariantList forText = ops.allApps(note, "text/plain");
        QCOMPARE(namesOf(forText), QStringList({"Neovim", "Middle Claimed", "Zeta Claimed", "Alpha File",
                                                "Beta Files", "Delta URIs", "Gamma URI", "User Dupe"}));
        QCOMPARE(idsOf(forText), QStringList({"omarchy-launch-editor.desktop", "claimed-mid.desktop",
                                              "claimed.desktop", "file-one.desktop", "files-many.desktop",
                                              "uris-many.desktop", "uri-one.desktop", "dupe.desktop"}));
        QVERIFY(forText.first().toMap().value("isDefault").toBool());
        QVERIFY(!forText.at(1).toMap().value("isDefault").toBool());

        // For an unclaimed type with no default, every visible file handler stays.
        QCOMPARE(idsOf(ops.allApps(note, "application/octet-stream")), idsOf(base));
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

    // Copies and moves asked for while one is under way wait their turn,
    // rather than being refused. What waits says what it will do, and is
    // let go of on its own or all at once; the work under way carries on.
    void copiesAndMovesQueue()
    {
        QTemporaryDir dir;
        const auto write = [&](const QString &name) {
            QFile file(dir.filePath(name));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("x");
        };
        for (const QString &name : {"a.txt", "b.txt", "c.txt"})
            write(name);
        for (const QString &name : {"one", "two", "three"})
            QVERIFY(QDir(dir.path()).mkdir(name));
        const auto drop = [&](FileOps &ops, const QString &name, const QString &into) {
            ops.dropInto({QUrl::fromLocalFile(dir.filePath(name))}, dir.filePath(into));
        };

        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        drop(ops, "a.txt", "one");
        QVERIFY(!ops.busy().isEmpty());
        drop(ops, "b.txt", "two");
        drop(ops, "c.txt", "three");
        QCOMPARE(ops.queue(), QStringList({"Move b.txt to two", "Move c.txt to three"}));
        QTRY_VERIFY(QFile::exists(dir.filePath("three/c.txt")));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.queued(), 0);
        QCOMPARE(failed.count(), 0);
        QVERIFY(QFile::exists(dir.filePath("one/a.txt")));
        QVERIFY(QFile::exists(dir.filePath("two/b.txt")));

        // One taken out of the queue stays where it was; the rest go ahead.
        for (const QString &name : {"d.txt", "e.txt", "f.txt"})
            write(name);
        drop(ops, "d.txt", "one");
        drop(ops, "e.txt", "two");
        drop(ops, "f.txt", "three");
        ops.dequeue(0);
        QCOMPARE(ops.queue(), QStringList({"Move f.txt to three"}));
        QTRY_VERIFY(QFile::exists(dir.filePath("three/f.txt")));
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QFile::exists(dir.filePath("one/d.txt")));
        QVERIFY(QFile::exists(dir.filePath("e.txt")));

        // Clearing the queue lets go of all that waits, and stopping the
        // work under way leaves what waits to go ahead.
        write("g.txt");
        write("h.txt");
        drop(ops, "e.txt", "one");
        drop(ops, "g.txt", "two");
        drop(ops, "h.txt", "three");
        QCOMPARE(ops.queued(), 2);
        ops.clearQueue();
        QCOMPARE(ops.queued(), 0);
        QTRY_VERIFY(QFile::exists(dir.filePath("one/e.txt")));
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QFile::exists(dir.filePath("g.txt")));
        QVERIFY(QFile::exists(dir.filePath("h.txt")));

        // One that can't be done says so, and the next still goes ahead.
        drop(ops, "g.txt", "one");
        drop(ops, "h.txt", "two");
        QVERIFY(QFile::remove(dir.filePath("h.txt")));
        write("i.txt");
        drop(ops, "i.txt", "three");
        QTRY_VERIFY(QFile::exists(dir.filePath("three/i.txt")));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 1);
        QVERIFY(failed.first().first().toString().contains("h.txt"));
    }

    // A paste queues as a drop does, copying or moving as the clipboard
    // says; Cancel stops the work under way only, and what waits behind it
    // still goes ahead; and the queue is said to be empty only once the
    // last of it has begun, so the banner never has nothing to show
    // between one and the next.
    void pastesQueueAndCancelStopsOnlyTheWorkUnderWay()
    {
        QTemporaryDir dir;
        for (const QString &name : {"a.txt", "b.txt", "c.txt"})
            write(dir.filePath(name), "x");
        for (const QString &name : {"one", "two", "three"})
            QVERIFY(QDir(dir.path()).mkdir(name));
        // Copying a pipe waits for whoever writes to it, which holds the
        // first paste under way for as long as the test needs.
        const QByteArray pipe = QFile::encodeName(dir.filePath("pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
        QClipboard *clipboard = QGuiApplication::clipboard();
        const auto onClipboard = [&](const QString &name, bool cut) {
            clipboard->setMimeData(FileOps::mimeDataFor({dir.filePath(name)}, cut));
        };

        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        // Whether work was under way each time the queue was said to be empty.
        QList<bool> busyWhenEmptied;
        connect(&ops, &FileOps::queuedChanged, &ops, [&] {
            if (ops.queued() == 0)
                busyWhenEmptied << !ops.busy().isEmpty();
        });
        onClipboard("pipe", false);
        ops.paste(dir.filePath("one"));
        QVERIFY(!ops.busy().isEmpty());

        onClipboard("b.txt", false);
        ops.paste(dir.filePath("two"));
        onClipboard("c.txt", true);
        ops.paste(dir.filePath("three"));
        ops.dropInto({QUrl::fromLocalFile(dir.filePath("a.txt"))}, dir.filePath("three"));
        QCOMPARE(ops.queue(), QStringList({"Copy b.txt to two", "Move c.txt to three", "Move a.txt to three"}));
        QCOMPARE(failed.count(), 0);

        // Stopped, the pipe's copy ends; the three behind it are done.
        ops.cancel();
        QCOMPARE(ops.queued(), 3);
        QTRY_VERIFY(QFile::exists(dir.filePath("three/a.txt")));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.queued(), 0);
        // Copied, b.txt is in both places; cut, c.txt has moved, and the
        // clipboard has let go of it.
        QVERIFY(QFile::exists(dir.filePath("two/b.txt")));
        QVERIFY(QFile::exists(dir.filePath("b.txt")));
        QVERIFY(QFile::exists(dir.filePath("three/c.txt")));
        QVERIFY(!QFile::exists(dir.filePath("c.txt")));
        QVERIFY(!clipboard->mimeData() || !clipboard->mimeData()->hasUrls());
        QVERIFY(!QFileInfo::exists(dir.filePath("one/pipe")));
        QCOMPARE(failed.count(), 0);
        QCOMPARE(busyWhenEmptied, QList<bool>({true}));
    }

    // A pane closed with copies waiting lets them finish: one that asks
    // about a name that's taken has no one left to answer, so it's let go
    // of, and what waits behind it still goes ahead before the pane's file
    // work is done with.
    void closedPaneFinishesItsQueue()
    {
        QTemporaryDir dir;
        for (const char *name : {"b.txt", "c.txt"})
            write(dir.filePath(name), "new");
        for (const char *name : {"one", "two", "three"})
            QVERIFY(QDir(dir.path()).mkdir(name));
        write(dir.filePath("two/b.txt"), "taken");
        const QByteArray pipe = QFile::encodeName(dir.filePath("pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);

        QPointer<FileOps> ops = new FileOps;
        const auto cleanup = qScopeGuard([&] {
            if (!ops)
                return;
            ops->clearQueue();
            ops->cancel();
            ops->deleteWhenDone();
            QTRY_VERIFY(!ops);
        });
        QGuiApplication::clipboard()->setMimeData(FileOps::mimeDataFor({dir.filePath("pipe")}, false));
        ops->paste(dir.filePath("one"));
        QVERIFY(!ops->busy().isEmpty());
        ops->dropInto({QUrl::fromLocalFile(dir.filePath("b.txt"))}, dir.filePath("two"));
        ops->dropInto({QUrl::fromLocalFile(dir.filePath("c.txt"))}, dir.filePath("three"));
        QCOMPARE(ops->queued(), 2);

        ops->deleteWhenDone();
        QVERIFY(ops);
        ops->cancel();
        QTRY_VERIFY(QFile::exists(dir.filePath("three/c.txt")));
        QTRY_VERIFY(!ops);
        // The one that clashed was let go of: neither file was touched.
        QVERIFY(QFile::exists(dir.filePath("b.txt")));
        QFile taken(dir.filePath("two/b.txt"));
        QVERIFY(taken.open(QIODevice::ReadOnly));
        QCOMPARE(taken.readAll(), QByteArray("taken"));
    }

    // What waits doesn't start over items other work is still going on
    // over (another pane's copy into the folder it moves, a delete begun
    // beside the work before it): it waits for that to finish.
    void queuedWorkWaitsForWorkOverTheSameItems()
    {
        QTemporaryDir dir;
        for (const QString &name : {"box", "one", "three"})
            QVERIFY(QDir(dir.path()).mkdir(name));
        const QByteArray held = QFile::encodeName(dir.filePath("held"));
        const QByteArray other = QFile::encodeName(dir.filePath("other"));
        QVERIFY(mkfifo(held.constData(), 0600) == 0);
        QVERIFY(mkfifo(other.constData(), 0600) == 0);
        QClipboard *clipboard = QGuiApplication::clipboard();
        // Lets a pipe's copy finish: its writer opens once it's read, and closes.
        const auto release = [](const QByteArray &pipe) {
            int writer = -1;
            if (!QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }))
                return false;
            close(writer);
            return true;
        };

        // Another pane copies into box, and is held there.
        FileOps elsewhere;
        clipboard->setMimeData(FileOps::mimeDataFor({dir.filePath("other")}, false));
        elsewhere.paste(dir.filePath("box"));
        QVERIFY(!elsewhere.busy().isEmpty());

        // Here, moving box waits behind a copy that's held too.
        FileOps ops;
        clipboard->setMimeData(FileOps::mimeDataFor({dir.filePath("held")}, false));
        ops.paste(dir.filePath("one"));
        QVERIFY(!ops.busy().isEmpty());
        ops.dropInto({QUrl::fromLocalFile(dir.filePath("box"))}, dir.filePath("three"));
        QCOMPARE(ops.queued(), 1);

        // The copy here ends, but box is still being copied into: it stays.
        QVERIFY(release(held));
        QTRY_VERIFY(ops.busy().isEmpty());
        QTest::qWait(700);
        QCOMPARE(ops.queued(), 1);
        QVERIFY(QFileInfo(dir.filePath("box")).isDir());
        QVERIFY(!elsewhere.busy().isEmpty());

        // Once that's finished, box moves, with what was copied into it.
        QVERIFY(release(other));
        QTRY_VERIFY(elsewhere.busy().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(dir.filePath("three/box")).isDir(), 3000);
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.queued(), 0);
        QVERIFY(!QFileInfo::exists(dir.filePath("box")));
        QVERIFY(QFileInfo::exists(dir.filePath("three/box/other")));
    }

    // Dropping or pasting overlapping paths into an idle pane queues them
    // instead of racing on the fast path, and finishing (or dropping a clash)
    // in another pane wakes the waiting queue without a polling delay.
    void idlePaneQueuesOverlappingWorkAndWakesAcrossPanes()
    {
        QTemporaryDir dir;
        for (const char *name : {"box", "one", "two", "three"})
            QVERIFY(QDir(dir.path()).mkdir(name));
        const QByteArray other = QFile::encodeName(dir.filePath("other"));
        QVERIFY(mkfifo(other.constData(), 0600) == 0);
        QClipboard *clipboard = QGuiApplication::clipboard();
        const auto release = [](const QByteArray &pipe) {
            int writer = -1;
            if (!QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }))
                return false;
            close(writer);
            return true;
        };

        FileOps elsewhere, ops;
        clipboard->setMimeData(FileOps::mimeDataFor({dir.filePath("other")}, false));
        elsewhere.paste(dir.filePath("box"));
        QVERIFY(!elsewhere.busy().isEmpty());
        const auto cleanup = qScopeGuard([&] {
            elsewhere.cancel();
            ops.clearQueue();
            ops.cancel();
            QTRY_VERIFY(elsewhere.busy().isEmpty());
            QTRY_VERIFY(ops.busy().isEmpty());
        });

        // `ops` is idle, yet dropping `box` overlaps `elsewhere`'s copy into `box`.
        QVERIFY(ops.busy().isEmpty());
        ops.dropInto({QUrl::fromLocalFile(dir.filePath("box"))}, dir.filePath("three"));
        QVERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.queued(), 1);
        QVERIFY(QFileInfo(dir.filePath("box")).isDir());

        // Finishing in `elsewhere` wakes `ops` directly across panes.
        QVERIFY(release(other));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(dir.filePath("three/box")).isDir(), 1000);
        QTRY_VERIFY(ops.busy().isEmpty());
        QTRY_VERIFY(elsewhere.busy().isEmpty());
        QCOMPARE(ops.queued(), 0);
        QVERIFY(QFileInfo::exists(dir.filePath("three/box/other")));

        // Dropping a clash in one pane also wakes overlapping queued work in another.
        write(dir.filePath("dup.txt"), "new");
        write(dir.filePath("one/dup.txt"), "existing");
        elsewhere.dropInto({QUrl::fromLocalFile(dir.filePath("dup.txt"))}, dir.filePath("one"));
        QVERIFY(!elsewhere.clash().isEmpty());

        ops.dropInto({QUrl::fromLocalFile(dir.filePath("dup.txt"))}, dir.filePath("two"));
        QVERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.queued(), 1);

        elsewhere.dropClash();
        QVERIFY(elsewhere.clash().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(dir.filePath("two/dup.txt")), 1000);
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.queued(), 0);
    }

    // Removing a blocked head item with dequeue(0) starts the next unblocked
    // item immediately instead of stalling or waiting for a poll timer.
    void dequeueImmediatelyStartsUnblockedNextItem()
    {
        QTemporaryDir dir;
        for (const char *name : {"box", "two", "three"})
            QVERIFY(QDir(dir.path()).mkdir(name));
        write(dir.filePath("free.txt"), "ok");
        const QByteArray other = QFile::encodeName(dir.filePath("other"));
        QVERIFY(mkfifo(other.constData(), 0600) == 0);
        const auto release = [](const QByteArray &pipe) {
            int writer = -1;
            if (!QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }))
                return false;
            close(writer);
            return true;
        };

        FileOps elsewhere, ops;
        QGuiApplication::clipboard()->setMimeData(FileOps::mimeDataFor({dir.filePath("other")}, false));
        elsewhere.paste(dir.filePath("box"));
        QVERIFY(!elsewhere.busy().isEmpty());
        const auto cleanup = qScopeGuard([&] {
            elsewhere.cancel();
            ops.clearQueue();
            ops.cancel();
            QTRY_VERIFY(elsewhere.busy().isEmpty());
            QTRY_VERIFY(ops.busy().isEmpty());
        });

        // Item 0 is blocked on `elsewhere`'s copy into `box`; item 1 is independent.
        ops.dropInto({QUrl::fromLocalFile(dir.filePath("box"))}, dir.filePath("three"));
        ops.dropInto({QUrl::fromLocalFile(dir.filePath("free.txt"))}, dir.filePath("two"));
        QVERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.queued(), 2);

        ops.dequeue(0);
        // Item 1 starts synchronously inside dequeue(0), without waiting for any poll timer.
        QCOMPARE(ops.queued(), 0);
        QVERIFY(!ops.busy().isEmpty() || QFile::exists(dir.filePath("two/free.txt")));
        QTRY_VERIFY(QFile::exists(dir.filePath("two/free.txt")));
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QFileInfo(dir.filePath("box")).isDir());
        QVERIFY(release(other));
    }

    // Closing the last window keeps the event loop alive while queued work
    // waits across a cancelled job and a dropped clash until the queue drains.
    void queuedWorkKeepsFolioRunningAfterLastWindowCloses()
    {
        QTemporaryDir dir;
        for (const char *name : {"b.txt", "c.txt"})
            write(dir.filePath(name), "new");
        for (const char *name : {"one", "two", "three"})
            QVERIFY(QDir(dir.path()).mkdir(name));
        write(dir.filePath("two/b.txt"), "taken");
        const QByteArray pipe = QFile::encodeName(dir.filePath("pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);

        QPointer<FileOps> ops = new FileOps;
        const auto cleanup = qScopeGuard([&] {
            if (!ops)
                return;
            ops->clearQueue();
            ops->cancel();
            ops->deleteWhenDone();
            QTRY_VERIFY(!ops);
        });
        QGuiApplication::clipboard()->setMimeData(FileOps::mimeDataFor({dir.filePath("pipe")}, false));
        ops->paste(dir.filePath("one"));
        QVERIFY(!ops->busy().isEmpty());
        ops->dropInto({QUrl::fromLocalFile(dir.filePath("b.txt"))}, dir.filePath("two"));
        ops->dropInto({QUrl::fromLocalFile(dir.filePath("c.txt"))}, dir.filePath("three"));
        QCOMPARE(ops->queued(), 2);

        ops->deleteWhenDone();
        QObject scope;
        QTimer::singleShot(150, &scope, [&] {
            if (ops)
                ops->cancel();
        });
        QCOMPARE(lastWindowClosed(), 0);
        QVERIFY(QFile::exists(dir.filePath("three/c.txt")));
        QVERIFY(QFile::exists(dir.filePath("b.txt")));
        QTRY_VERIFY(!ops);
    }

    // Ctrl and Shift choose what a drop does, and the window says which
    // while files are held over a folder.
    void dropsCopyOrMoveByTheKeysHeld()
    {
        QCOMPARE(FileOps::dropMode(Qt::NoModifier), FileOps::Drop);
        QCOMPARE(FileOps::dropMode(Qt::ControlModifier), FileOps::Copy);
        QCOMPARE(FileOps::dropMode(Qt::ShiftModifier), FileOps::Move);
        QCOMPARE(FileOps::dropHintFor(FileOps::Copies, "/home/me/Pictures"), QString("Copy to Pictures"));
        QCOMPARE(FileOps::dropHintFor(FileOps::Moves, "/home/me/Pictures"), QString("Move to Pictures"));
        QCOMPARE(FileOps::dropHintFor(FileOps::MovesSomeCopiesOthers, "/home/me/Pictures"),
                 QString("Move some and copy others to Pictures"));
        // Trailing slashes still show the folder's own name, not the whole path.
        QCOMPARE(FileOps::dropHintFor(FileOps::Copies, "/home/me/Pictures/"), QString("Copy to Pictures"));
        QCOMPARE(FileOps::dropHintFor(FileOps::Moves, "/home/me/Pictures///"), QString("Move to Pictures"));
        QCOMPARE(FileOps::dropHintFor(FileOps::Copies, "/"), QString("Copy to /"));

        // Held over a folder on the same drive with no key down, a drop
        // would move; the hint goes when the drag leaves.
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("into"));
        QFile file(dir.filePath("a.txt"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        // What a drop does is worked out over every file, not the first:
        // Ctrl copies them all and Shift moves them all, whatever their
        // drives, and with neither, files of this drive are moved.
        const QStringList here{dir.filePath("a.txt"), dir.filePath("into")};
        QCOMPARE(FileOps::dropAction(here, dir.filePath("into"), FileOps::Drop), FileOps::Moves);
        QCOMPARE(FileOps::dropAction(here, dir.filePath("into"), FileOps::Copy), FileOps::Copies);
        QCOMPARE(FileOps::dropAction(here, dir.filePath("into"), FileOps::Move), FileOps::Moves);
        // One from another drive beside one from this: some of each.
        if (!FileOps::sameDrive("/proc/version", dir.path())) {
            QCOMPARE(FileOps::dropAction({dir.filePath("a.txt"), "/proc/version"}, dir.filePath("into"), FileOps::Drop),
                     FileOps::MovesSomeCopiesOthers);
            QCOMPARE(FileOps::dropAction({"/proc/version"}, dir.filePath("into"), FileOps::Drop), FileOps::Copies);
        }

        FileOps ops;
        QSignalSpy hinted(&ops, &FileOps::dropHintChanged);
        ops.hoverDrop({QUrl::fromLocalFile(dir.filePath("a.txt"))}, dir.filePath("into"));
        QCOMPARE(ops.dropHint(), QString("Move to into"));
        ops.leaveDrop(dir.filePath("elsewhere"));
        QCOMPARE(ops.dropHint(), QString("Move to into"));
        ops.leaveDrop(dir.filePath("into"));
        QCOMPARE(ops.dropHint(), QString());
        QCOMPARE(hinted.count(), 2);

        // An item-level DragLeave (moving between DropAreas in the same window)
        // must not wipe out the new target's hint; a window-level DragLeave
        // (cancelled, or carried out of the window) ends it.
        ops.hoverDrop({QUrl::fromLocalFile(dir.filePath("a.txt"))}, dir.filePath("into"));
        QCOMPARE(ops.dropHint(), QString("Move to into"));
        QObject item;
        QDragLeaveEvent itemLeave;
        QGuiApplication::sendEvent(&item, &itemLeave);
        QCOMPARE(ops.dropHint(), QString("Move to into"));
        QWindow window;
        QDragLeaveEvent leave;
        QGuiApplication::sendEvent(&window, &leave);
        QCOMPARE(ops.dropHint(), QString());

        // Dropping onto itself is refused with IgnoreAction so a drag source
        // never deletes files that were not taken.
        QCOMPARE(ops.dropInto({QUrl::fromLocalFile(dir.filePath("into"))}, dir.filePath("into")),
                 int(Qt::IgnoreAction));

        // Asked for while other work is under way, a same-drive drop with no
        // key held queues, returns CopyAction (never MoveAction while queued,
        // so an external drag source won't remove originals before it starts
        // or if it is dequeued), and moves the file once the work before it finishes.
        ops.trash({dir.filePath("gone.txt")});
        QVERIFY(!ops.busy().isEmpty());
        QCOMPARE(ops.dropInto({QUrl::fromLocalFile(dir.filePath("a.txt"))}, dir.filePath("into")),
                 int(Qt::CopyAction));
        QCOMPARE(ops.queued(), 1);
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("into/a.txt")));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.queued(), 0);
        QVERIFY(!QFileInfo::exists(dir.filePath("a.txt")));

        // Idle, a same-drive drop with no key held returns MoveAction and moves the file.
        write(dir.filePath("b.txt"), "b");
        QCOMPARE(ops.dropInto({QUrl::fromLocalFile(dir.filePath("b.txt"))}, dir.filePath("into")),
                 int(Qt::MoveAction));
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(!QFileInfo::exists(dir.filePath("b.txt")));
        QVERIFY(QFileInfo::exists(dir.filePath("into/b.txt")));
    }

    // Work that's asked for says so, for the banner to let go of the last
    // problem; what work goes on to by itself doesn't, so an extraction's
    // problems aren't lost as it places what it did unpack, and a queued
    // transfer starting by itself doesn't wipe out the failure before it.
    void workAskedForSaysSo()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("into"));
        QVERIFY(QDir(dir.path()).mkdir("two"));
        QVERIFY(QDir(dir.path()).mkdir("three"));
        QFile file(dir.filePath("a.txt"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        FileOps ops;
        QSignalSpy asked(&ops, &FileOps::asked);
        QSignalSpy failed(&ops, &FileOps::failed);
        ops.dropInto({QUrl::fromLocalFile(dir.filePath("a.txt"))}, dir.filePath("into"));
        QCOMPARE(asked.count(), 1);
        // Refused while that's under way, nothing new was started.
        ops.duplicate(dir.filePath("into"));
        QCOMPARE(asked.count(), 1);
        QCOMPARE(failed.count(), 1);
        QTRY_VERIFY(ops.busy().isEmpty());

        // Queued drops say they were asked for when submitted (clearing any
        // prior failure banner), and do not emit asked() again when they later
        // start on their own — so a failed queued item's error stays visible
        // while the item behind it finishes.
        write(dir.filePath("q1.txt"), "1");
        write(dir.filePath("q2.txt"), "2");
        write(dir.filePath("q3.txt"), "3");
        asked.clear();
        failed.clear();
        ops.dropInto({QUrl::fromLocalFile(dir.filePath("q1.txt"))}, dir.filePath("into"));
        QCOMPARE(asked.count(), 1);
        ops.dropInto({QUrl::fromLocalFile(dir.filePath("q2.txt"))}, dir.filePath("two"));
        QCOMPARE(asked.count(), 2);
        QVERIFY(QFile::remove(dir.filePath("q2.txt")));
        ops.dropInto({QUrl::fromLocalFile(dir.filePath("q3.txt"))}, dir.filePath("three"));
        QCOMPARE(asked.count(), 3);
        QTRY_VERIFY(QFile::exists(dir.filePath("three/q3.txt")));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(ops.queued(), 0);
        QCOMPARE(failed.count(), 1);
        QVERIFY(failed.first().first().toString().contains("q2.txt"));
        QCOMPARE(asked.count(), 3);

        // One archive that can't be read beside one that can: the problem
        // is said, and placing what was unpacked isn't new work asked for.
        QDir(dir.path()).mkdir("packed");
        QFile inside(dir.filePath("packed/b.txt"));
        QVERIFY(inside.open(QIODevice::WriteOnly));
        inside.close();
        QCOMPARE(QProcess::execute("bsdtar", {"-C", dir.path(), "-cf", dir.filePath("good.tar"), "packed"}), 0);
        QVERIFY(QDir(dir.filePath("packed")).removeRecursively());
        QFile bad(dir.filePath("bad.tar"));
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("not an archive");
        bad.close();
        asked.clear();
        failed.clear();
        ops.extract({dir.filePath("good.tar"), dir.filePath("bad.tar")});
        QCOMPARE(asked.count(), 1);
        QTRY_VERIFY(QFile::exists(dir.filePath("packed/b.txt")));
        QTRY_VERIFY(ops.busy().isEmpty());
        QCOMPARE(failed.count(), 1);
        QCOMPARE(asked.count(), 1);
    }

    // A folder shown is counted again when asked, as it is once file
    // work finishes: what's put in it isn't a change to the folder that
    // lists it, so nothing else says its count is out of date.
    void foldersShownAreCountedAgain()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("one"));
        QVERIFY(QDir(dir.path()).mkdir("two"));
        FolderModel model;
        model.setPath(dir.path());
        QTRY_COMPARE(model.rowCount(), 2);
        const auto count = [&](const QString &name) { return model.get(model.indexOf(name)).value("itemCount").toInt(); };
        QTRY_COMPARE(count("one"), 0);
        QTRY_COMPARE(count("two"), 0);

        QFile file(dir.filePath("one/a.txt"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        model.recount();
        QTRY_COMPARE(count("one"), 1);
        QCOMPARE(count("two"), 0);

        // Asked for while a count is still under way, the newer recount
        // overtakes it rather than racing it: the count that ends up shown is
        // the one taken last, not an older one handed in late.
        QFile second(dir.filePath("two/b.txt"));
        QVERIFY(second.open(QIODevice::WriteOnly));
        second.close();
        model.recount();
        QFile third(dir.filePath("two/c.txt"));
        QVERIFY(third.open(QIODevice::WriteOnly));
        third.close();
        model.recount();
        QTRY_COMPARE(count("two"), 2);
        QTest::qWait(100);
        QCOMPARE(count("two"), 2);
        QCOMPARE(count("one"), 1);
    }

    // Recounting while another folder is loading must not count the old
    // folder's entries or cache them under the new folder's key, and
    // navigating away must cancel any recount still in flight.
    void recountWhileLoadingDoesNotCorruptCacheOrLeakStaleCounts()
    {
        QTemporaryDir dirA, dirB, dirC, dirD;
        QVERIFY(QDir(dirA.path()).mkdir("fromA"));
        QVERIFY(QDir(dirB.path()).mkdir("fromB"));
        write(dirB.filePath("fromB/b.txt"), "b");
        QVERIFY(QDir(dirC.path()).mkdir("fromC"));
        write(dirC.filePath("fromC/c1.txt"), "1");
        write(dirC.filePath("fromC/c2.txt"), "2");

        FolderModel model;
        const auto count = [&](const QString &name) { return model.get(model.indexOf(name)).value("itemCount").toInt(); };
        model.setPath(dirA.path());
        QTRY_VERIFY(!model.loading() && model.rowCount() == 1);
        QTRY_COMPARE(count("fromA"), 0);

        // Mutate dirA/fromA so a stray recount would visibly change its count.
        write(dirA.filePath("fromA/extra.txt"), "extra");

        // Hold the listing pool so dirB stays loading while folder counts on
        // the global pool could run freely.
        QThreadPool *listings = &FolderModel::listingPool();
        listings->waitForDone();
        std::atomic<bool> holdListings = true;
        std::atomic<int> listingsHeld = 0;
        const int listingThreads = listings->maxThreadCount();
        for (int i = 0; i < listingThreads; ++i) {
            listings->start([&] {
                ++listingsHeld;
                while (holdListings)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            });
        }
        const auto releaseListings = qScopeGuard([&] {
            holdListings = false;
            listings->waitForDone();
        });
        QTRY_COMPARE(listingsHeld.load(), listingThreads);

        QSignalSpy dataChanged(&model, &QAbstractItemModel::dataChanged);
        model.setPath(dirB.path());
        QVERIFY(model.loading());
        model.recount();
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
        QCOMPARE(dataChanged.count(), 0);
        if (const int row = model.indexOf("fromA"); row >= 0)
            QCOMPARE(model.get(row).value("itemCount").toInt(), 0);

        // dirB must not have been cached with dirA's entries.
        {
            FolderModel probe;
            probe.setPath(dirB.path());
            QCOMPARE(probe.rowCount(), 0);
            probe.setPath(QString());
        }

        holdListings = false;
        listings->waitForDone();
        QTRY_VERIFY(!model.loading() && model.indexOf("fromB") == 0);
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.indexOf("fromA"), -1);
        QTRY_COMPARE(count("fromB"), 1);

        // Hold the global pool so a recount on dirB stays queued while we
        // navigate to dirC; navigating away must cancel the stale recount.
        QThreadPool *global = QThreadPool::globalInstance();
        global->waitForDone();
        std::atomic<bool> holdCounts = true;
        std::atomic<int> countsHeld = 0;
        const int globalThreads = global->maxThreadCount();
        for (int i = 0; i < globalThreads; ++i) {
            global->start([&] {
                ++countsHeld;
                while (holdCounts)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            });
        }
        const auto releaseCounts = qScopeGuard([&] {
            holdCounts = false;
            global->waitForDone();
        });
        QTRY_COMPARE(countsHeld.load(), globalThreads);

        write(dirB.filePath("fromB/b2.txt"), "b2");
        model.recount();
        model.setPath(dirC.path());
        QTRY_VERIFY(!model.loading() && model.indexOf("fromC") == 0);
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.indexOf("fromB"), -1);

        holdCounts = false;
        global->waitForDone();
        QTRY_COMPARE(count("fromC"), 2);
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.indexOf("fromB"), -1);

        // Recounting during a same-folder reload (whose listing is unchanged)
        // defers the recount until the listing lands instead of dropping it.
        write(dirC.filePath("fromC/c3.txt"), "3");
        listings->waitForDone();
        holdListings = true;
        listingsHeld = 0;
        for (int i = 0; i < listingThreads; ++i) {
            listings->start([&] {
                ++listingsHeld;
                while (holdListings)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            });
        }
        QTRY_COMPARE(listingsHeld.load(), listingThreads);

        model.reload();
        QVERIFY(model.loading());
        model.recount();
        global->waitForDone();
        QCoreApplication::processEvents();
        QCOMPARE(count("fromC"), 2);

        holdListings = false;
        listings->waitForDone();
        QTRY_VERIFY(!model.loading());
        QTRY_COMPARE(count("fromC"), 3);

        // Expanding a folder with uncounted subfolders while a full recount is
        // in flight carries the full recount forward instead of losing it.
        QVERIFY(QDir(dirD.path()).mkpath("alpha/inner"));
        write(dirD.filePath("alpha/inner/a.txt"), "a");
        QVERIFY(QDir(dirD.path()).mkdir("beta"));
        model.setPath(dirD.path());
        QTRY_VERIFY(!model.loading() && model.rowCount() == 2);
        QTRY_COMPARE(count("alpha"), 1);
        QTRY_COMPARE(count("beta"), 0);

        write(dirD.filePath("beta/b.txt"), "b");
        global->waitForDone();
        holdCounts = true;
        countsHeld = 0;
        for (int i = 0; i < globalThreads; ++i) {
            global->start([&] {
                ++countsHeld;
                while (holdCounts)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            });
        }
        QTRY_COMPARE(countsHeld.load(), globalThreads);

        model.recount();
        model.setExpanded(model.indexOf("alpha"), true);
        QTRY_COMPARE(model.rowCount(), 3);

        holdCounts = false;
        global->waitForDone();
        QTRY_COMPARE(count("beta"), 1);
        QTRY_COMPARE(model.get(model.indexOfPath(dirD.filePath("alpha/inner"))).value("itemCount").toInt(), 1);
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

    void gvfsMountsHaveNoTrashToMoveTo()
    {
        // A phone or camera under GVfs's FUSE root: g_file_trash answers
        // "Operation not supported" there, so Delete must ask and delete
        // for good instead. Reached through a link (the staging root's
        // Media/Apps) it is still the mount it leads to.
        const QString gvfs = QStringLiteral("/run/user/%1/gvfs").arg(getuid());
        QVERIFY(!FileOps::canTrash({gvfs + "/mtp:host=phone/Download/a.txt"}));
        QVERIFY(FileOps::canTrash({QDir::homePath() + "/a.txt"}));
        QVERIFY(!FileOps::canTrash({QDir::homePath() + "/a.txt", gvfs + "/afc:host=ipad,port=3/VLC/a.mkv"}));
        QVERIFY(FileOps::canTrash({gvfs + "-old/a.txt"}));

        if (QFileInfo(gvfs).isDir()) {
            QTemporaryDir dir;
            QVERIFY(QFile::link(gvfs, dir.filePath("Apps")));
            QVERIFY(!FileOps::canTrash({dir.filePath("Apps")}));
        }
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

    void fileOpsMoveAcrossDrivesPreservesModifiedTime()
    {
        const auto other = elsewhere();
        if (!other)
            QSKIP("Needs a second drive.");

        const auto setMtime = [](const QString &path, time_t sec) {
            const timespec times[2] = {{0, UTIME_OMIT}, {sec, 0}};
            return ::utimensat(AT_FDCWD, QFile::encodeName(path).constData(), times, AT_SYMLINK_NOFOLLOW) == 0;
        };
        const auto mtime = [](const QString &path) {
            struct stat st{};
            return ::lstat(QFile::encodeName(path).constData(), &st) == 0 ? st.st_mtim.tv_sec : time_t(-1);
        };

        QTemporaryDir from;
        const QString file = from.filePath("notes.txt");
        const QString folder = from.filePath("album");
        const QString nested = folder + "/photo.txt";
        const QString target = from.filePath("target.txt");
        const QString link = from.filePath("shortcut");
        QVERIFY(QDir().mkpath(folder));
        write(file, "notes");
        write(nested, "photo");
        write(target, "linked");
        QVERIFY(QFile::link(target, link));

        constexpr time_t fileTime = 981173106;
        constexpr time_t dirTime = 1000000000;
        constexpr time_t linkTime = 990000000;
        constexpr time_t targetTime = 970000000;
        QVERIFY(setMtime(file, fileTime));
        QVERIFY(setMtime(nested, fileTime));
        QVERIFY(setMtime(folder, dirTime));
        QVERIFY(setMtime(target, targetTime));
        QVERIFY(setMtime(link, linkTime));

        // Copying across drives leaves fresh modification times.
        const QString copyDest = other->filePath("copy-dest");
        QVERIFY(QDir().mkpath(copyDest));
        QString error;
        QCOMPARE(FileOps::transfer({file, folder, link}, copyDest, FileOps::Copy, &error),
                 QStringList({"notes.txt", "album", "shortcut"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(mtime(copyDest + "/notes.txt") > fileTime);
        QVERIFY(mtime(copyDest + "/album/photo.txt") > fileTime);
        QVERIFY(mtime(copyDest + "/album") > dirTime);
        QVERIFY(mtime(copyDest + "/shortcut") > linkTime);
        QCOMPARE(mtime(target), targetTime);

        const bool fileTimesWork = setMtime(copyDest + "/notes.txt", fileTime);
        const bool dirTimesWork = setMtime(copyDest + "/album", dirTime);
        const bool linkTimesWork = setMtime(copyDest + "/shortcut", linkTime);

        // Moving across drives keeps modification times where the drive allows it.
        const QString moveDest = other->filePath("move-dest");
        QVERIFY(QDir().mkpath(moveDest));
        QCOMPARE(FileOps::transfer({file, folder, link}, moveDest, FileOps::Move, &error),
                 QStringList({"notes.txt", "album", "shortcut"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(!QFileInfo::exists(file));
        QVERIFY(!QFileInfo::exists(folder));
        QVERIFY(!QFileInfo(link).isSymLink());
        QCOMPARE(contents(moveDest + "/notes.txt"), QByteArray("notes"));
        QCOMPARE(contents(moveDest + "/album/photo.txt"), QByteArray("photo"));
        QCOMPARE(QFileInfo(moveDest + "/shortcut").symLinkTarget(), target);
        QCOMPARE(mtime(target), targetTime);
        if (fileTimesWork) {
            QCOMPARE(mtime(moveDest + "/notes.txt"), fileTime);
            QCOMPARE(mtime(moveDest + "/album/photo.txt"), fileTime);
        }
        if (dirTimesWork)
            QCOMPARE(mtime(moveDest + "/album"), dirTime);
        if (linkTimesWork)
            QCOMPARE(mtime(moveDest + "/shortcut"), linkTime);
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
        QCOMPARE(ops.suggestNewFolderName(dir.path()), QString("Untitled Folder"));
        QCOMPARE(ops.createFolder(dir.path(), ops.suggestNewFolderName(dir.path())), QString());
        QCOMPARE(ops.suggestNewFolderName(dir.path()), QString("Untitled Folder 2"));
        QCOMPARE(ops.createFolder(dir.path(), ops.suggestNewFolderName(dir.path())), QString());
        QCOMPARE(done.count(), 2);
        QCOMPARE(done.takeFirst().at(1).toString(), QString("Untitled Folder"));
        QCOMPARE(done.takeFirst().at(1).toString(), QString("Untitled Folder 2"));
    }

    void folderSkipsLossyNonUtf8FilenameAliases()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray raw = QFile::encodeName(dir.filePath("victim-")) + '\xff';
        const QString valid = dir.filePath("victim-\uFFFD");
        QCOMPARE(::mkdir(raw.constData(), 0700), 0);
        const auto cleanup = qScopeGuard([&] { ::rmdir(raw.constData()); });
        write(valid, "valid sentinel");

        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(dir.path());
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 1);
        const QString path = model.get(0).value("path").toString();
        QCOMPARE(path, valid);
        model.selectOnly(0);
        const auto selected = model.selectedPaths();
        QCOMPARE(selected, QStringList({valid}));
        QVERIFY(FileOps().rename(selected.first(), "renamed").isEmpty());
        QFile renamed(dir.filePath("renamed"));
        QVERIFY(renamed.open(QIODevice::ReadOnly));
        QCOMPARE(renamed.readAll(), QByteArray("valid sentinel"));
        struct stat st{};
        QCOMPARE(::lstat(raw.constData(), &st), 0);
        QVERIFY(S_ISDIR(st.st_mode));
    }

    void folderKeepsLeadingBomInValidFilenamePaths()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString withBom = dir.filePath(QStringLiteral("\uFEFFname"));
        const QString plain = dir.filePath("name");
        const auto cleanup = qScopeGuard([&] { QFile::remove(withBom); });
        write(withBom, "with BOM");
        write(plain, "plain");
        QVERIFY(QFile::exists(withBom));
        QVERIFY(withBom != plain);
        QStringList paths;
        for (const auto &entry : FolderModel::list(dir.path(), false, "name", nullptr))
            paths << entry.path;
        QCOMPARE(paths.size(), 2);
        QVERIFY(paths.contains(withBom));
        QVERIFY(paths.contains(plain));
    }

    void folderSearchDoesNotDescendThroughFilenameAliases()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray raw = QFile::encodeName(dir.filePath("parent-")) + '\xff';
        const QString valid = dir.filePath("parent-\uFFFD");
        QCOMPARE(::mkdir(raw.constData(), 0700), 0);
        const auto cleanup = qScopeGuard([&] { ::rmdir(raw.constData()); });
        QVERIFY(QDir().mkdir(valid));
        write(valid + "/expected.txt", "valid sentinel");

        const auto matches = FolderModel::search(dir.path(), "expected", false, "name");
        QCOMPARE(matches.size(), 1);
        QCOMPARE(matches.first().path, valid + "/expected.txt");
        const auto parents = FolderModel::search(dir.path(), "parent", false, "name");
        QCOMPARE(parents.size(), 1);
        QCOMPARE(parents.first().path, valid);
    }

    void folderPeekUsesOnlyExactPicturePaths()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray raw = QFile::encodeName(dir.filePath("a-")) + "\xff.png";
        QCOMPARE(::mkdir(raw.constData(), 0700), 0);
        const auto cleanup = qScopeGuard([&] { ::rmdir(raw.constData()); });
        const QString valid = dir.filePath("a-\uFFFD.png");
        write(valid, "x");
        write(dir.filePath("b.png"), "x");

        FolderModel::Entry entry;
        entry.path = dir.path();
        FolderModel::summarize(entry, false);
        QCOMPARE(entry.itemCount, 2);
        QCOMPARE(entry.peek, QStringList({valid, dir.filePath("b.png")}));
        QCOMPARE(FolderModel::itemCount(dir.path(), false), 2);
    }

    void recentsDoNotResolveInvalidFilenameBytesToAnotherFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString valid = dir.filePath("victim-\uFFFD.txt");
        write(valid, "x");
        write(dir.filePath("ordinary.txt"), "x");
        write(dir.filePath("local.txt"), "x");
        const QByteArray url = QUrl::fromLocalFile(dir.path()).toEncoded();
        const QByteArray encodedPath = QUrl::fromLocalFile(dir.path()).path(QUrl::FullyEncoded).toLatin1();
        const QString xbel = dir.filePath("recently-used.xbel");
        write(xbel, "<xbel>"
                    "<bookmark href=\"file://tmp\" modified=\"2026-03-02T00:00:00Z\"/>"
                    "<bookmark href=\"" + url + "/victim-%FF.txt\" modified=\"2026-03-01T00:00:00Z\"/>"
                    "<bookmark href=\"" + url + "/ordinary.txt%00ignored\" modified=\"2026-02-15T00:00:00Z\"/>"
                    "<bookmark href=\"" + url + "/ordinary.txt\" modified=\"2026-02-01T00:00:00Z\"/>"
                    "<bookmark href=\"file://localhost" + encodedPath + "/local.txt\" modified=\"2026-01-15T00:00:00Z\"/>"
                    "<bookmark href=\"" + url + "/victim-%EF%BF%BD.txt\" modified=\"2026-01-01T00:00:00Z\"/>"
                    "</xbel>");

        const auto entries = FolderModel::listRecent(xbel, false);
        QCOMPARE(entries.size(), 3);
        QCOMPARE(entries.at(0).path, dir.filePath("ordinary.txt"));
        QCOMPARE(entries.at(1).path, dir.filePath("local.txt"));
        QCOMPARE(entries.at(2).path, valid);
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

    void clearingRecentsLeavesDesktopHistoryUntouched()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dataHome = dir.filePath("data");
        QVERIFY(QDir().mkpath(dataHome));
        const QString existingFile = dir.filePath("kept.txt");
        write(existingFile, "kept");
        const QString desktopHistory = dataHome + "/recently-used.xbel";
        const QByteArray desktopContents =
            "<?xml version=\"1.0\"?><xbel version=\"1.0\"><bookmark href=\""
            + QUrl::fromLocalFile(existingFile).toEncoded()
            + "\" modified=\"2026-03-02T00:00:00Z\"/></xbel>";
        write(desktopHistory, desktopContents);
        const auto dataHomeGuard = dataHomeAt(dataHome);

        const auto imported = FolderModel::listRecent(FolderModel::recentFile(), false);
        QCOMPARE(imported.size(), 1);
        QCOMPARE(imported.first().path, existingFile);
        QVERIFY(FolderModel::clearRecent());
        QCOMPARE(FolderModel::listRecent(FolderModel::recentFile(), false).size(), 0);
        QVERIFY(QFileInfo::exists(FolderModel::recentFile()));
        QFile desktopFile(desktopHistory);
        QVERIFY(desktopFile.open(QIODevice::ReadOnly));
        QCOMPARE(desktopFile.readAll(), desktopContents);
    }

    void importingEmptyDesktopRecentsCreatesMarker()
    {
        QTemporaryDir data;
        QVERIFY(data.isValid());
        const auto restore = dataHomeAt(data.path());

        QCOMPARE(FolderModel::listRecent(FolderModel::recentFile(), false).size(), 0);
        QFile recent(FolderModel::recentFile());
        QVERIFY(recent.exists());
        QVERIFY(recent.open(QIODevice::ReadOnly));
        QVERIFY(recent.readAll().contains("<xbel"));
    }

    void recordingRecentsKeepsUnavailableBookmarks()
    {
        QTemporaryDir data, files;
        QVERIFY(data.isValid());
        QVERIFY(files.isValid());
        const auto restore = dataHomeAt(data.path());
        const QString missing = data.filePath("offline/archive.txt");
        const QString opened = files.filePath("opened.txt");
        write(opened, "open");
        const QString recent = FolderModel::recentFile();
        QVERIFY(QDir().mkpath(QFileInfo(recent).absolutePath()));
        write(recent, "<xbel><bookmark href=\"" + QUrl::fromLocalFile(missing).toEncoded()
                      + "\" modified=\"2026-03-02T00:00:00Z\"/></xbel>");

        QVERIFY(FolderModel::recordRecent(opened));
        QFile saved(recent);
        QVERIFY(saved.open(QIODevice::ReadOnly));
        const QByteArray contents = saved.readAll();
        QVERIFY(contents.contains(QUrl::fromLocalFile(missing).toEncoded()));
        QVERIFY(contents.contains(QUrl::fromLocalFile(opened).toEncoded()));
    }

    void recentsWatchTheirDirectoryWhenFirstImportCreatesTheFile()
    {
        QTemporaryDir data, files;
        QVERIFY(data.isValid());
        QVERIFY(files.isValid());
        const auto restore = dataHomeAt(data.path());
        const QString first = files.filePath("first.txt");
        const QString second = files.filePath("second.txt");
        write(first, "first");
        write(second, "second");
        const QByteArray desktopContents =
            "<xbel><bookmark href=\"" + QUrl::fromLocalFile(first).toEncoded()
            + "\" modified=\"2026-03-02T00:00:00Z\"/></xbel>";
        write(data.filePath("recently-used.xbel"), desktopContents);

        FolderModel model;
        QSignalSpy loaded(&model, &FolderModel::loaded);
        model.setPath(FolderModel::recentPath());
        QVERIFY(loaded.wait(3000));
        QCOMPARE(model.count(), 1);
        QVERIFY(FolderModel::recordRecent(second));
        QTRY_COMPARE_WITH_TIMEOUT(model.count(), 2, 3000);
        QCOMPARE(model.get(0).value("path").toString(), second);
        QCOMPARE(model.get(1).value("path").toString(), first);
    }

    void recentsPreserveTimestampsDeduplicateAndHandleSpecialPaths()
    {
        QTemporaryDir data, files;
        QVERIFY(data.isValid());
        QVERIFY(files.isValid());
        const auto restore = dataHomeAt(data.path());

        const QString oldFile = files.filePath("old.txt");
        const QString specialFile = files.filePath("a #b?c%20é.txt");
        write(oldFile, "old");
        write(specialFile, "special");
        const QString recent = FolderModel::recentFile();
        QVERIFY(QDir().mkpath(QFileInfo(recent).absolutePath()));
        const QByteArray oldHref = QUrl::fromLocalFile(oldFile).toEncoded();
        write(recent,
              "<xbel version=\"1.0\">"
              "<bookmark href=\"" + oldHref + "\" modified=\"2025-01-02T03:04:05Z\"/>"
              "<bookmark href=\"" + oldHref + "\" modified=\"2024-01-01T00:00:00Z\"/>"
              "</xbel>");

        // Directories and missing files aren't recorded.
        QVERIFY(!FolderModel::recordRecent(files.path()));
        QVERIFY(!FolderModel::recordRecent(files.filePath("missing.txt")));

        // openWith() with an unknown desktop app ID does not record the file.
        FileOps ops;
        ops.openWith(specialFile, QStringLiteral("folio-nonexistent-app-id.desktop"));
        const auto beforeRecord = FolderModel::listRecent(recent, false);
        QCOMPARE(beforeRecord.size(), 1);
        QCOMPARE(beforeRecord.first().path, oldFile);

        QVERIFY(FolderModel::recordRecent(specialFile));
        const auto listed = FolderModel::listRecent(recent, false);
        QCOMPARE(listed.size(), 2);
        QCOMPARE(listed.at(0).path, specialFile);
        QCOMPARE(listed.at(1).path, oldFile);

        // Existing entry is deduplicated and keeps its original timestamp.
        QFile saved(recent);
        QVERIFY(saved.open(QIODevice::ReadOnly));
        const QByteArray xml = saved.readAll();
        QCOMPARE(xml.count(oldHref), 1);
        QVERIFY(xml.contains("2025-01-02T03:04:05"));

        // Folio's own Recents file is kept owner-only (0600).
        const QFileDevice::Permissions perms = QFileInfo(recent).permissions();
        QVERIFY((perms & (QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup
                          | QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther)) == 0);
        QVERIFY((perms & (QFileDevice::ReadOwner | QFileDevice::WriteOwner))
                == (QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    }

    void recentsPreserveVisibleEntriesBeyondUnfilteredTwoHundred()
    {
        QTemporaryDir data, files;
        QVERIFY(data.isValid());
        QVERIFY(files.isValid());
        const auto restore = dataHomeAt(data.path());

        const QString oldVisible = files.filePath("still-here.txt");
        const QString newlyOpened = files.filePath("new.txt");
        write(oldVisible, "keep");
        write(newlyOpened, "new");

        QByteArray xml = "<xbel version=\"1.0\">";
        for (int i = 0; i < 205; ++i) {
            const QString missing = files.filePath(QString("gone-%1.txt").arg(i));
            xml += "<bookmark href=\"" + QUrl::fromLocalFile(missing).toEncoded()
                + "\" modified=\"2026-03-02T00:00:00Z\"/>";
        }
        xml += "<bookmark href=\"" + QUrl::fromLocalFile(oldVisible).toEncoded()
            + "\" modified=\"2026-03-01T00:00:00Z\"/></xbel>";
        const QString recent = FolderModel::recentFile();
        QVERIFY(QDir().mkpath(QFileInfo(recent).absolutePath()));
        write(recent, xml);

        QVERIFY(FolderModel::recordRecent(newlyOpened));
        const auto listed = FolderModel::listRecent(recent, false);
        QCOMPARE(listed.size(), 2);
        QCOMPARE(listed.at(0).path, newlyOpened);
        QCOMPARE(listed.at(1).path, oldVisible);
    }

    void recentsAsyncWriteRecordsAndRespectsClear()
    {
        QTemporaryDir data, files;
        QVERIFY(data.isValid());
        QVERIFY(files.isValid());
        const auto restore = dataHomeAt(data.path());

        const QString first = files.filePath("first.txt");
        const QString second = files.filePath("second.txt");
        write(first, "1");
        write(second, "2");

        FolderModel::recordRecentAsync(first);
        QTRY_COMPARE_WITH_TIMEOUT(FolderModel::listRecent(FolderModel::recentFile(), false).size(), 1, 3000);
        QCOMPARE(FolderModel::listRecent(FolderModel::recentFile(), false).first().path, first);

        // Clearing immediately after queuing an async write leaves Recents empty.
        FolderModel::recordRecentAsync(second);
        QVERIFY(FolderModel::clearRecent());
        QTest::qWait(100);
        QCOMPARE(FolderModel::listRecent(FolderModel::recentFile(), false).size(), 0);

        // Clearing removes future-dated bookmarks and still allows subsequent opens.
        const QString recent = FolderModel::recentFile();
        write(recent, "<xbel version=\"1.0\"><bookmark href=\""
                      + QUrl::fromLocalFile(first).toEncoded()
                      + "\" modified=\"2099-01-01T00:00:00Z\"/></xbel>");
        QVERIFY(FolderModel::clearRecent());
        QCOMPARE(FolderModel::listRecent(recent, false).size(), 0);
        QVERIFY(FolderModel::recordRecent(second));
        const auto afterClear = FolderModel::listRecent(recent, false);
        QCOMPARE(afterClear.size(), 1);
        QCOMPARE(afterClear.first().path, second);
    }

    void recentsAsyncRejectsCrossProcessClearAndKeepsPostClearOpens()
    {
        QTemporaryDir data, files;
        QVERIFY(data.isValid());
        QVERIFY(files.isValid());
        const auto restore = dataHomeAt(data.path());

        const QString first = files.filePath("first.txt");
        const QString preClear = files.filePath("pre-clear.txt");
        const QString postClear = files.filePath("post-clear.txt");
        const QString postLocalClear = files.filePath("post-local-clear.txt");
        write(first, "1");
        write(preClear, "2");
        write(postClear, "3");
        write(postLocalClear, "4");

        // Initialize Folio's XBEL file at generation 0.
        QVERIFY(FolderModel::recordRecent(first));
        const QString recent = FolderModel::recentFile();

        // Cross-process clear while the writer pool is busy must reject opens
        // queued before the clear (even though committedClearSeq() didn't change).
        {
            QLockFile lock(recent + QStringLiteral(".lock"));
            QVERIFY(lock.tryLock(1000));
            const auto unlock = qScopeGuard([&] { lock.unlock(); });

            FolderModel::recordRecentAsync(first);
            QVERIFY(FolderModel::listingPool().waitForDone(3000));
            FolderModel::recordRecentAsync(preClear);
            QVERIFY(FolderModel::listingPool().waitForDone(3000));

            // Simulate another Folio process clearing Recents and bumping generation.
            write(recent, "<?xml version=\"1.0\"?><xbel version=\"1.0\" generation=\"1\"/>");
        }

        // Queue a post-clear open as a FIFO fence behind first and preClear.
        FolderModel::recordRecentAsync(postClear);
        QTRY_COMPARE_WITH_TIMEOUT(FolderModel::listRecent(recent, false).size(), 1, 3000);
        const auto afterCrossProcess = FolderModel::listRecent(recent, false);
        QCOMPARE(afterCrossProcess.size(), 1);
        QCOMPARE(afterCrossProcess.first().path, postClear);

        // An open queued immediately after an in-process clearRecentAsync() must
        // observe the post-clear generation and be kept once the clear finishes.
        QObject ctx;
        bool clearDone = false;
        bool clearOk = false;
        {
            QLockFile lock(recent + QStringLiteral(".lock"));
            QVERIFY(lock.tryLock(1000));
            const auto unlock = qScopeGuard([&] { lock.unlock(); });

            FolderModel::clearRecentAsync(&ctx, [&](bool ok) {
                clearDone = true;
                clearOk = ok;
            });
            FolderModel::recordRecentAsync(postLocalClear);
        }

        QTRY_VERIFY_WITH_TIMEOUT(clearDone, 3000);
        QVERIFY(clearOk);
        QTRY_COMPARE_WITH_TIMEOUT(FolderModel::listRecent(recent, false).size(), 1, 3000);
        const auto afterLocalClear = FolderModel::listRecent(recent, false);
        QCOMPARE(afterLocalClear.size(), 1);
        QCOMPARE(afterLocalClear.first().path, postLocalClear);
    }

    void recentsAsyncOutOfOrderChecksDoNotDemoteNewerOpens()
    {
        QTemporaryDir data, files;
        QVERIFY(data.isValid());
        QVERIFY(files.isValid());
        const auto restore = dataHomeAt(data.path());

        const QString first = files.filePath("first.txt");
        const QString second = files.filePath("second.txt");
        const QString third = files.filePath("third.txt");
        const QString future = files.filePath("future.txt");
        write(first, "1");
        write(second, "2");
        write(third, "3");
        write(future, "4");

        QVERIFY(FolderModel::listingPool().waitForDone(3000));
        const int threads = FolderModel::listingPool().maxThreadCount();
        QSemaphore started(0);
        QSemaphore release(0);
        bool released = false;
        const auto unblock = qScopeGuard([&] {
            if (!released) {
                released = true;
                release.release(threads);
            }
            FolderModel::listingPool().waitForDone(3000);
        });
        for (int i = 0; i < threads; ++i) {
            FolderModel::listingPool().start([&] {
                started.release();
                release.acquire();
            });
        }
        QVERIFY(started.tryAcquire(threads, 3000));

        // Queue an older async open of `first` while listingPool() is saturated.
        FolderModel::recordRecentAsync(first);
        QTest::qWait(20);
        QVERIFY(FolderModel::recordRecent(second));
        QTest::qWait(20);
        QVERIFY(FolderModel::recordRecent(first));

        // Let the older background check finish after the newer open of `first`.
        released = true;
        release.release(threads);
        QVERIFY(FolderModel::listingPool().waitForDone(3000));

        // Fence behind the stale async write on recentWriterPool().
        QTest::qWait(20);
        FolderModel::recordRecentAsync(third);
        const QString recent = FolderModel::recentFile();
        QTRY_COMPARE_WITH_TIMEOUT(FolderModel::listRecent(recent, false).size(), 3, 3000);
        const auto listed = FolderModel::listRecent(recent, false);
        QCOMPARE(listed.size(), 3);
        QCOMPARE(listed.at(0).path, third);
        QCOMPARE(listed.at(1).path, first);
        QCOMPARE(listed.at(2).path, second);

        // Reopening a future-dated imported entry still replaces its future timestamp.
        write(recent, "<?xml version=\"1.0\"?><xbel version=\"1.0\"><bookmark href=\""
                      + QUrl::fromLocalFile(future).toEncoded()
                      + "\" modified=\"2099-01-01T00:00:00Z\"/></xbel>");
        QVERIFY(FolderModel::recordRecent(future));
        QTest::qWait(20);
        QVERIFY(FolderModel::recordRecent(second));
        const auto afterReopen = FolderModel::listRecent(recent, false);
        QCOMPARE(afterReopen.size(), 2);
        QCOMPARE(afterReopen.at(0).path, second);
        QCOMPARE(afterReopen.at(1).path, future);
    }

    void recentsHandleCorruptAndUnreadableFiles()
    {
        // Corrupt desktop XBEL imports valid bookmarks before the error and
        // still produces a well-formed Folio XBEL file.
        {
            QTemporaryDir data, files;
            QVERIFY(data.isValid());
            QVERIFY(files.isValid());
            const auto restore = dataHomeAt(data.path());
            const QString good = files.filePath("good.txt");
            write(good, "ok");
            write(data.filePath("recently-used.xbel"),
                  "<xbel version=\"1.0\"><bookmark href=\"" + QUrl::fromLocalFile(good).toEncoded()
                  + "\" modified=\"2026-03-02T00:00:00Z\"/><bookmark href=\"file:///broken");

            const auto entries = FolderModel::listRecent(FolderModel::recentFile(), false);
            QCOMPARE(entries.size(), 1);
            QCOMPARE(entries.first().path, good);
            QFile migrated(FolderModel::recentFile());
            QVERIFY(migrated.open(QIODevice::ReadOnly));
            QVERIFY(migrated.readAll().contains("</xbel>"));
        }

        // Backend::clearRecents() clears Folio's list and reloads the active Recents view.
        {
            QTemporaryDir data, files;
            QVERIFY(data.isValid());
            QVERIFY(files.isValid());
            const auto restore = dataHomeAt(data.path());
            const QString opened = files.filePath("opened.txt");
            write(opened, "x");
            QVERIFY(FolderModel::recordRecent(opened));

            Backend backend(files.path());
            backend.navigate(FolderModel::recentPath());
            QTRY_COMPARE(backend.folder()->count(), 1);
            backend.clearRecents();
            QTRY_COMPARE(backend.folder()->count(), 0);
            QVERIFY(backend.message().isEmpty());
        }

        if (::geteuid() != 0) {
            // Unreadable desktop XBEL still writes an empty marker and never blocks recordRecent().
            QTemporaryDir data, files;
            QVERIFY(data.isValid());
            QVERIFY(files.isValid());
            const auto restore = dataHomeAt(data.path());
            const QString desktop = data.filePath("recently-used.xbel");
            write(desktop, "<xbel/>");
            QVERIFY(QFile::setPermissions(desktop, QFileDevice::Permissions{}));
            const auto restoreDesktop = qScopeGuard([&] {
                QFile::setPermissions(desktop, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            });

            QCOMPARE(FolderModel::listRecent(FolderModel::recentFile(), false).size(), 0);
            QVERIFY(QFileInfo::exists(FolderModel::recentFile()));

            // Unreadable existing Folio XBEL is not silently wiped by recordRecent().
            const QString kept = files.filePath("kept.txt");
            const QString next = files.filePath("next.txt");
            write(kept, "kept");
            write(next, "next");
            QVERIFY(FolderModel::recordRecent(kept));
            const QString own = FolderModel::recentFile();
            QVERIFY(QFile::setPermissions(own, QFileDevice::Permissions{}));
            const auto restoreOwn = qScopeGuard([&] {
                QFile::setPermissions(own, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            });
            QVERIFY(!FolderModel::recordRecent(next));
            QVERIFY(QFile::setPermissions(own, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
            const auto still = FolderModel::listRecent(own, false);
            QCOMPARE(still.size(), 1);
            QCOMPARE(still.first().path, kept);

            // If Folio's data directory is read-only so migration can't write,
            // listRecent() falls back to reading the shared desktop history.
            QTemporaryDir roData, roFiles;
            QVERIFY(roData.isValid());
            QVERIFY(roFiles.isValid());
            const auto roRestore = dataHomeAt(roData.path());
            const QString desktopVisible = roFiles.filePath("desktop.txt");
            write(desktopVisible, "visible");
            write(roData.filePath("recently-used.xbel"),
                  "<xbel version=\"1.0\"><bookmark href=\"" + QUrl::fromLocalFile(desktopVisible).toEncoded()
                  + "\" modified=\"2026-03-02T00:00:00Z\"/></xbel>");
            const QString folioDir = roData.filePath("folio");
            QVERIFY(QDir().mkpath(folioDir));
            QVERIFY(QFile::setPermissions(folioDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
            const auto restoreFolioDir = qScopeGuard([&] {
                QFile::setPermissions(folioDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
            });
            const auto fallback = FolderModel::listRecent(FolderModel::recentFile(), false);
            QCOMPARE(fallback.size(), 1);
            QCOMPARE(fallback.first().path, desktopVisible);
            QVERIFY(!QFileInfo::exists(FolderModel::recentFile()));
        }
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
        QVector<FolderModel::Entry> e(5);
        e[0].name = "b.txt"; e[0].kind = "text"; e[0].extension = "TXT"; e[0].size = 10; e[0].modified = QDateTime::fromSecsSinceEpoch(300);
        e[1].name = "a.png"; e[1].kind = "image"; e[1].extension = "PNG"; e[1].size = 500; e[1].modified = QDateTime::fromSecsSinceEpoch(100);
        e[2].name = "c.txt"; e[2].kind = "text"; e[2].extension = "TXT"; e[2].size = 99; e[2].modified = QDateTime::fromSecsSinceEpoch(200);
        e[3].name = "Zeta"; e[3].isDir = true; e[3].kind = "folder"; e[3].modified = QDateTime::fromSecsSinceEpoch(150);
        e[4].name = "pack.zip"; e[4].kind = "archive"; e[4].extension = "ZIP"; e[4].size = 50; e[4].modified = QDateTime::fromSecsSinceEpoch(50);
        auto order = [&](const QString &sort, bool foldersFirst) {
            auto copy = e;
            FolderModel::sortEntries(copy, sort, QLocale(), foldersFirst);
            QStringList names;
            for (const auto &x : copy) names << x.name;
            return names.join(' ');
        };
        // Default: mixed (macOS Finder style).
        QCOMPARE(order("name", false), QString("a.png b.txt c.txt pack.zip Zeta"));
        QCOMPARE(order("kind", false), QString("pack.zip Zeta a.png b.txt c.txt"));
        QCOMPARE(order("modified", false), QString("b.txt c.txt Zeta a.png pack.zip"));
        QCOMPARE(order("oldest", false), QString("pack.zip a.png Zeta c.txt b.txt"));
        QCOMPARE(order("size", false), QString("a.png c.txt pack.zip b.txt Zeta"));

        // Folders first enabled: folders stay at the top in every order.
        QCOMPARE(order("name", true), QString("Zeta a.png b.txt c.txt pack.zip"));
        QCOMPARE(order("kind", true), QString("Zeta pack.zip a.png b.txt c.txt"));
        QCOMPARE(order("modified", true), QString("Zeta b.txt c.txt a.png pack.zip"));
        QCOMPARE(order("oldest", true), QString("Zeta pack.zip a.png c.txt b.txt"));
        QCOMPARE(order("size", true), QString("Zeta a.png c.txt pack.zip b.txt"));
    }

    void backendRemembersFoldersFirst()
    {
        QTemporaryDir home, config;
        QDir(home.path()).mkpath("zdir");
        write(home.filePath("a.txt"), "x");
        const QString settings = config.filePath("folio.conf");
        Backend::setSettingsFile(settings);
        const auto reset = qScopeGuard([] { Backend::setSettingsFile({}); });

        Backend a(home.path()), b(home.path());
        QVERIFY(!a.foldersFirst());
        QVERIFY(!b.foldersFirst());
        a.navigate(home.path());
        b.navigate(home.path());
        QTRY_COMPARE(a.folder()->count(), 2);
        QTRY_COMPARE(b.folder()->count(), 2);
        QCOMPARE(a.folder()->get(0).value("name").toString(), QString("a.txt"));

        // Toggling foldersFirst updates live backends and persists to settings.
        a.setFoldersFirst(true);
        QVERIFY(a.foldersFirst());
        QVERIFY(b.foldersFirst());
        QVERIFY(Backend::foldersFirstDefault());
        QTRY_COMPARE(a.folder()->get(0).value("name").toString(), QString("zdir"));
        QTRY_COMPARE(b.folder()->get(0).value("name").toString(), QString("zdir"));

        // A fresh backend picks up the persisted preference.
        Backend c(home.path());
        QVERIFY(c.foldersFirst());
        c.navigate(home.path());
        QTRY_COMPARE(c.folder()->count(), 2);
        QCOMPARE(c.folder()->get(0).value("name").toString(), QString("zdir"));

        // Toggling back off restores mixed order.
        c.setFoldersFirst(false);
        QVERIFY(!a.foldersFirst());
        QVERIFY(!Backend::foldersFirstDefault());
        QTRY_COMPARE(a.folder()->get(0).value("name").toString(), QString("a.txt"));

        // An external Folio process (e.g. a portal file chooser) changing the
        // preference on disk syncs across all live panes when activated.
        {
            QSettings ext(settings, QSettings::IniFormat);
            ext.setValue("foldersFirst", true);
            ext.sync();
        }
        a.keepWorkingDirectory();
        QVERIFY(a.foldersFirst());
        QVERIFY(b.foldersFirst());
        QTRY_COMPARE(a.folder()->get(0).value("name").toString(), QString("zdir"));
        QTRY_COMPARE(b.folder()->get(0).value("name").toString(), QString("zdir"));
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
            e.size = e.isDir ? 0 : i % 3;
            e.modified = QDateTime::fromSecsSinceEpoch(i % 5);
            e.extension = e.isDir ? QString() : QFileInfo(e.name).suffix().toUpper();
            e.kind = e.isDir ? QString("folder") : (i % 2 ? QString("text") : QString("image"));
            entries.push_back(e);
        }
        std::mt19937 shuffle(7);
        std::shuffle(entries.begin(), entries.end(), shuffle);
        for (const QLocale &locale : {QLocale("en_US"), QLocale("sv_SE"), QLocale::c()}) {
            for (const QString &sort : FolderModel::sortModes()) {
                for (bool foldersFirst : {false, true}) {
                    auto keyed = entries, compared = entries;
                    FolderModel::sortEntries(keyed, sort, locale, foldersFirst);
                    std::stable_sort(compared.begin(), compared.end(), FolderModel::before(sort, locale, foldersFirst));
                    QStringList a, b;
                    for (int i = 0; i < keyed.size(); ++i) {
                        a << keyed[i].path;
                        b << compared[i].path;
                    }
                    QCOMPARE(a, b);
                }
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
        QCOMPARE(right.createFolder(dir.path(), "sub"), QString("Try again once the work under way is done."));
        right.duplicate(dir.filePath("c.txt"));
        QCOMPARE(failed.count(), 2);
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
        QTemporaryDir home, data;
        const auto restoreData = dataHomeAt(data.path());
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
        QTRY_VERIFY(!kept.folder()->loading());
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
        const QString path = sourceFolder() + "/../share/org.omarchy.folio.FileManager1.service";
        QVERIFY2(QFileInfo::exists(path), qPrintable(path + " is missing"));
        QVERIFY2(!QFileInfo::exists(sourceFolder() + "/../share/org.freedesktop.FileManager1.service"),
                 "FileManager1 service file must be app-prefixed so it does not collide with nautilus");
        const QSettings service(path, QSettings::IniFormat);
        QCOMPARE(service.value("D-BUS Service/Name").toString(), QString("org.freedesktop.FileManager1"));
        QCOMPARE(service.value("D-BUS Service/Exec").toString(), QString("/usr/bin/folio --file-manager-service"));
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

    void fileManager1ServiceAndShowItemWhileLoading()
    {
        // D-Bus activation file must exist so cold "Show in folder" activates
        // Folio and delivers ShowItems with the target filename intact (#127).
        QFile service(QFileInfo(sourceFolder()).absolutePath() + "/share/org.omarchy.folio.FileManager1.service");
        QVERIFY(service.open(QIODevice::ReadOnly));
        const QString body = QString::fromUtf8(service.readAll());
        QVERIFY(body.contains("Name=org.freedesktop.FileManager1"));
        QVERIFY(body.contains("Exec=/usr/bin/folio --file-manager-service"));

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

        // suggestNewFolderName and createFolder treat a dangling symlink at "Untitled Folder" as taken.
        QCOMPARE(ops.suggestNewFolderName(dir.path()), QString("Untitled Folder 2"));
        QCOMPARE(ops.createFolder(dir.path(), "Untitled Folder"), QString("Untitled Folder already exists here."));
        QCOMPARE(ops.createFolder(dir.path(), ops.suggestNewFolderName(dir.path())), QString());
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
        const auto opened = [&] {
            QList<Backend *> backends;
            for (QWindow *w : QGuiApplication::topLevelWindows())
                if (qmlContext(w) && qmlContext(w)->engine() == &engine && w->isVisible())
                    backends << qmlContext(w)->contextProperty("backend").value<Backend *>();
            return backends;
        };
        const auto closeWindows = qScopeGuard([&] {
            for (QWindow *w : QGuiApplication::topLevelWindows())
                if (qmlContext(w) && qmlContext(w)->engine() == &engine)
                    w->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        });

        // Non-local URIs do not open a window.
        fm.ShowItems({QStringLiteral("https://example.com/file.txt")}, {});
        QCOMPARE(opened().size(), 0);

        // Cold ShowItems with a trailing slash opens the parent folder and selects "sub"
        // (not "aaa", the first alphabetical entry, and not descending into "sub").
        const QString subUri = QUrl::fromLocalFile(dir.filePath("sub")).toString();
        fm.ShowItems({subUri + "/"}, {});
        QCOMPARE(opened().size(), 1);
        Backend *first = windows.latest();
        QVERIFY(first);
        QCOMPARE(first->path(), dir.path());
        QTRY_VERIFY(!first->folder()->loading());
        auto *window = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
        QVERIFY(window);
        auto *pane = window->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        QTRY_COMPARE(pane->property("current").toMap().value("name").toString(), QString("sub"));

        // Warm ShowItems and ShowFolders open new windows on the active workspace
        // without navigating existing windows (#261).
        fm.ShowFolders({subUri + "/"}, {});
        QCOMPARE(opened().size(), 2);
        QCOMPARE(first->path(), dir.path());
        QCOMPARE(windows.latest()->path(), dir.filePath("sub"));

        fm.ShowItems({subUri + "///"}, {});
        QCOMPARE(opened().size(), 3);
        QCOMPARE(windows.latest()->path(), dir.path());
        QTRY_COMPARE(windows.latest()->folder()->selectedPaths(), QStringList{dir.filePath("sub")});

        // Root `/` URI must not be stripped to empty in ShowItems or ShowFolders.
        fm.ShowItems({QStringLiteral("file:///")}, {});
        QCOMPARE(opened().size(), 4);
        QCOMPARE(windows.latest()->path(), QString("/"));
        QCOMPARE(windows.latest()->takeSelection(), QString());

        fm.ShowFolders({QStringLiteral("file:///")}, {});
        QCOMPARE(opened().size(), 5);
        QCOMPARE(windows.latest()->path(), QString("/"));

        // A stale/deleted folder URI opens Home with the error banner instead
        // of leaving a blank window with no folder loaded.
        fm.ShowFolders({QUrl::fromLocalFile(dir.filePath("gone-folder")).toString()}, {});
        QCOMPARE(opened().size(), 6);
        QCOMPARE(windows.latest()->path(), QDir::homePath());
        QVERIFY(!windows.latest()->message().isEmpty());

        // ShowItems on a hidden dotfile enables hidden files in the new window
        // so the requested item is listed and selected.
        write(dir.filePath(".secret"), "s");
        fm.ShowItems({QUrl::fromLocalFile(dir.filePath(".secret")).toString()}, {});
        QCOMPARE(opened().size(), 7);
        QVERIFY(windows.latest()->folder()->showHidden());
        QTRY_COMPARE(windows.latest()->folder()->selectedPaths(), QStringList{dir.filePath(".secret")});

        // Cold `--file-manager-service` startup exits non-zero without opening
        // a Home window when the session bus is unavailable.
        QProcess proc;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        // Qt can discover the session bus at XDG_RUNTIME_DIR/bus when this
        // variable is empty, so point directly at an absent socket instead.
        env.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"),
                   QStringLiteral("unix:path=/nonexistent/folio-test-bus"));
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        proc.setProcessEnvironment(env);
        proc.start(QCoreApplication::applicationDirPath() + QStringLiteral("/folio"),
                   {QStringLiteral("--file-manager-service")});
        QVERIFY(proc.waitForFinished(5000));
        QCOMPARE(proc.exitStatus(), QProcess::NormalExit);
        QCOMPARE(proc.exitCode(), 1);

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
    }

    void folderModelQmlInitLoadsOnceWithFullCacheKey()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        write(dir.filePath(".hidden.txt"), "h");
        write(dir.filePath("a.txt"), "a");
        write(dir.filePath("b.bin"), "b");

        // Warm the recentListings cache for this exact (path, showHidden, sort, filter) key.
        FolderModel warm;
        warm.setShowHidden(true);
        warm.setSortMode("modified");
        warm.setFilter({"*.txt"});
        warm.setPath(dir.path());
        QTRY_VERIFY(!warm.loading() && warm.rowCount() == 2);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty("testPath", dir.path());
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import Folio
            FolderModel {
                property int loadedCount: 0
                property int syncCount: -1
                path: testPath
                showHidden: true
                sortMode: "modified"
                filter: ["*.txt"]
                onLoaded: {
                    loadedCount++
                    if (syncCount < 0)
                        syncCount = count
                }
            }
        )", QUrl("qrc:/FolioUI/FolderModelInitTest.qml"));
        std::unique_ptr<QObject> obj(component.create());
        QVERIFY2(obj, qPrintable(component.errorString()));
        auto *model = qobject_cast<FolderModel *>(obj.get());
        QVERIFY(model);
        // componentComplete() applies all properties before cache lookup, so the
        // model hits cache synchronously once instead of reloading per property.
        QCOMPARE(model->rowCount(), 2);
        QCOMPARE(obj->property("syncCount").toInt(), 2);
        QCOMPARE(obj->property("loadedCount").toInt(), 1);
        QTRY_VERIFY(!model->loading());
        QCOMPARE(obj->property("loadedCount").toInt(), 2);
        QCOMPARE(model->rowCount(), 2);
    }

    void fileOpsFolderCopyReportsByteProgress()
    {
        QTemporaryDir from, to;
        QVERIFY(from.isValid() && to.isValid());
        QVERIFY(QDir(from.path()).mkpath("bios"));
        QVERIFY(QDir(from.path()).mkpath("roms/sub"));
        write(from.filePath("bios/a.bin"), QByteArray(4000, 'a'));
        write(from.filePath("roms/sub/b.bin"), QByteArray(6000, 'b'));
        // Symlink loop inside a copied folder must not hang sizing or inflate totalBytes.
        QVERIFY(QFile::link(from.filePath("roms"), from.filePath("roms/loop")));

        // Direct transfer() measures nested folder bytes without following symlinks.
        {
            FileOps::Job job;
            QString error;
            const QStringList made = FileOps::transfer({from.filePath("bios"), from.filePath("roms")}, to.path(),
                                                       FileOps::Copy, &error, {}, &job);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(made, QStringList({"bios", "roms"}));
            QCOMPARE(job.totalBytes.load(), qint64(10000));
            QCOMPARE(job.bytes.load(), qint64(10000));
        }

        // Skipped clashes are excluded from totalBytes.
        {
            FileOps::Job job;
            QString error;
            const QHash<QString, FileOps::Choice> choices{{from.filePath("bios"), FileOps::Skip},
                                                          {from.filePath("roms"), FileOps::KeepBoth}};
            const QStringList made = FileOps::transfer({from.filePath("bios"), from.filePath("roms")}, to.path(),
                                                       FileOps::Copy, &error, choices, &job);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(made.size(), 1);
            QCOMPARE(job.totalBytes.load(), qint64(6000));
            QCOMPARE(job.bytes.load(), qint64(6000));
        }

        // Same-drive move renames in place without scanning, while a fallback copy
        // measures bytes and honours cancellation before creating the destination.
        {
            QTemporaryDir mvFrom, mvTo;
            QVERIFY(QDir(mvFrom.path()).mkpath("folder"));
            write(mvFrom.filePath("folder/data.bin"), QByteArray(5000, 'm'));
            FileOps::Job job;
            QString error;
            const QStringList made = FileOps::transfer({mvFrom.filePath("folder")}, mvTo.path(), FileOps::Move, &error, {}, &job);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(made, QStringList({"folder"}));
            QCOMPARE(job.totalBytes.load(), qint64(0));
            QCOMPARE(job.bytes.load(), qint64(0));

            FileOps::drivesRefuseNoReplace = true;
            const auto restoreFlag = qScopeGuard([] { FileOps::drivesRefuseNoReplace = false; });
            FileOps::Job fallbackJob;
            const QStringList movedBack = FileOps::transfer({mvTo.filePath("folder")}, mvFrom.path(), FileOps::Move, &error, {}, &fallbackJob);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(movedBack, QStringList({"folder"}));
            QCOMPARE(fallbackJob.totalBytes.load(), qint64(5000));
            QCOMPARE(fallbackJob.bytes.load(), qint64(5000));

            FileOps::Job cancelledJob;
            cancelledJob.cancelled = true;
            const QStringList none = FileOps::transfer({mvFrom.filePath("folder")}, mvTo.path(), FileOps::Move, &error, {}, &cancelledJob);
            QVERIFY(none.isEmpty());
            QVERIFY(!QFileInfo::exists(mvTo.filePath("folder")));
        }

        // Copying two folders reports byte progress and a determinate fraction instead
        // of sticking on "Copying 2 of 2 items…".
        {
            QTemporaryDir liveTo;
            const QByteArray pipe = QFile::encodeName(from.filePath("roms/pipe"));
            QVERIFY(mkfifo(pipe.constData(), 0600) == 0);
            const auto removePipe = qScopeGuard([&] { QFile::remove(from.filePath("roms/pipe")); });

            FileOps ops;
            QCOMPARE(ops.progress(), qreal(-1));
            ops.copy({from.filePath("bios"), from.filePath("roms")});
            ops.paste(liveTo.path());

            int writer = -1;
            const auto finish = qScopeGuard([&] {
                if (writer >= 0)
                    close(writer);
                QTRY_VERIFY(ops.busy().isEmpty());
            });
            QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
            QTRY_VERIFY(ops.progress() >= 0.4 && ops.progress() <= 1.0);
            QVERIFY2(ops.busy().startsWith(QStringLiteral("Copying 2 items:")), qPrintable(ops.busy()));
            QVERIFY2(ops.busy().contains(QStringLiteral(" of ")), qPrintable(ops.busy()));

            close(std::exchange(writer, -1));
            QTRY_VERIFY(ops.busy().isEmpty());
            QCOMPARE(ops.progress(), qreal(-1));
        }

        // Copying a single folder reports its name and byte progress.
        {
            QTemporaryDir oneFrom, oneTo;
            QVERIFY(QDir(oneFrom.path()).mkpath("huge/sub"));
            write(oneFrom.filePath("huge/sub/data.bin"), QByteArray(8000, 'h'));
            const QByteArray pipe = QFile::encodeName(oneFrom.filePath("huge/pipe"));
            QVERIFY(mkfifo(pipe.constData(), 0600) == 0);

            FileOps ops;
            ops.copy({oneFrom.filePath("huge")});
            ops.paste(oneTo.path());

            int writer = -1;
            const auto finish = qScopeGuard([&] {
                if (writer >= 0)
                    close(writer);
                QTRY_VERIFY(ops.busy().isEmpty());
            });
            QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));
            QCOMPARE(::write(writer, "1234", 4), 4);
            QTRY_VERIFY(ops.progress() > 0.0 && ops.progress() <= 1.0);
            QVERIFY2(ops.busy().startsWith(QStringLiteral("Copying huge:")), qPrintable(ops.busy()));
            QVERIFY2(ops.busy().contains(QStringLiteral(" of ")), qPrintable(ops.busy()));

            close(std::exchange(writer, -1));
            QTRY_VERIFY(ops.busy().isEmpty());
            QCOMPARE(ops.progress(), qreal(-1));
        }
    }

    void fileOpsDeleteRunsBesideAnActiveCopy()
    {
        QTemporaryDir data, from, to;
        QVERIFY(data.isValid() && from.isValid() && to.isValid());
        const auto restore = dataHomeAt(data.path());
        FileOps::forgetHistory();

        QVERIFY(QDir(from.path()).mkpath("huge"));
        QVERIFY(QDir(from.path()).mkpath("other"));
        QVERIFY(QDir(from.path()).mkpath("permanent"));
        write(from.filePath("huge/data.bin"), QByteArray(4000, 'a'));
        write(from.filePath("other/note.txt"), "trash me");
        write(from.filePath("permanent/old.txt"), "delete me");
        const QByteArray pipe = QFile::encodeName(from.filePath("huge/pipe"));
        QVERIFY(mkfifo(pipe.constData(), 0600) == 0);

        FileOps ops;
        QSignalSpy failed(&ops, &FileOps::failed);
        QSignalSpy finished(&ops, &FileOps::jobFinished);

        ops.copy({from.filePath("huge")});
        ops.paste(to.path());
        int writer = -1;
        const auto cleanup = qScopeGuard([&] {
            if (writer >= 0)
                close(writer);
            QTRY_VERIFY(ops.busy().isEmpty());
        });
        QVERIFY(QTest::qWaitFor([&] { return (writer = open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; }));

        // Trashing and permanently deleting other folders succeed while the copy runs.
        ops.trash({from.filePath("other")});
        ops.deleteForever({from.filePath("permanent")});
        QTRY_VERIFY(!QFileInfo::exists(from.filePath("other")));
        QTRY_VERIFY(!QFileInfo::exists(from.filePath("permanent")));
        QTRY_VERIFY(finished.count() >= 2);
        QCOMPARE(failed.count(), 0);
        QVERIFY(!ops.busy().isEmpty());

        // Deleting the folder currently being copied is refused.
        ops.trash({from.filePath("huge")});
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.last().first().toString(), QString("Try again once the work under way is done."));

        close(std::exchange(writer, -1));
        QTRY_VERIFY(ops.busy().isEmpty());
        QVERIFY(QFile::exists(to.filePath("huge/data.bin")));

        // Another pane cannot delete a source reserved by a pending clash dialog.
        QTemporaryDir clashFrom, clashTo;
        write(clashFrom.filePath("dup.txt"), "new");
        write(clashTo.filePath("dup.txt"), "old");
        FileOps otherPane;
        QSignalSpy otherFailed(&otherPane, &FileOps::failed);
        ops.copy({clashFrom.filePath("dup.txt")});
        ops.paste(clashTo.path());
        QVERIFY(!ops.clash().isEmpty());
        otherPane.trash({clashFrom.filePath("dup.txt")});
        QCOMPARE(otherFailed.count(), 1);
        QCOMPARE(otherFailed.last().first().toString(), QString("Try again once the work under way is done."));
        QVERIFY(QFile::exists(clashFrom.filePath("dup.txt")));
        ops.dropClash();
    }
};

QTEST_MAIN(FileOpsTests)
#include "test_fileops.moc"
