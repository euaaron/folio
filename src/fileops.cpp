#include "fileops.h"
#include "disks.h"
#include "foldermodel.h"
#include "mounter.h"
#include "notifications.h"
#include "previewer.h"

#include <QClipboard>
#include <QDir>
#include <QEventLoopLocker>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QLocale>
#include <QMimeData>
#include <QMimeDatabase>
#include <QProcess>
#include <QSet>
#include <QStorageInfo>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUrl>
#include <QTimer>
#include <QtConcurrent>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#define signals Q_SIGNALS

// What's been done and undone in this Folio, newest last, shared by every
// window's FileOps, each told when they change. Kept in memory only, and
// only the latest few.
static QList<FileOps::Change> s_undo, s_redo;
static QList<FileOps *> s_everyone;
static constexpr int historyLength = 50;
static constexpr int stopCheckMs = 100;

// Work under way in this Folio, whichever pane started it. Panes work side
// by side, but an undo or redo runs alone, so nothing changes the items it
// hasn't reached yet, nor the history it finds, and so does a drive's
// change, so nothing is on the drive.
static int s_working = 0;
static bool s_inHistory = false, s_onDrive = false;

static void tellEveryone() {
    for (FileOps *ops : s_everyone)
        emit ops->historyChanged();
}

FileOps::FileOps(QObject *parent) : QObject(parent) {
    if (auto *clipboard = QGuiApplication::clipboard()) {
        const auto readCut = [this, clipboard] {
            bool cut = false;
            const QMimeData *data = clipboard->mimeData();
            const QStringList paths = data && data->hasFormat("x-special/gnome-copied-files") ? pathsFrom(data, &cut) : QStringList();
            m_cut.clear();
            if (cut)
                for (const QString &path : paths)
                    m_cut.insert(QDir::cleanPath(path));
            emit clipboardChanged();
        };
        readCut();
        connect(clipboard, &QClipboard::dataChanged, this, readCut);
    }
    s_everyone << this;
    m_hoverKeys.setInterval(100);
    connect(&m_hoverKeys, &QTimer::timeout, this, &FileOps::refreshDropHint);
}

FileOps::~FileOps() {
    s_everyone.removeOne(this);
    s_working -= int(m_sideWork.size());
    release();
    wakeQueues();
}

void FileOps::deleteWhenDone() {
    // Checked once each piece of work has finished, and what it went on
    // to (an extraction placing what it unpacked) has started.
    connect(this, &FileOps::busyChanged, this, &FileOps::deleteIfDone, Qt::QueuedConnection);
    connect(this, &FileOps::jobFinished, this, &FileOps::deleteIfDone, Qt::QueuedConnection);
    connect(this, &FileOps::queuedChanged, this, &FileOps::deleteIfDone, Qt::QueuedConnection);
    deleteIfDone();
}

void FileOps::deleteIfDone() {
    if (!m_busy.isEmpty() || !m_sideWork.isEmpty())
        return;
    // There's no one left to answer a clash: what it asked about is let go
    // of, and what waits behind it goes ahead, to be looked at again here
    // as each begins and ends.
    dropClash();
    if (!m_queue.isEmpty())
        return;
    deleteLater();
}

bool FileOps::canStart(Lane lane) {
    if (s_onDrive)
        return false;
    return lane == Lane::Files ? !s_inHistory : s_working == 0;
}

void FileOps::claim(Lane lane) {
    ++s_working;
    s_inHistory |= lane == Lane::History;
    s_onDrive |= lane == Lane::Drive;
    m_lane = lane;
}

void FileOps::release() {
    if (!m_lane)
        return;
    --s_working;
    if (*m_lane == Lane::History)
        s_inHistory = false;
    if (*m_lane == Lane::Drive)
        s_onDrive = false;
    m_lane.reset();
}

QMimeData *FileOps::mimeDataFor(const QStringList &paths, bool cut) {
    auto *data = new QMimeData;
    QList<QUrl> urls;
    QByteArray gnome = cut ? "cut" : "copy";
    for (const QString &path : paths) {
        const QUrl url = QUrl::fromLocalFile(path);
        urls << url;
        gnome += '\n' + url.toEncoded();
    }
    data->setUrls(urls);
    data->setData("x-special/gnome-copied-files", gnome);
    data->setText(paths.join('\n'));
    return data;
}

QStringList FileOps::pathsFrom(const QMimeData *data, bool *cut) {
    if (cut)
        *cut = false;
    QStringList paths;
    if (!data)
        return paths;
    if (data->hasFormat("x-special/gnome-copied-files")) {
        const QList<QByteArray> lines = data->data("x-special/gnome-copied-files").split('\n');
        if (cut && !lines.isEmpty())
            *cut = lines.first().trimmed() == "cut";
        for (int i = 1; i < lines.size(); ++i) {
            const QUrl url = QUrl::fromEncoded(lines[i].trimmed());
            if (url.isLocalFile())
                paths << url.toLocalFile();
        }
        return paths;
    }
    for (const QUrl &url : data->urls())
        if (url.isLocalFile())
            paths << url.toLocalFile();
    return paths;
}

bool FileOps::canPaste() const {
    const auto *clipboard = QGuiApplication::clipboard();
    return clipboard && !pathsFrom(clipboard->mimeData(), nullptr).isEmpty();
}

bool FileOps::isCut(const QString &path) const {
    // The item itself or a folder above it, which takes it along.
    for (QString at = QDir::cleanPath(path); at.size() > 1; at = QFileInfo(at).path())
        if (m_cut.contains(at))
            return true;
    return false;
}

bool FileOps::shiftHeld() {
    return QGuiApplication::queryKeyboardModifiers() & Qt::ShiftModifier;
}

void FileOps::copy(const QStringList &paths) {
    if (!paths.isEmpty())
        QGuiApplication::clipboard()->setMimeData(mimeDataFor(paths, false));
}

void FileOps::cut(const QStringList &paths) {
    if (!paths.isEmpty())
        QGuiApplication::clipboard()->setMimeData(mimeDataFor(paths, true));
}

void FileOps::yank(const QStringList &paths) {
    if (!paths.isEmpty())
        QGuiApplication::clipboard()->setText(paths.join('\n'));
}

int FileOps::extensionStart(const QString &name, bool isDir) {
    int dot = isDir ? -1 : name.lastIndexOf('.');
    if (dot <= 0)
        return -1;
    if (dot > 4 && name.mid(dot - 4, 4).compare(".tar", Qt::CaseInsensitive) == 0)
        dot -= 4;
    return dot;
}

// Whether something is at `path`, a link that leads nowhere included.
static bool taken(const QString &path) {
    const QFileInfo info(path);
    return info.exists() || info.isSymLink();
}

QString FileOps::freeName(const QString &folder, const QString &name) {
    const QDir dir(folder);
    if (!taken(dir.filePath(name)))
        return name;
    const QFileInfo info(dir.filePath(name));
    const int dot = extensionStart(name, info.isDir());
    const QString base = dot > 0 ? name.left(dot) : name;
    const QString ext = dot > 0 ? name.mid(dot) : QString();
    for (int n = 1;; ++n) {
        // One arg() for all three: a name holding "%2" would otherwise be
        // filled in again.
        const QString candidate = n == 1 ? QObject::tr("%1 (copy)%2").arg(base, ext)
                                         : QObject::tr("%1 (copy %2)%3").arg(base, QString::number(n), ext);
        if (!taken(dir.filePath(candidate)))
            return candidate;
    }
}

static bool isFolder(const QString &path) {
    const QFileInfo info(path);
    return info.isDir() && !info.isSymLink();
}

static bool writeAll(int fd, const char *data, qint64 size) {
    while (size > 0) {
        const ssize_t n = ::write(fd, data, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        data += n;
        size -= n;
    }
    return true;
}

// Copies a file a piece at a time, so a big one can be stopped partway (and
// is then removed), counting what's copied. copy_file_range lets the kernel
// do the copying, which on btrfs shares the blocks rather than copying them;
// what it can't take (a pipe, some drives) is read and written instead. Like
// QFile::copy, it never overwrites, and the copy gets the file's permissions:
// it's made with them, so a private file is never open to others while it's
// copied.
static bool copyFile(const QString &from, const QString &to, FileOps::Job *job, const timespec *modified = nullptr) {
    QFile in, out(to);
    // An open that waits would hold a pipe nobody writes to, or a file another program holds a lease on, out of Stop's reach; the lease is asked for again until it's given up.
    int source;
    while ((source = ::open(QFile::encodeName(from).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0
           && errno == EWOULDBLOCK && !(job && job->cancelled))
        ::usleep(stopCheckMs * 1000);
    if (source < 0 || !in.open(source, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)
        || !out.open(QIODevice::WriteOnly | QIODevice::NewOnly, in.permissions()))
        return false;
    bool kernel = true, ok = true;
    QByteArray buffer;
    for (;;) {
        if (job && job->cancelled) {
            ok = false;
            break;
        }
        ssize_t n;
        if (kernel) {
            n = copy_file_range(in.handle(), nullptr, out.handle(), nullptr, 8 << 20, 0);
            // Some drives (FUSE ones, files that say they're empty) answer
            // 0 when they can't, which would end a copy early and, moving,
            // remove an original that was never copied: reading finds the
            // real end.
            if (n == 0 || (n < 0 && (errno == EXDEV || errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP))) {
                kernel = false;
                continue;
            }
        } else {
            // Read only what's there: a pipe with no writer yet reads as ended, and a silent one would hold the copy out of Stop's reach.
            pollfd waiting{in.handle(), POLLIN, 0};
            if (::poll(&waiting, 1, stopCheckMs) <= 0)
                continue;
            buffer.resize(1 << 20);
            n = ::read(in.handle(), buffer.data(), buffer.size());
            if (n > 0 && !writeAll(out.handle(), buffer.constData(), n))
                n = -1;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0) {
            ok = n == 0;
            break;
        }
        if (job)
            job->bytes += n;
    }
    // Some drives (FAT, FUSE/GVfs) keep no permissions or reject timestamp
    // updates; the copy is still kept.
    if (ok) {
        out.setPermissions(in.permissions());
        if (modified) {
            const timespec times[2] = {{0, UTIME_OMIT}, *modified};
            (void)::futimens(out.handle(), times);
        }
    }
    out.close();
    if (!ok)
        out.remove();
    return ok;
}

// Where a step's item is now, and where flipping it takes it (empty for
// into the trash, where it goes under a name found then).
static std::pair<QString, QString> ends(const FileOps::Step &step) {
    // A folder removed is nowhere, and comes back where it was.
    if (step.folder)
        return step.gone ? std::pair{QString(), step.path} : std::pair{step.path, QString()};
    if (!step.trash)
        return {step.path, step.other};
    if (step.other.isEmpty())
        return {step.path, {}};
    return {step.other, step.path};
}

// The step, knowing which item is where it leaves it, so undo can tell it
// from another put there since. Nothing's known when nothing's there.
static FileOps::Step identified(FileOps::Step step) {
    struct stat info;
    const bool there = ::lstat(QFile::encodeName(ends(step).first).constData(), &info) == 0;
    step.device = there ? info.st_dev : 0;
    step.inode = there ? info.st_ino : 0;
    step.type = there ? info.st_mode & S_IFMT : 0;
    return step;
}

// Restores an item's modified time without following links. Best-effort: some
// drives (FAT, FUSE/GVfs) reject timestamp updates, and a move should still
// succeed there.
static void setModifiedTime(const QString &path, timespec modified) {
    const timespec times[2] = {{0, UTIME_OMIT}, modified};
    (void)::utimensat(AT_FDCWD, QFile::encodeName(path).constData(), times, AT_SYMLINK_NOFOLLOW);
}

bool FileOps::copyRecursively(const QString &from, const QString &to, QString *error, bool move, Job *job,
                              bool *made, QList<Step> *moved) {
    const QFileInfo info(from);
    if (made)
        *made = false;
    // Moving, the original once it's gone is the item at `to`, made again
    // under another inode, which undo follows — and keeping its modified time.
    struct stat was;
    const bool known = move && ::lstat(QFile::encodeName(from).constData(), &was) == 0;
    const auto went = [&] {
        const Step step = identified({false, to, from});
        if (moved)
            *moved << step;
        if (job && known && step.inode != 0)
            job->renumbered << Job::Renumbered{was.st_dev, was.st_ino, step.device, step.inode};
    };
    // An original that couldn't go leaves its copy as a copy, which undo
    // sends to the trash, so the folder made for it can go too.
    const auto left = [&] {
        if (moved)
            *moved << identified({true, to, {}});
    };
    if (info.isSymLink()) {
        // Links are copied as links, not followed, and as written: one
        // relative to its folder points into the copy, not at the original.
        if (!QFile::link(info.readSymLink(), to)) {
            *error = QObject::tr("Couldn't copy the link %1.").arg(info.fileName());
            return false;
        }
        if (made)
            *made = true;
        if (move) {
            if (known)
                setModifiedTime(to, was.st_mtim);
            QFile::remove(from) ? went() : left();
        }
        return true;
    }
    if (!info.isDir()) {
        if (!copyFile(from, to, job, known && S_ISREG(was.st_mode) ? &was.st_mtim : nullptr)) {
            // Stopped when asked: that's not a problem to report.
            if (!job || !job->cancelled)
                *error = QObject::tr("Couldn't copy %1.").arg(info.fileName());
            return false;
        }
        if (made)
            *made = true;
        if (move)
            QFile::remove(from) ? went() : left();
        return true;
    }
    // A folder that can't be read would list as empty and be copied empty.
    if (!info.isReadable()) {
        *error = QObject::tr("Couldn't read %1.").arg(info.fileName());
        return false;
    }
    // A folder keeps its permissions, as QFile::copy keeps a file's. It's
    // made with them, plus its owner's, so a private one is never open to
    // others even when the copy stops partway, and a read-only one can be
    // filled before it gets them exactly.
    if (!QDir().mkdir(to, info.permissions() | QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) {
        *error = QObject::tr("Couldn't create %1.").arg(QFileInfo(to).fileName());
        return false;
    }
    if (made)
        *made = true;
    // Moving, what's moved in it is undone item by item when it doesn't all
    // move, and the folder made for them goes once they're back.
    QList<Step> inside;
    const auto partly = [&] {
        if (!moved)
            return;
        Step folder{false, to, {}};
        folder.folder = true;
        struct stat now;
        if (::lstat(QFile::encodeName(to).constData(), &now) == 0) {
            folder.mode = now.st_mode;
            folder.modified = now.st_mtim;
        }
        *moved << identified(folder) << inside;
    };
    const QDir source(from);
    const auto entries = source.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    // The job that counts this folder's items, if this is the folder it
    // counts in.
    Job *counter = job && !job->countIn.isEmpty() && job->countIn == QDir::cleanPath(from) ? job : nullptr;
    if (counter)
        counter->total = entries.size();
    for (const QFileInfo &entry : entries) {
        if ((job && job->cancelled)
            || !copyRecursively(entry.filePath(), QDir(to).filePath(entry.fileName()), error, move, job, nullptr,
                                moved ? &inside : nullptr)) {
            partly();
            return false;
        }
        if (counter)
            counter->done.fetch_add(1);
    }
    if (move && known)
        setModifiedTime(to, was.st_mtim);
    QFile::setPermissions(to, info.permissions());
    // Only once it's empty: what turned up in it while the rest moved was
    // never copied, so it stays where it is, and the folder with it.
    if (move) {
        if (QDir().rmdir(from))
            went();
        else
            partly();
    }
    return true;
}

// The paths that aren't inside another of them. A folder takes what's in it
// along, so anything also chosen inside it (search results list both) would
// be copied or archived twice, be gone by its turn once the folder moved, or
// be deleted twice. Each path looks for the folders above it among the
// chosen, rather than at every other path, which for a Select All of
// thousands took minutes. A link on the way up is copied as a link, not
// gone into, so what was chosen beyond it stays chosen, and goes first:
// once the link had moved or gone to the trash, it would be out of reach.
static QStringList outermost(const QStringList &paths) {
    QSet<QString> chosen;
    for (const QString &path : paths)
        chosen.insert(QDir::cleanPath(path));
    QStringList beyondLinks, outer;
    // Each once, however often it was chosen (another app's clipboard can
    // name one twice).
    QSet<QString> seen;
    for (const QString &path : paths) {
        const QString clean = QDir::cleanPath(path);
        if (seen.contains(clean))
            continue;
        seen.insert(clean);
        bool inside = false, beyondLink = false;
        for (qsizetype slash = clean.lastIndexOf('/'); slash > 0 && !inside && !beyondLink;
             slash = clean.lastIndexOf('/', slash - 1)) {
            if (!chosen.contains(clean.left(slash)))
                continue;
            // Only now, for the few that have a chosen folder above them,
            // is each step between looked at on disk.
            for (qsizetype step = clean.lastIndexOf('/'); step >= slash && !beyondLink; step = clean.lastIndexOf('/', step - 1))
                beyondLink = QFileInfo(clean.left(step)).isSymLink();
            inside = !beyondLink;
        }
        if (beyondLink)
            beyondLinks << path;
        else if (!inside)
            outer << path;
    }
    return beyondLinks + outer;
}

// Does `each` to the outermost of `paths`, counting them in `job`, until
// it's cancelled.
template <typename Each>
static void eachOutermost(const QStringList &paths, FileOps::Job &job, Each each) {
    const QStringList outer = outermost(paths);
    job.total = outer.size();
    for (const QString &path : outer) {
        if (job.cancelled)
            break;
        each(path);
        ++job.done;
    }
}

// Whether `folder` is the folder at `path` or inside it, wherever links lead,
// so a link to a folder inside it counts. A link at `path` itself isn't a
// folder here, since it's copied as a link.
static bool inside(const QString &folder, const QString &path) {
    const QFileInfo item(path);
    const QString self = item.canonicalFilePath(), target = QFileInfo(folder).canonicalFilePath();
    return item.isDir() && !item.isSymLink() && (target == self || target.startsWith(self + '/'));
}

// A rename that never replaces what's there, failing with EEXIST when the
// name is taken. On a drive that can't promise that (some network ones), a
// file or link is linked under the new name, which can't replace either,
// then let go of under the old. A folder can't be, nor anything where links
// can't be made: that fails with EXDEV, to be copied as if across drives.
static bool renameNoReplace(const QString &from, const QString &to) {
    const QByteArray source = QFile::encodeName(from), target = QFile::encodeName(to);
    if (!FileOps::drivesRefuseNoReplace
        && renameat2(AT_FDCWD, source.constData(), AT_FDCWD, target.constData(), RENAME_NOREPLACE) == 0)
        return true;
    if (!FileOps::drivesRefuseNoReplace && errno != EINVAL)
        return false;
    struct stat item;
    if (::lstat(source.constData(), &item) != 0)
        return false;
    if (S_ISDIR(item.st_mode) || ::linkat(AT_FDCWD, source.constData(), AT_FDCWD, target.constData(), 0) != 0) {
        if (S_ISDIR(item.st_mode) || errno != EEXIST)
            errno = EXDEV;
        return false;
    }
    if (::unlink(source.constData()) == 0)
        return true;
    const int why = errno;
    ::unlink(target.constData());
    errno = why;
    return false;
}

// Total bytes of regular files in `path` (or `path` itself), walking folders
// without following symlinks and stopping early if `job` is cancelled.
static qint64 measureBytes(const QString &path, const FileOps::Job *job) {
    const QByteArray root = QFile::encodeName(path);
    struct stat st;
    if (::lstat(root.constData(), &st) != 0)
        return 0;
    if (S_ISREG(st.st_mode))
        return qMax<qint64>(0, st.st_size);
    if (!S_ISDIR(st.st_mode))
        return 0;
    qint64 total = 0;
    QList<QByteArray> stack{root};
    while (!stack.isEmpty()) {
        if (job && job->cancelled)
            return 0;
        const QByteArray dirPath = stack.takeLast();
        DIR *dir = ::opendir(dirPath.constData());
        if (!dir)
            continue;
        const int fd = ::dirfd(dir);
        while (dirent *entry = ::readdir(dir)) {
            if (job && job->cancelled)
                break;
            const char *name = entry->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
                continue;
            if (entry->d_type == DT_LNK)
                continue;
            if (entry->d_type == DT_DIR) {
                stack << (dirPath.endsWith('/') ? dirPath + name : dirPath + '/' + name);
                continue;
            }
            if (entry->d_type != DT_REG && entry->d_type != DT_UNKNOWN)
                continue;
            if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
                continue;
            if (S_ISREG(st.st_mode))
                total += qMax<qint64>(0, st.st_size);
            else if (S_ISDIR(st.st_mode))
                stack << (dirPath.endsWith('/') ? dirPath + name : dirPath + '/' + name);
        }
        ::closedir(dir);
    }
    return total;
}

// Puts one item at `to`. A rename is instant on the same drive; across
// drives a move is a copy that removes each original once it's copied. A
// link is made again rather than renamed, which across drives would copy
// what it leads to. `made` says whether anything arrived at `to`, even when
// it didn't all, and `moved` the steps that undo what did.
static bool put(const QString &from, const QString &to, bool move, QString *error, FileOps::Job *job,
                bool *made = nullptr, QList<FileOps::Step> *moved = nullptr, bool measured = true) {
    const QFileInfo info(from);
    if (move && !info.isSymLink() && renameNoReplace(from, to)) {
        if (made)
            *made = true;
        return true;
    }
    // A same-drive move that fell back to copying (e.g. a network drive that
    // rejects RENAME_NOREPLACE for folders) wasn't pre-sized to keep instant
    // renames fast: measure it now so byte progress still works.
    if (job && !measured) {
        const qint64 prev = job->totalBytes.load();
        if (prev == 0 && job->bytes.load() == 0 && isFolder(from))
            job->totalBytes = -1;
        const qint64 bytes = measureBytes(from, job);
        if (job->cancelled)
            return false;
        job->totalBytes = (prev > 0 ? prev : 0) + bytes;
    }
    if (!FileOps::copyRecursively(from, to, error, move, job, made, moved)) {
        // Each original went as it was copied, so what arrived is now the
        // only copy of it: it's said to be only part.
        if (move && taken(to) && !error->isEmpty())
            *error = QObject::tr("Moved only part of %1: %2").arg(info.fileName(), *error);
        return false;
    }
    if (move && taken(from)) {
        *error = QObject::tr("Copied %1, but couldn't remove the original.").arg(info.fileName());
        return false;
    }
    return true;
}

// Whether the item at `path` is the one `step` left there, as far as it's
// known.
static bool sameAsLeft(const FileOps::Step &step, const QString &path) {
    struct stat info;
    return step.inode == 0
           || (::lstat(QFile::encodeName(path).constData(), &info) == 0 && info.st_dev == step.device
               && info.st_ino == step.inode && (info.st_mode & S_IFMT) == step.type);
}

// Puts `from` at `to`, first sending what's there to the trash when
// replacing it. When nothing arrives in its place (a file that can't be
// read, a full drive, a cancel), what was there is put back, so a replace
// that fails never leaves the place empty.
static bool putReplacing(const QString &from, const QString &to, bool move, bool replacing, QString *error,
                         FileOps::Job *job, QList<FileOps::Step> *steps, bool *made = nullptr, bool measured = true) {
    QString trashed;
    if (replacing) {
        QString why;
        trashed = FileOps::trashOne(to, &why);
        if (trashed.isEmpty() && !why.isEmpty()) {
            *error = QObject::tr("Couldn't move %1 to the trash to replace it: %2").arg(QFileInfo(to).fileName(), why);
            return false;
        }
        // In the trash, but not found there, it can't be brought back by undo.
        if (!trashed.isEmpty() && steps)
            *steps << identified({true, to, trashed});
    }
    bool arrived = false;
    QList<FileOps::Step> moved;
    const bool finished = put(from, to, move, error, job, &arrived, &moved, measured);
    // Noted for undo: a move that finished can be moved back, as can what
    // moved of one that didn't, and a copy that made something (even one
    // that stopped partway, or a move whose original couldn't go) can go to
    // the trash. What was at `to` already, and stayed when the copy failed,
    // was never the copy's.
    if (steps && move && finished)
        *steps << identified({false, to, from});
    else if (steps && move && !moved.isEmpty())
        *steps << moved;
    else if (steps && arrived)
        *steps << identified({true, to, {}});
    if (made)
        *made = arrived;
    if (!finished && !trashed.isEmpty() && !taken(to)) {
        QString why;
        if (!FileOps::restoreOne(trashed, &why).isEmpty() && steps)
            steps->removeLast();
    }
    return finished;
}

// Puts what's in the folder `from` into the folder `to`, which is already
// there: what isn't there yet goes in, a folder onto a folder merges in
// turn, and anything else in the way goes to the trash first. Moving, the
// folder goes once it's empty, noted with its permissions and modified time
// from before anything left it, for undo to make it again as it was.
static bool merge(const QString &from, const QString &to, bool move, QString *error, FileOps::Job *job,
                  QList<FileOps::Step> *steps, bool measured = true) {
    if (!QFileInfo(from).isReadable()) {
        *error = QObject::tr("Couldn't read %1.").arg(QFileInfo(from).fileName());
        return false;
    }
    struct stat before;
    const bool known = ::lstat(QFile::encodeName(from).constData(), &before) == 0;
    const auto entries = QDir(from).entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    for (const QFileInfo &entry : entries) {
        if (job && job->cancelled)
            return false;
        const QString there = QDir(to).filePath(entry.fileName());
        const bool occupied = taken(there);
        if (occupied && isFolder(entry.filePath()) && isFolder(there)) {
            if (!merge(entry.filePath(), there, move, error, job, steps, measured))
                return false;
            continue;
        }
        if (!putReplacing(entry.filePath(), there, move, occupied, error, job, steps, nullptr, measured))
            return false;
    }
    if (move && QDir().rmdir(from) && steps && known) {
        FileOps::Step removed{false, from, {}};
        removed.folder = removed.gone = true;
        removed.mode = before.st_mode;
        removed.modified = before.st_mtim;
        removed.device = before.st_dev;
        removed.inode = before.st_ino;
        removed.type = before.st_mode & S_IFMT;
        *steps << removed;
    }
    return true;
}

// Whether two paths are one item on disk, however each is reached: a file
// in a folder reached through a link to that folder is the file itself.
static bool sameItem(const QString &a, const QString &b) {
    if (QDir::cleanPath(a) == QDir::cleanPath(b))
        return true;
    struct stat one, other;
    return ::lstat(QFile::encodeName(a).constData(), &one) == 0 && ::lstat(QFile::encodeName(b).constData(), &other) == 0
           && one.st_ino != 0 && one.st_dev == other.st_dev && one.st_ino == other.st_ino;
}

// Whether putting `path` at `there` clashes with something else: not when
// it's the item itself (copied onto itself, it's kept beside), nor what
// holds it, which replacing would take along. Either may be reached through
// a link, and replacing it would then send the very item being put to the
// trash.
static bool clashing(const QString &path, const QString &there) {
    return taken(there) && !sameItem(path, there) && !inside(path, there);
}

// Whether `path` is already in `folder`, wherever links lead, so a drop
// into a link to the folder it's in is no move either.
static bool alreadyIn(const QString &path, const QString &folder) {
    return QFileInfo(QFileInfo(path).absolutePath()).canonicalFilePath() == QFileInfo(folder).canonicalFilePath();
}

QStringList FileOps::clashes(const QStringList &paths, const QString &folder) {
    QStringList clash;
    const QString target = QDir::cleanPath(folder);
    for (const QString &path : outermost(paths)) {
        const QFileInfo info(path);
        if (clashing(path, QDir(target).filePath(info.fileName())))
            clash << path;
    }
    return clash;
}

QStringList FileOps::transfer(const QStringList &paths, const QString &folder, Mode mode, QString *error,
                              const QHash<QString, Choice> &choices, Job *job, QList<Step> *steps) {
    QStringList made;
    const QString target = QDir::cleanPath(folder);
    const QStringList outer = outermost(paths);
    QSet<QString> measuredPaths;
    if (job) {
        job->total = outer.size();
        // Measure total bytes for items that will be copied (never same-drive
        // renames or skipped clashes), so folders and multi-item copies report
        // real byte progress instead of sticking on item counts.
        QStringList toMeasure;
        bool hasDir = false;
        for (const QString &path : outer) {
            const QFileInfo info(path);
            if (!info.exists() && !info.isSymLink())
                continue;
            const bool move = mode == Move || (mode == Drop && sameDrive(path, target));
            const QString there = QDir(target).filePath(info.fileName());
            if (move && sameItem(path, there))
                continue;
            if (inside(target, path))
                continue;
            if (taken(there) && clashing(path, there) && choices.value(path, KeepBoth) == Skip)
                continue;
            if (move && sameDrive(path, target))
                continue;
            toMeasure << path;
            measuredPaths.insert(path);
            if (info.isDir() && !info.isSymLink())
                hasDir = true;
        }
        if (!toMeasure.isEmpty()) {
            if (hasDir)
                job->totalBytes = -1;
            qint64 bytes = 0;
            for (const QString &path : toMeasure) {
                if (job->cancelled)
                    break;
                bytes += measureBytes(path, job);
            }
            if (!job->cancelled)
                job->totalBytes = bytes;
        }
    }
    for (const QString &path : outer) {
        if (job && job->cancelled)
            break;
        const QFileInfo info(path);
        if (!info.exists() && !info.isSymLink()) {
            *error = QObject::tr("%1 is no longer there.").arg(info.fileName());
            break;
        }
        const bool move = mode == Move || (mode == Drop && sameDrive(path, target));
        const bool measured = !job || measuredPaths.contains(path);
        QString name = info.fileName();
        const QString there = QDir(target).filePath(name);
        // Moving something into the folder it's already in does nothing.
        if (move && sameItem(path, there)) {
            if (job)
                ++job->done;
            continue;
        }
        if (inside(target, path)) {
            *error = QObject::tr("Can't put %1 inside itself.").arg(info.fileName());
            break;
        }
        // A name taken by the item itself, or by what holds it, is kept
        // beside without asking.
        bool replacing = false;
        if (taken(there)) {
            const Choice choice = clashing(path, there) ? choices.value(path, KeepBoth) : KeepBoth;
            if (choice == Skip) {
                if (job)
                    ++job->done;
                continue;
            }
            if (choice == Replace && isFolder(path) && isFolder(there)) {
                const bool merged = merge(path, there, move, error, job, steps, measured);
                made << name;
                if (!merged)
                    break;
                if (job)
                    ++job->done;
                continue;
            }
            if (choice == KeepBoth)
                name = freeName(target, name);
            else
                replacing = true;
        }
        const QString destination = QDir(target).filePath(name);
        // A single folder counts what's in it, so there's more to count.
        if (job && outer.size() == 1 && isFolder(path))
            job->countIn = QDir::cleanPath(path);
        bool arrived = false;
        const bool finished = putReplacing(path, destination, move, replacing, error, job, steps, &arrived, measured);
        if (!finished) {
            // What arrived of a move is now the only copy of it, and what was
            // copied before a cancel stays: either is shown.
            if (arrived && (move || error->isEmpty()))
                made << name;
            break;
        }
        made << name;
        if (job && job->countIn.isEmpty())
            ++job->done;
    }
    return made;
}

void FileOps::paste(const QString &folder) {
    bool cut = false;
    const QStringList paths = pathsFrom(QGuiApplication::clipboard()->mimeData(), &cut);
    if (paths.isEmpty())
        return;
    // Only Delete puts things in the trash, with the note Restore needs.
    if (!QFileInfo(folder).isDir() || inTrash(folder)) {
        emit failed(tr("Files can't be pasted here."));
        return;
    }
    // Cut files are gone from where they were once moved; pasting them
    // again would find nothing, so the clipboard lets go of them.
    transferOrQueue(paths, folder, cut ? Move : Copy, cut);
}

bool FileOps::sameDrive(const QString &path, const QString &folder) {
    // QStorageInfo follows a link, but a link is on the drive of the folder
    // it's in, wherever it leads.
    const QFileInfo item(path);
    return QStorageInfo(item.isSymLink() ? item.absolutePath() : path).device() == QStorageInfo(folder).device();
}

bool FileOps::canDrop(const QList<QUrl> &urls, const QString &folder) const {
    if (!QFileInfo(folder).isDir() || inTrash(folder))
        return false;
    const QString target = QDir::cleanPath(folder);
    bool any = false;
    for (const QUrl &url : urls) {
        if (!url.isLocalFile())
            continue;
        const QString path = QDir::cleanPath(url.toLocalFile());
        // Not onto itself or inside itself.
        if (path == target || inside(target, path))
            return false;
        // Already there: nothing would happen.
        if (!alreadyIn(path, target))
            any = true;
    }
    return any;
}

FileOps::Mode FileOps::dropMode(Qt::KeyboardModifiers modifiers) {
    return modifiers & Qt::ControlModifier ? Copy : modifiers & Qt::ShiftModifier ? Move : Drop;
}

// Dropped, files move within a drive and are copied to another, as in
// other file managers; Ctrl held copies either way, and Shift moves.
int FileOps::dropInto(const QList<QUrl> &urls, const QString &folder) {
    if (!canDrop(urls, folder))
        return Qt::IgnoreAction;
    const QStringList paths = localPaths(urls);
    const Mode mode = dropMode(QGuiApplication::queryKeyboardModifiers());
    const DropAction action = dropAction(paths, folder, mode);
    const bool started = transferOrQueue(paths, folder, mode, false);
    // Only tell a drag source its files moved when the move starts right
    // away: a queued drop may wait or be taken out of the queue, so an
    // external source must not remove originals on acknowledgement.
    return started && action == Moves ? Qt::MoveAction : Qt::CopyAction;
}

FileOps::DropAction FileOps::dropAction(const QStringList &paths, const QString &folder, Mode mode) {
    if (mode != Drop)
        return mode == Move ? Moves : Copies;
    bool moves = false, copies = false;
    for (const QString &path : paths)
        (sameDrive(path, folder) ? moves : copies) = true;
    return moves && copies ? MovesSomeCopiesOthers : moves ? Moves : Copies;
}

QString FileOps::dropHintFor(DropAction action, const QString &folder) {
    const QString clean = QDir::cleanPath(folder);
    const QString name = QFileInfo(clean).fileName();
    const QString into = name.isEmpty() ? clean : name;
    return action == Moves ? tr("Move to %1").arg(into)
           : action == Copies ? tr("Copy to %1").arg(into)
                              : tr("Move some and copy others to %1").arg(into);
}

void FileOps::hoverDrop(const QList<QUrl> &urls, const QString &folder) {
    if (folder.isEmpty()) {
        endHover();
        return;
    }
    if (folder != m_hoverFolder || urls != m_hoverUrls) {
        m_hoverUrls = urls;
        m_hoverFolder = folder;
        m_hoverUnkeyed = dropAction(localPaths(urls), folder, Drop);
    }
    // The keys are asked about while the drag is held here: nothing says
    // when one goes down mid-drag.
    if (!m_hoverKeys.isActive()) {
        m_hoverKeys.start();
        qApp->installEventFilter(this);
    }
    refreshDropHint();
}

void FileOps::leaveDrop(const QString &folder) {
    if (folder == m_hoverFolder)
        endHover();
}

void FileOps::endHover() {
    if (m_hoverFolder.isEmpty())
        return;
    m_hoverKeys.stop();
    qApp->removeEventFilter(this);
    m_hoverUrls.clear();
    m_hoverFolder.clear();
    refreshDropHint();
}

bool FileOps::eventFilter(QObject *watched, QEvent *event) {
    if (watched && watched->isWindowType()
        && (event->type() == QEvent::DragLeave || event->type() == QEvent::Drop))
        endHover();
    return false;
}

void FileOps::refreshDropHint() {
    QString hint;
    if (!m_hoverFolder.isEmpty()) {
        const Mode mode = dropMode(QGuiApplication::queryKeyboardModifiers());
        hint = dropHintFor(mode == Drop ? m_hoverUnkeyed : mode == Move ? Moves : Copies, m_hoverFolder);
    }
    if (hint == m_dropHint)
        return;
    m_dropHint = hint;
    emit dropHintChanged();
}

QString FileOps::uriList(const QStringList &paths) const {
    QStringList uris;
    for (const QString &path : paths)
        uris << QString::fromLatin1(QUrl::fromLocalFile(path).toEncoded());
    return uris.join("\r\n");
}

QStringList FileOps::localPaths(const QList<QUrl> &urls) const {
    QStringList paths;
    for (const QUrl &url : urls)
        if (url.isLocalFile())
            paths << url.toLocalFile();
    return paths;
}

static QStringList cleanPaths(const QStringList &paths) {
    QStringList out;
    out.reserve(paths.size());
    for (const QString &path : paths)
        if (!path.isEmpty())
            out << QDir::cleanPath(path);
    return out;
}

static bool pathsOverlap(const QString &a, const QString &b) {
    return a == b || a.startsWith(b + '/') || b.startsWith(a + '/');
}

static bool anyOverlap(const QStringList &a, const QStringList &b) {
    for (const QString &one : a)
        for (const QString &other : b)
            if (pathsOverlap(one, other))
                return true;
    return false;
}

bool FileOps::overlapsActiveWork(const QStringList &paths) {
    const QStringList clean = cleanPaths(paths);
    if (clean.isEmpty())
        return false;
    for (const FileOps *ops : s_everyone) {
        if (anyOverlap(clean, ops->m_activePaths))
            return true;
        if (ops->m_pending && anyOverlap(clean, ops->m_pending->activePaths))
            return true;
        for (const auto &[id, sidePaths] : ops->m_sideWork)
            if (anyOverlap(clean, sidePaths))
                return true;
    }
    return false;
}

// How far a job has got as a fraction (0..1), or -1 when indeterminate.
static qreal jobProgress(const FileOps::Job &job) {
    const qint64 totalBytes = job.totalBytes.load();
    if (totalBytes < 0)
        return -1;
    if (totalBytes > 0)
        return std::clamp(qreal(job.bytes.load()) / qreal(totalBytes), qreal(0), qreal(1));
    const int total = job.total.load();
    if (total > 1)
        return std::clamp(qreal(job.done.load()) / qreal(total), qreal(0), qreal(1));
    return -1;
}

template <typename Work, typename Done>
bool FileOps::inBackground(const std::function<QString(const Job &)> &label, Work work, Done done, Lane lane,
                           QStringList activePaths) {
    // Asked about first, work can find another pane's under way by now.
    if (!canStart(lane)) {
        emit failed(tr("Try again once the work under way is done."));
        return false;
    }
    claim(lane);
    m_activePaths = cleanPaths(activePaths);
    auto job = std::make_shared<Job>();
    m_job = job;
    setBusy(label(*job));
    setProgress(jobProgress(*job));
    auto *watcher = new QFutureWatcher<std::invoke_result_t<Work, Job &>>(this);
    // How far it's got, a few times a second.
    auto *timer = new QTimer(watcher);
    connect(timer, &QTimer::timeout, this, [this, job, label] {
        setBusy(label(*job));
        setProgress(jobProgress(*job));
    });
    timer->start(200);
    // Closing the last window doesn't quit Folio under the work: it runs on
    // until `done` has finished it, and whatever `done` starts holds on too.
    auto running = std::make_shared<QEventLoopLocker>();
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, timer, job, running, done = std::move(done)] {
        timer->stop();
        watcher->deleteLater();
        m_job.reset();
        m_activePaths.clear();
        release();
        setProgress(-1);
        setBusy({});
        emit jobFinished();
        renumber(*job);
        done(watcher->result(), *job);
        wakeQueues();
    });
    watcher->setFuture(QtConcurrent::run([job, work = std::move(work)]() mutable { return work(*job); }));
    return true;
}

template <typename Work, typename Done>
bool FileOps::runBeside(const QStringList &paths, Work work, Done done) {
    if (!canStart(Lane::Files) || m_pending || overlapsActiveWork(paths)) {
        emit failed(tr("Try again once the work under way is done."));
        return false;
    }
    ++s_working;
    const int id = ++m_nextSideId;
    m_sideWork << std::pair{id, cleanPaths(paths)};
    auto job = std::make_shared<Job>();
    auto *watcher = new QFutureWatcher<std::invoke_result_t<Work, Job &>>(this);
    auto running = std::make_shared<QEventLoopLocker>();
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, id, job, running, done = std::move(done)] {
        watcher->deleteLater();
        m_sideWork.removeIf([id](const auto &entry) { return entry.first == id; });
        --s_working;
        emit jobFinished();
        done(watcher->result(), *job);
        wakeQueues();
    });
    watcher->setFuture(QtConcurrent::run([job, work = std::move(work)]() mutable { return work(*job); }));
    return true;
}

void FileOps::cancel() {
    if (m_job)
        m_job->cancelled = true;
}

// "Restoring 3 of 120 items…" once there are several, `one` before that.
static QString counting(const FileOps::Job &job, const QString &several, const QString &one) {
    return job.total > 1 ? several.arg(qMin(job.done + 1, int(job.total))) : one;
}

void FileOps::sayStopped(const Job &job) {
    emit notice(tr("Stopped after %L1 of %Ln items.", "", job.total).arg(job.done.load()));
}

static QStringList transferPaths(const QStringList &paths, const QString &folder) {
    QStringList active = cleanPaths(paths);
    const QDir target(QDir::cleanPath(folder));
    for (const QString &path : paths)
        active << QDir::cleanPath(target.filePath(QFileInfo(path).fileName()));
    return active;
}

void FileOps::transferInBackground(const QStringList &paths, const QString &folder, Mode mode, bool releaseClipboard) {
    // Each name that's taken is asked about before anything moves; the
    // last answer starts it.
    const QStringList clashing = clashes(paths, folder);
    if (!clashing.isEmpty()) {
        Pending pending{{}, {}, [=, this](const QHash<QString, Choice> &choices) {
                            startTransfer(paths, folder, mode, releaseClipboard, choices);
                        }, transferPaths(paths, folder)};
        for (const QString &path : clashing)
            pending.clashing << std::pair{path, folder};
        m_pending = std::move(pending);
        emit clashChanged();
        return;
    }
    startTransfer(paths, folder, mode, releaseClipboard);
}

bool FileOps::canStartTransfer(const QStringList &paths, const QString &folder) const {
    return m_busy.isEmpty() && !m_pending && canStart(Lane::Files)
           && !overlapsActiveWork(transferPaths(paths, folder));
}

void FileOps::syncQueueLock() {
    if (m_queue.isEmpty())
        m_queueLock.reset();
    else if (!m_queueLock)
        m_queueLock.emplace();
}

void FileOps::wakeQueues() {
    for (FileOps *ops : s_everyone)
        if (!ops->m_queue.isEmpty())
            QMetaObject::invokeMethod(ops, &FileOps::startQueued, Qt::QueuedConnection);
}

// A copy or a move asked for while another is under way waits its turn,
// as in other file managers, rather than being refused: four files for
// four folders are dropped one after the other, not one each time the
// last has finished.
bool FileOps::transferOrQueue(const QStringList &paths, const QString &folder, Mode mode, bool releaseClipboard) {
    if (paths.isEmpty())
        return false;
    emit asked();
    if (m_queue.isEmpty() && canStartTransfer(paths, folder)) {
        transferInBackground(paths, folder, mode, releaseClipboard);
        return true;
    }
    const bool moving = mode == Move || (mode == Drop && sameDrive(paths.first(), folder));
    const QString into = QFileInfo(folder).fileName().isEmpty() ? folder : QFileInfo(folder).fileName();
    const QString name = QFileInfo(paths.first()).fileName();
    const int count = int(paths.size());
    const QString label = count == 1 ? (moving ? tr("Move %1 to %2") : tr("Copy %1 to %2")).arg(name, into)
                          : moving   ? tr("Move %Ln items to %1", "", count).arg(into)
                                     : tr("Copy %Ln items to %1", "", count).arg(into);
    m_queue << Queued{paths, folder, mode, releaseClipboard, label};
    syncQueueLock();
    emit queuedChanged();
    return false;
}

void FileOps::startQueued() {
    while (!m_queue.isEmpty() && canStartTransfer(m_queue.first().paths, m_queue.first().folder)) {
        // Begun before it's said to have left the queue, so the banner
        // has the work to show by the time nothing waits, and the new job's
        // event-loop locker is held before the queue's is released.
        const Queued next = m_queue.takeFirst();
        transferInBackground(next.paths, next.folder, next.mode, next.releaseClipboard);
        syncQueueLock();
        emit queuedChanged();
    }
}

QStringList FileOps::queue() const {
    QStringList labels;
    for (const Queued &queued : m_queue)
        labels << queued.label;
    return labels;
}

void FileOps::dequeue(int index) {
    if (index < 0 || index >= m_queue.size())
        return;
    m_queue.removeAt(index);
    syncQueueLock();
    emit queuedChanged();
    startQueued();
}

void FileOps::clearQueue() {
    if (m_queue.isEmpty())
        return;
    m_queue.clear();
    syncQueueLock();
    emit queuedChanged();
}

QVariantMap FileOps::clash() const {
    if (!m_pending)
        return {};
    const auto &[path, into] = m_pending->clashing.at(m_pending->choices.size());
    const QString there = QDir(into).filePath(QFileInfo(path).fileName());
    const QString folder = QFileInfo(into).fileName();
    return {{"name", QFileInfo(path).fileName()},
            {"folder", folder.isEmpty() ? into : folder},
            {"merge", isFolder(path) && isFolder(there)},
            {"others", m_pending->clashing.size() - m_pending->choices.size() - 1}};
}

void FileOps::answerClash(const QString &choice, bool forAll) {
    if (!m_pending)
        return;
    Pending &pending = *m_pending;
    const Choice answer = choice == "replace" ? Replace : choice == "skip" ? Skip : KeepBoth;
    do
        pending.choices.insert(pending.clashing.at(pending.choices.size()).first, answer);
    while (forAll && pending.choices.size() < pending.clashing.size());
    if (pending.choices.size() < pending.clashing.size()) {
        emit clashChanged();
        return;
    }
    const Pending ready = std::move(pending);
    m_pending.reset();
    emit clashChanged();
    ready.then(ready.choices);
    wakeQueues();
}

void FileOps::dropClash() {
    if (!m_pending)
        return;
    m_pending.reset();
    emit clashChanged();
    wakeQueues();
}

namespace {
// What work hands back from the worker: what it made, what went wrong, and
// the changes it made, for undo.
struct Outcome {
    QStringList made;
    QString error;
    QStringList failures;
    QList<FileOps::Step> steps;
    // Undoing, how many changes are left that weren't undone.
    qsizetype left = 0;
};
}

void FileOps::startTransfer(const QStringList &paths, const QString &folder, Mode mode, bool releaseClipboard,
                            const QHash<QString, Choice> &choices, bool duplicating) {
    // A drop says what its first item does; each is moved or copied by its
    // own drive.
    const bool moving = mode == Move || (mode == Drop && sameDrive(paths.first(), folder));
    const QString name = QFileInfo(paths.first()).fileName();
    const int count = paths.size();
    inBackground(
        [=](const Job &job) {
            const auto bytes = [](qint64 n) { return QLocale().formattedDataSize(n, 1, QLocale::DataSizeSIFormat); };
            const qint64 totalBytes = job.totalBytes.load();
            const qint64 doneBytes = job.bytes.load();
            if (totalBytes > 0 && doneBytes > 0) {
                const qint64 shown = qMin(doneBytes, totalBytes);
                if (count == 1)
                    return duplicating ? tr("Duplicating %1: %2 of %3…").arg(name, bytes(shown), bytes(totalBytes))
                           : moving    ? tr("Moving %1: %2 of %3…").arg(name, bytes(shown), bytes(totalBytes))
                                       : tr("Copying %1: %2 of %3…").arg(name, bytes(shown), bytes(totalBytes));
                return moving ? tr("Moving %Ln items: %1 of %2…", "", count).arg(bytes(shown), bytes(totalBytes))
                              : tr("Copying %Ln items: %1 of %2…", "", count).arg(bytes(shown), bytes(totalBytes));
            }
            const QString one = duplicating  ? tr("Duplicating %1…").arg(name)
                                : count == 1 ? (moving ? tr("Moving %1…").arg(name) : tr("Copying %1…").arg(name))
                                : moving     ? tr("Moving %Ln items…", "", count)
                                             : tr("Copying %Ln items…", "", count);
            if (totalBytes != 0)
                return one;
            return moving ? counting(job, tr("Moving %L1 of %Ln items…", "", job.total), one)
                          : counting(job, tr("Copying %L1 of %Ln items…", "", job.total), one);
        },
        [paths, folder, mode, choices](Job &job) {
            Outcome result;
            result.made = transfer(paths, folder, mode, &result.error, choices, &job, &result.steps);
            return result;
        },
        [this, paths, folder, releaseClipboard, duplicating, moving, name](const Outcome &result, const Job &job) {
            // Only the cut that was pasted is let go of; something copied
            // while it moved stays on the clipboard.
            bool cut = false;
            if (releaseClipboard && result.error.isEmpty() && !job.cancelled
                && pathsFrom(QGuiApplication::clipboard()->mimeData(), &cut) == paths && cut)
                QGuiApplication::clipboard()->clear();
            if (!result.steps.isEmpty())
                remember({duplicating ? Duplicating : moving ? Moving : Copying, name, int(result.made.size()),
                          result.steps});
            if (!result.error.isEmpty())
                emit failed(result.error);
            else if (job.cancelled)
                sayStopped(job);
            if (!result.made.isEmpty())
                emit done(folder, result.made.first());
        },
        Lane::Files, transferPaths(paths, folder));
}

void FileOps::duplicate(const QString &path) {
    if (!idle())
        return;
    const QFileInfo info(path);
    // A copy beside itself never clashes, so there's nothing to ask.
    startTransfer({path}, info.absolutePath(), Copy, false, {}, true);
}

QString FileOps::archiveName(const QStringList &paths, const QString &folder) {
    const QString base = paths.size() == 1 ? QFileInfo(paths.first()).fileName() : tr("Archive");
    return freeName(folder, base + ".zip");
}

// Runs bsdtar in a worker thread, feeding each complete output line to
// `onLine` and killing it if `job.cancelled` is set. Returns true on a clean
// zero exit; otherwise returns false, with `*started` false if bsdtar couldn't
// start and `*trailing` holding any unread final bytes.
template <typename OnLine>
static bool runBsdtar(const QStringList &args, FileOps::Job &job, OnLine onLine, bool *started, QByteArray *trailing) {
    QProcess bsdtar;
    bsdtar.setProcessChannelMode(QProcess::MergedChannels);
    bsdtar.start("bsdtar", args);
    *started = bsdtar.waitForStarted();
    if (!*started)
        return false;
    const auto drain = [&] {
        while (bsdtar.canReadLine())
            onLine(bsdtar.readLine());
    };
    while (!bsdtar.waitForFinished(stopCheckMs) && bsdtar.state() != QProcess::NotRunning) {
        drain();
        if (job.cancelled) {
            bsdtar.kill();
            bsdtar.waitForFinished();
            return false;
        }
    }
    drain();
    if (trailing)
        *trailing = bsdtar.readAll();
    return !job.cancelled && bsdtar.exitStatus() == QProcess::NormalExit && bsdtar.exitCode() == 0;
}

void FileOps::compress(const QStringList &selected) {
    const QStringList paths = outermost(selected);
    if (paths.isEmpty() || !idle())
        return;
    // Search results and Recents can span folders, so the archive goes in
    // the deepest folder holding them all, with their paths from there.
    const auto holds = [](const QString &folder, const QString &path) {
        const QString relative = QDir(folder).relativeFilePath(QFileInfo(path).absolutePath());
        return relative != ".." && !relative.startsWith("../");
    };
    QString folder = QFileInfo(paths.first()).absolutePath();
    for (const QString &path : paths)
        while (!holds(folder, path))
            folder = QFileInfo(folder).absolutePath();
    const QString archive = archiveName(paths, folder);
    const int count = int(paths.size());
    inBackground(
        [archive, count](const Job &job) {
            return job.done > 0 && count > 1
                       ? tr("Compressing %L1 of %Ln items into %2…", "", count).arg(qMin(job.done.load(), count)).arg(archive)
                       : tr("Compressing into %1…").arg(archive);
        },
        [paths, folder, archive](Job &job) {
            Outcome result;
            // bsdtar writes into a hidden folder of its own beside the archive, so a
            // half-written archive stays out of sight, and another compression into
            // this folder (from another window, or another Folio) can't write into
            // the same file or remove it when that one fails. The folder goes away
            // with what's left in it once bsdtar is done.
            QTemporaryDir temporary(QDir(folder).filePath(".compressing-XXXXXX"));
            if (!temporary.isValid()) {
                result.error = tr("Couldn't compress: %1").arg(temporary.errorString());
                return result;
            }
            QStringList args{"-a", "-v", "-cf", temporary.filePath(archive), "-C", folder, "--"};
            // -v names each item as bsdtar starts on it, which counts them.
            QHash<QString, qsizetype> order;
            for (const QString &path : paths) {
                args << QDir(folder).relativeFilePath(path);
                order.insert(args.last(), order.size());
            }
            // What bsdtar says that isn't an item is a problem, kept for saying why
            // it failed.
            QString errors;
            QByteArray trailing;
            bool started = false;
            const bool ok = runBsdtar(
                args, job,
                [&](const QByteArray &raw) {
                    QString line = QString::fromUtf8(raw);
                    if (line.endsWith('\n'))
                        line.chop(1);
                    if (!line.startsWith("a "))
                        errors += line + '\n';
                    else if (const auto at = order.constFind(line.mid(2)); at != order.cend())
                        job.done = int(*at + 1);
                },
                &started, &trailing);
            if (!started) {
                result.error = tr("Compressing needs bsdtar, from the libarchive package.");
                return result;
            }
            if (job.cancelled)
                return result;
            if (!ok) {
                result.error = tr("Couldn't compress: %1").arg((errors + QString::fromUtf8(trailing)).trimmed());
                return result;
            }
            // Only a finished archive is named, with a name that's free
            // now. A rename never overwrites, so if another took that
            // name first, it takes the next.
            QFile made(temporary.filePath(archive));
            QString name = archiveName(paths, folder);
            for (;;) {
                if (job.cancelled)
                    return result;
                const QString target = QDir(folder).filePath(name);
                if (renameNoReplace(made.fileName(), target))
                    break;
                const int why = errno;
                if (why == EXDEV && !taken(target) && made.rename(target))
                    break;
                if (why != EEXIST && !taken(target)) {
                    result.error = tr("Couldn't compress: %1").arg(why == EXDEV ? made.errorString()
                                                                                : QString::fromLocal8Bit(strerror(why)));
                    return result;
                }
                name = archiveName(paths, folder);
            }
            result.made << name;
            result.steps << identified({true, QDir(folder).filePath(name), {}});
            return result;
        },
        [this, folder](const Outcome &result, const Job &job) {
            if (!result.error.isEmpty()) {
                emit failed(result.error);
            } else if (job.cancelled && result.made.isEmpty()) {
                emit notice(tr("Stopped compressing; no archive was made."));
            } else if (!result.made.isEmpty()) {
                remember({Compressing, result.made.first(), 1, result.steps});
                emit done(folder, result.made.first());
            }
        },
        Lane::Files, paths);
}

// Only the owner may change a file's mode, so it's offered for one's own.
static bool ownFile(const QString &path, struct stat *st) {
    return ::lstat(QFile::encodeName(path).constData(), st) == 0 && S_ISREG(st->st_mode) && st->st_uid == ::geteuid();
}

bool FileOps::canSetExecutable(const QStringList &paths) const {
    struct stat st;
    return !paths.isEmpty() && std::all_of(paths.begin(), paths.end(), [&st](const QString &path) { return ownFile(path, &st); });
}

bool FileOps::executable(const QStringList &paths) const {
    struct stat st;
    return !paths.isEmpty() && std::all_of(paths.begin(), paths.end(), [&st](const QString &path) {
        return ownFile(path, &st) && (st.st_mode & S_IXUSR);
    });
}

void FileOps::setExecutable(const QStringList &paths, bool on) {
    // A copy still being written takes its source's mode once it's done.
    if (paths.isEmpty() || !idle())
        return;
    QStringList changed, failures;
    const auto fail = [&](const QString &path, int why) {
        failures << tr("%1 (%2)").arg(QFileInfo(path).fileName(), QString::fromLocal8Bit(strerror(why)));
    };
    for (const QString &path : paths) {
        // Looked at and changed through one handle, so a link put anywhere
        // in the path after the menu opened can't send the change elsewhere.
        const int fd = ::open(QFile::encodeName(path).constData(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        // One gone or out of reach since the menu opened says why; a
        // folder, link or someone else's file is just left alone.
        if (fd < 0 || ::fstat(fd, &st) != 0) {
            fail(path, errno);
            if (fd >= 0)
                ::close(fd);
            continue;
        }
        if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid()) {
            ::close(fd);
            continue;
        }
        // Whoever may read it may run it, so a file kept private stays so;
        // off, no one may.
        const mode_t read = st.st_mode & (S_IRUSR | S_IRGRP | S_IROTH);
        const mode_t mode = on ? (st.st_mode | read >> 2) : (st.st_mode & ~(S_IXUSR | S_IXGRP | S_IXOTH));
        // fchmod() can't take an O_PATH handle; its /proc link can be changed.
        const bool done = ::chmod(("/proc/self/fd/" + QByteArray::number(fd)).constData(), mode & 07777) == 0;
        const int why = errno;
        ::close(fd);
        if (done)
            changed << path;
        else
            fail(path, why);
    }
    if (!changed.isEmpty())
        emit modesChanged(changed);
    if (!failures.isEmpty())
        emit failed((on ? tr("Couldn't make %1 executable.") : tr("Couldn't make %1 not executable."))
                        .arg(QLocale().createSeparatedList(failures)));
}

bool FileOps::isExtractableName(const QString &path) {
    // Only multi-file archives: kindForMime != "archive" excludes ISOs (which
    // listsArchive accepts for previewing, but canExtract does not unpack),
    // and listsArchive rejects lone compressed streams like notes.txt.gz.
    // Extension-only matching keeps UI bindings, context menus and double-click
    // Backend::open() calls from reading file bytes or statting on the UI thread.
    const QString mime = QMimeDatabase().mimeTypeForFile(path, QMimeDatabase::MatchExtension).name();
    return FolderModel::kindForMime(mime) == "archive" && Previewer::listsArchive(mime);
}

bool FileOps::canExtract(const QStringList &paths) const {
    // A folder is inode/directory, never an archive, whatever its name.
    for (const QString &path : paths) {
        const QFileInfo info(path);
        if (!info.isFile() || !isExtractableName(path))
            return false;
    }
    return !paths.isEmpty();
}

// Why bsdtar couldn't extract `name`, from what it said.
static QString whyNot(const QString &name, const QString &said) {
    if (said.contains("passphrase", Qt::CaseInsensitive) || said.contains("encrypt", Qt::CaseInsensitive))
        return FileOps::tr("Couldn't extract %1: it's protected by a password.").arg(name);
    if (said.contains("Path contains '..'") || said.contains("through symlink"))
        return FileOps::tr("Couldn't extract %1: it would put files outside its folder.").arg(name);
    return FileOps::tr("Couldn't extract %1: it's damaged, or isn't an archive Folio can read.").arg(name);
}

// Unpacks `archive` into a folder named after it in `into`. bsdtar runs as a
// program of its own, so an archive made to crash it can't take Folio along,
// and a cancel can stop it. Returns what goes beside the archive: the one
// item it held, or the folder holding its several. Empty when stopped, or
// with `error` saying why it couldn't.
static QString unpack(const QString &archive, const QString &into, FileOps::Job &job, bool countEntries,
                      QString *error) {
    const QString name = QFileInfo(archive).fileName();
    const int dot = FileOps::extensionStart(name, false);
    // "...tar" would leave "..", the folder beside the archive.
    QString base = dot > 0 ? name.left(dot) : name;
    if (base == "." || base == "..")
        base = FileOps::tr("%1 contents").arg(name);
    const QString folder = QDir(into).filePath(base);
    QDir().mkdir(folder);
    // bsdtar refuses absolute paths, "..", and writing through a link, unless
    // told otherwise (-P), which it never is here. Owners and the setuid,
    // setgid and sticky bits aren't restored, as for any user but root; that
    // holds even when Folio runs as root. A password is given, so an
    // encrypted archive is refused as one, rather than having bsdtar ask on
    // a terminal there isn't, forever. Mac archives' __MACOSX folder holds
    // nothing but Finder's notes, and would make one item look like two.
    // -v names each item as it's made ("x name"), which counts them. What
    // went wrong with one follows its name ("x name: why"); only the why is
    // kept, so a name can't be taken for a reason.
    QByteArray said, trailing;
    bool started = false;
    const bool ok = runBsdtar(
        {"-x", "-v", "--no-same-owner", "--no-same-permissions", "--passphrase", "folio", "--exclude", "__MACOSX",
         "-f", archive, "-C", folder},
        job,
        [&](const QByteArray &line) {
            if (!line.startsWith("x "))
                said += line;
            else if (const qsizetype why = line.indexOf(": "); why >= 0)
                said += line.mid(why);
            if (countEntries && line.startsWith("x "))
                ++job.done;
        },
        &started, &trailing);
    if (!started) {
        *error = FileOps::tr("Extracting needs bsdtar, from the libarchive package.");
        return {};
    }
    if (job.cancelled)
        return {};
    if (!ok) {
        *error = whyNot(name, QString::fromUtf8(said + trailing));
        return {};
    }
    const QStringList items = QDir(folder).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    if (items.isEmpty()) {
        *error = FileOps::tr("There's nothing in %1 to extract.").arg(name);
        return {};
    }
    return items.size() == 1 ? QDir(folder).filePath(items.first()) : folder;
}

void FileOps::extract(const QStringList &archives) {
    if (archives.isEmpty() || !idle())
        return;
    // Each archive is unpacked into a hidden folder of its own beside it, so
    // what's half made stays out of sight and goes with that folder when
    // it's stopped or fails. Only what's finished is moved out, which on the
    // same drive is a rename.
    QList<std::shared_ptr<QTemporaryDir>> hidden;
    QStringList into;
    for (const QString &archive : archives) {
        const QFileInfo info(archive);
        auto temporary = std::make_shared<QTemporaryDir>(info.absoluteDir().filePath(".extracting-XXXXXX"));
        if (!temporary->isValid()) {
            emit failed(tr("Couldn't extract %1: %2").arg(info.fileName(), temporary->errorString()));
            return;
        }
        hidden << temporary;
        into << temporary->path();
    }
    const QString name = QFileInfo(archives.first()).fileName();
    const int count = archives.size();
    inBackground(
        [name, count](const Job &job) {
            if (count > 1)
                return counting(job, tr("Extracting %L1 of %Ln archives…", "", job.total),
                                tr("Extracting %Ln archives…", "", count));
            return job.done > 0 ? tr("Extracting %1: %Ln items…", "", job.done).arg(name) : tr("Extracting %1…").arg(name);
        },
        [archives, into](Job &job) {
            // Several archives count themselves; one counts what's in it.
            Outcome result;
            const bool one = archives.size() == 1;
            job.total = one ? 0 : archives.size();
            for (qsizetype i = 0; i < archives.size() && !job.cancelled; ++i) {
                QString error;
                result.made << unpack(archives[i], into[i], job, one, &error);
                if (!error.isEmpty())
                    result.failures << error;
                if (!one)
                    ++job.done;
            }
            return result;
        },
        [this, archives, hidden, name, count](const Outcome &result, const Job &job) {
            if (job.cancelled) {
                for (const auto &folder : hidden)
                    folder->remove();
                emit notice(count == 1 ? tr("Stopped extracting %1; nothing was extracted.").arg(name)
                                       : tr("Stopped extracting; nothing was extracted."));
                return;
            }
            if (!result.failures.isEmpty())
                emit failed(result.failures.join(' '));
            // What each archive gave goes in beside it, a name that's taken
            // asked about first, as a paste's is: taken already, or by what
            // an archive before it gives.
            QList<std::pair<QString, QString>> items, clashing;
            QStringList from;
            QSet<QString> placed;
            for (qsizetype i = 0; i < result.made.size(); ++i) {
                if (result.made[i].isEmpty())
                    continue;
                const QFileInfo archive(archives[i]);
                items << std::pair{result.made[i], archive.absolutePath()};
                from << archive.fileName();
                const QString there = archive.absoluteDir().filePath(QFileInfo(result.made[i]).fileName());
                if (taken(there) || placed.contains(there))
                    clashing << items.last();
                placed.insert(there);
            }
            if (items.isEmpty()) {
                for (const auto &folder : hidden)
                    folder->remove();
                return;
            }
            // Placed off the UI thread too, since merging into a folder
            // that's there goes through all of it, and it can be stopped.
            // The hidden folders go once what's in them is placed, with
            // whatever was skipped or stopped, or once the clash is dropped.
            const auto place = [this, items, from, hidden, name, count](const QHash<QString, Choice> &choices) {
                inBackground(
                    [name, count](const Job &) {
                        return count > 1 ? tr("Extracting %Ln archives…", "", count) : tr("Extracting %1…").arg(name);
                    },
                    [items, choices](Job &job) {
                        Outcome result;
                        for (const auto &[item, into] : items) {
                            const QStringList names = transfer({item}, into, Move, &result.error, choices, &job, &result.steps);
                            if (result.made.isEmpty() && !names.isEmpty())
                                result.made = {into, names.first()};
                            if (!result.error.isEmpty() || job.cancelled)
                                break;
                        }
                        return result;
                    },
                    [this, from, hidden, name, count](const Outcome &result, const Job &job) {
                        // The folders a merge emptied were the hidden ones'
                        // own, and went with them: there's nothing to make
                        // again. Moved out of its hidden folder, what was
                        // extracted is new where it is now: undo sends it to
                        // the trash, as it does a copy.
                        QList<Step> steps = result.steps;
                        steps.removeIf([](const Step &step) { return step.folder; });
                        for (Step &step : steps)
                            if (!step.trash) {
                                step.trash = true;
                                step.other.clear();
                            }
                        for (const auto &folder : hidden)
                            folder->remove();
                        if (!steps.isEmpty())
                            remember({Extracting, from.first(), int(from.size()), steps});
                        if (!result.error.isEmpty())
                            emit failed(result.error);
                        else if (job.cancelled && steps.isEmpty())
                            emit notice(count == 1 ? tr("Stopped extracting %1; nothing was extracted.").arg(name)
                                                   : tr("Stopped extracting; nothing was extracted."));
                        else if (job.cancelled)
                            emit notice(count == 1 ? tr("Stopped extracting %1; only part of it was extracted.").arg(name)
                                                   : tr("Stopped extracting; only part was extracted."));
                        if (!result.made.isEmpty())
                            emit done(result.made.first(), result.made.last());
                    });
            };
            if (clashing.isEmpty()) {
                place({});
                return;
            }
            m_pending = Pending{clashing, {}, place, QStringList(placed.begin(), placed.end())};
            emit clashChanged();
        },
        Lane::Files, archives);
}

void FileOps::trash(const QStringList &paths) {
    if (paths.isEmpty())
        return;
    const int count = paths.size();
    auto work = [paths](Job &job) {
        Outcome result;
        eachOutermost(paths, job, [&](const QString &path) {
            QString why;
            // In the trash, but not found there, it can't be undone.
            if (const QString trashed = trashOne(path, &why); !trashed.isEmpty())
                result.steps << identified({true, path, trashed});
            else if (!why.isEmpty())
                result.failures << tr("%1 (%2)").arg(QFileInfo(path).fileName(), why);
        });
        return result;
    };
    auto done = [this, name = QFileInfo(paths.first()).fileName()](const Outcome &result, const Job &job) {
        if (!result.steps.isEmpty())
            remember({Trashing, name, int(result.steps.size()), result.steps});
        if (!result.failures.isEmpty())
            emit failed(tr("Couldn't move to the trash: %1").arg(QLocale().createSeparatedList(result.failures)));
        else if (job.cancelled)
            sayStopped(job);
    };
    if (!m_busy.isEmpty()) {
        runBeside(paths, std::move(work), std::move(done));
        return;
    }
    if (!idle())
        return;
    if (overlapsActiveWork(paths)) {
        emit failed(tr("Try again once the work under way is done."));
        return;
    }
    inBackground(
        [count](const Job &job) {
            return counting(job, tr("Moving %L1 of %Ln items to the trash…", "", job.total),
                            tr("Moving %Ln items to the trash…", "", count));
        },
        std::move(work), std::move(done), Lane::Files, paths);
}

QStringList FileOps::trashedFrom(const QString &original) {
    const QString name = QFileInfo(original).fileName();
    QStringList found;
    for (const QString &dir : trashDirs())
        for (const QString &note : QDir(dir + "/info").entryList(QDir::Files | QDir::Hidden))
            if (note.startsWith(name) && note.endsWith(".trashinfo")
                && originalPath(dir + "/files/" + note.chopped(10)) == original)
                found << dir + "/files/" + note.chopped(10);
    return found;
}

// Deletion times count only seconds, so two trashed in one can tie: what
// was there before isn't it, whatever its time.
QString FileOps::trashedSince(const QString &original, const QStringList &before) {
    QString found;
    QDateTime newest;
    for (const QString &item : trashedFrom(original)) {
        const QDateTime when = deletedAt(item);
        if (!before.contains(item) && (found.isEmpty() || when > newest)) {
            found = item;
            newest = when;
        }
    }
    return found;
}

// The home trash is filled here rather than by GIO, which doesn't say where
// in the trash an item went, and undo needs to know that to bring it back.
// Each item gets its note first, under a name no other item can take at
// the same time, then goes in, as the freedesktop Trash spec has it. Other
// drives' trash folders, with their own rules, are GIO's to fill, and the
// item is looked for there once it's gone.
QString FileOps::trashOne(const QString &path, QString *error) {
    const QFileInfo item(path);
    const QString trash = homeTrash();
    if (!taken(path)) {
        *error = QString::fromLocal8Bit(strerror(ENOENT));
        return {};
    }
    const auto owner = QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner;
    if (QDir().mkpath(trash + "/files", owner) && QDir().mkpath(trash + "/info", owner)
        && sameDrive(path, trash)) {
        const QByteArray note = "[Trash Info]\nPath=" + QUrl::toPercentEncoding(item.absoluteFilePath(), "/")
                                + "\nDeletionDate=" + QDateTime::currentDateTime().toString("yyyy-MM-ddTHH:mm:ss").toUtf8() + "\n";
        // A name taken in either folder goes on to the next; a drive that
        // turns out to be another (a btrfs subvolume) goes to GIO.
        for (int n = 1, why = EEXIST; why == EEXIST; ++n) {
            const QString name = n == 1 ? item.fileName() : item.fileName() + '.' + QString::number(n);
            QFile info(trash + "/info/" + name + ".trashinfo");
            if (!info.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
                if (taken(info.fileName()))
                    continue;
                *error = info.errorString();
                return {};
            }
            const bool written = info.write(note) == note.size() && info.flush();
            info.close();
            const QString trashed = trash + "/files/" + name;
            if (written && renameNoReplace(path, trashed))
                return trashed;
            why = errno;
            info.remove();
            if (!written || (why != EEXIST && why != EXDEV)) {
                *error = written ? QString::fromLocal8Bit(strerror(why)) : info.errorString();
                return {};
            }
        }
    }
    const QStringList before = trashedFrom(item.absoluteFilePath());
    GFile *file = g_file_new_for_path(QFile::encodeName(path).constData());
    GError *problem = nullptr;
    const bool trashed = g_file_trash(file, nullptr, &problem);
    g_object_unref(file);
    if (!trashed) {
        *error = problem ? QString::fromUtf8(problem->message) : QString();
        if (problem)
            g_error_free(problem);
        return {};
    }
    return trashedSince(item.absoluteFilePath(), before);
}

QString FileOps::homeTrash() {
    // The trash is told from paths once they're cleaned, and cleaning takes
    // link/.. to the folder beside link, not to where link leads.
    const QString data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    const QString real = data.split('/').contains("..") ? QFileInfo(data).canonicalFilePath() : QString();
    return (real.isEmpty() ? data : real) + "/Trash";
}

QStringList FileOps::trashDirs() {
    QStringList dirs{homeTrash()};
    // Drives keep their own trash at the top, so deleting never copies
    // across disks: .Trash-<uid> (or .Trash/<uid>).
    const QString uid = QString::number(getuid());
    for (const QStorageInfo &volume : QStorageInfo::mountedVolumes()) {
        for (const QString &dir : {volume.rootPath() + "/.Trash-" + uid, volume.rootPath() + "/.Trash/" + uid})
            if (QFileInfo(dir + "/files").isDir() && !dirs.contains(dir))
                dirs << dir;
    }
    return dirs;
}

// The trash folder whose files `path` is among, read from the path: asking
// every mounted drive would stall the window on one that doesn't answer.
static QString trashFor(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    const auto under = [&clean](const QString &dir) { return clean == dir + "/files" || clean.startsWith(dir + "/files/"); };
    if (const QString home = QDir::cleanPath(FileOps::homeTrash()); under(home))
        return home;
    // A drive's own, at its top; the innermost, as a drive can be mounted in
    // another's trash. The only drive asked is the one named there.
    const QString uid = QString::number(getuid());
    QString found;
    for (const QString &marker : {"/.Trash-" + uid, "/.Trash/" + uid}) {
        for (qsizetype at = clean.indexOf(marker + "/files"); at >= 0; at = clean.indexOf(marker + "/files", at + 1)) {
            const QString dir = clean.left(at + marker.size()), top = at == 0 ? QStringLiteral("/") : clean.left(at);
            if (dir.size() > found.size() && under(dir) && QStorageInfo(top).rootPath() == top)
                found = dir;
        }
    }
    return found;
}

bool FileOps::inTrash(const QString &path) {
    return !trashFor(path).isEmpty();
}

bool FileOps::canTrash(const QStringList &paths) {
    const QString gvfs = Mounter::root();
    const auto underGvfs = [&gvfs](const QString &path) {
        return path == gvfs || path.startsWith(gvfs + QLatin1Char('/'));
    };
    for (const QString &path : paths) {
        // Canonical, so a phone reached through the staging root's
        // Media/Apps links counts as the GVfs mount it is; the path as
        // written covers a link whose target is already gone.
        if (underGvfs(QDir::cleanPath(path)) || underGvfs(QFileInfo(path).canonicalFilePath()))
            return false;
    }
    return true;
}

QString FileOps::infoFileFor(const QString &trashedPath) {
    // Only what's directly in a trash's files folder was trashed on its own,
    // with a note. What's inside a trashed folder came along with it and has
    // none; looking one level up would find a file in a trashed folder that
    // happens to be called "info".
    const QFileInfo item(trashedPath);
    const QString folder = QDir::cleanPath(item.absolutePath());
    const QString dir = trashFor(folder);
    return !dir.isEmpty() && folder == dir + "/files" ? dir + "/info/" + item.fileName() + ".trashinfo" : QString();
}

QString FileOps::originalPath(const QString &trashedPath) {
    QFile info(infoFileFor(trashedPath));
    if (info.fileName().isEmpty() || !info.open(QIODevice::ReadOnly))
        return {};
    for (const QByteArray &line : info.readAll().split('\n')) {
        if (!line.startsWith("Path="))
            continue;
        const QString path = QUrl::fromPercentEncoding(line.mid(5).trimmed());
        if (path.startsWith('/'))
            return path;
        // A drive's own trash records paths from the top of that drive.
        const QString up = QFileInfo(QFileInfo(QFileInfo(trashedPath).absolutePath()).absolutePath()).absolutePath();
        const QString top = QFileInfo(up).fileName() == ".Trash" ? QFileInfo(up).absolutePath() : up;
        return QDir(top).filePath(path);
    }
    return {};
}

QDateTime FileOps::deletedAt(const QString &trashedPath) {
    QFile info(infoFileFor(trashedPath));
    if (info.fileName().isEmpty() || !info.open(QIODevice::ReadOnly))
        return {};
    for (const QByteArray &line : info.readAll().split('\n'))
        if (line.startsWith("DeletionDate="))
            // Local time, without a zone, as the spec writes it.
            return QDateTime::fromString(QString::fromUtf8(line.mid(13).trimmed()), Qt::ISODate);
    return {};
}

QString FileOps::restoreOne(const QString &trashedPath, QString *error, Job *job) {
    const QString original = originalPath(trashedPath);
    if (original.isEmpty()) {
        *error = tr("%1 has no record of where it came from.").arg(QFileInfo(trashedPath).fileName());
        return {};
    }
    const QString folder = QFileInfo(original).absolutePath();
    if (!QDir().mkpath(folder)) {
        *error = tr("Couldn't recreate %1.").arg(folder);
        return {};
    }
    const QString destination = QDir(folder).filePath(freeName(folder, QFileInfo(original).fileName()));
    // A link is made again rather than renamed, which across drives would
    // copy what it leads to.
    if (!QFileInfo(trashedPath).isSymLink() && QFile::rename(trashedPath, destination)) {
        QFile::remove(infoFileFor(trashedPath));
        return destination;
    }
    // Across drives (rare: trash lives on the item's own drive), it moves
    // the way a move across drives does, each original removed once it's
    // copied. The note stays while anything of it is left in the trash.
    if (!copyRecursively(trashedPath, destination, error, true, job)) {
        // What arrived is now the only copy of it, so where it went is said,
        // stopped when asked or not.
        const QString name = QFileInfo(trashedPath).fileName();
        if (taken(destination))
            *error = error->isEmpty() ? tr("Stopped partway: part of %1 is restored, to %2.").arg(name, destination)
                                      : tr("Restored only part of %1, to %2: %3").arg(name, destination, *error);
        return {};
    }
    if (taken(trashedPath)) {
        *error = tr("Restored %1, but couldn't remove it from the trash.").arg(QFileInfo(trashedPath).fileName());
        return {};
    }
    QFile::remove(infoFileFor(trashedPath));
    return destination;
}

bool FileOps::deleteTrashed(const QString &trashedPath) {
    const QFileInfo item(trashedPath);
    const bool removed = item.isDir() && !item.isSymLink() ? QDir(trashedPath).removeRecursively()
                                                           : QFile::remove(trashedPath);
    // The note goes once its item is gone, so what's left can be restored.
    if (const QString note = infoFileFor(trashedPath); removed && !note.isEmpty())
        QFile::remove(note);
    return removed;
}

int FileOps::emptyTrashDir(const QString &trashDir, Job *job) {
    int count = 0;
    const QDir files(trashDir + "/files");
    for (const QFileInfo &item : files.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System)) {
        if (job && job->cancelled)
            break;
        if (deleteTrashed(item.absoluteFilePath()))
            ++count;
        if (job)
            ++job->done;
    }
    // The size cache goes too. A note without its item stays: something
    // being trashed gets its note first, so it may be on its way.
    QFile::remove(trashDir + "/directorysizes");
    return count;
}

int FileOps::trashCount() const {
    int count = 0;
    for (const QString &dir : trashDirs())
        count += QDir(dir + "/files").entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).size();
    return count;
}

void FileOps::restore(const QStringList &paths) {
    if (paths.isEmpty() || !idle())
        return;
    // Restoring across drives copies, which for a folder can take a while.
    const int count = paths.size();
    inBackground(
        [count](const Job &job) {
            return counting(job, tr("Restoring %L1 of %Ln items…", "", job.total), tr("Restoring %Ln items…", "", count));
        },
        [paths](Job &job) {
            Outcome result;
            eachOutermost(paths, job, [&](const QString &path) {
                QString error;
                const QString to = restoreOne(path, &error, &job);
                if (!to.isEmpty())
                    result.made = {to};
                else if (!error.isEmpty())
                    result.failures << error;
            });
            return result;
        },
        [this, count](const Outcome &result, const Job &job) {
            if (!result.failures.isEmpty())
                emit failed(result.failures.join(' '));
            else if (job.cancelled)
                sayStopped(job);
            else if (!result.made.isEmpty()) {
                const QFileInfo last(result.made.first());
                emit notice(count == 1 ? tr("Restored %1 to %2.").arg(last.fileName(), last.absolutePath())
                                       : tr("Restored %Ln items.", "", count));
            }
        });
}

// Deleting for good can't be undone, and what's deleted can't be redone
// either, so the redos go. The undos stay: those that need what's gone say
// so when they're tried.
static void forgetRedos() {
    s_redo.clear();
    tellEveryone();
}

void FileOps::deleteForever(const QStringList &paths) {
    if (paths.isEmpty())
        return;
    const int count = paths.size();
    auto work = [paths](Job &job) {
        Outcome result;
        eachOutermost(paths, job, [&](const QString &path) {
            if (!deleteTrashed(path))
                result.failures << path;
        });
        return result;
    };
    auto done = [this](const Outcome &result, const Job &job) {
        if (!result.failures.isEmpty())
            emit failed(tr("Couldn't delete %Ln items.", "", result.failures.size()));
        else if (job.cancelled)
            sayStopped(job);
    };
    if (!m_busy.isEmpty()) {
        if (runBeside(paths, std::move(work), std::move(done)))
            forgetRedos();
        return;
    }
    if (!idle())
        return;
    if (overlapsActiveWork(paths)) {
        emit failed(tr("Try again once the work under way is done."));
        return;
    }
    forgetRedos();
    inBackground(
        [count](const Job &job) {
            return counting(job, tr("Deleting %L1 of %Ln items…", "", job.total), tr("Deleting %Ln items…", "", count));
        },
        std::move(work), std::move(done), Lane::Files, paths);
}

void FileOps::emptyTrash() {
    if (!idle())
        return;
    forgetRedos();
    inBackground(
        [](const Job &job) {
            return counting(job, tr("Emptying the trash: %L1 of %Ln items…", "", job.total), tr("Emptying the trash…"));
        },
        [](Job &job) {
            const QStringList dirs = trashDirs();
            int total = 0;
            for (const QString &dir : dirs)
                total += QDir(dir + "/files").entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).size();
            job.total = total;
            int count = 0;
            for (const QString &dir : dirs)
                count += emptyTrashDir(dir, &job);
            return count;
        },
        [this](int count, const Job &job) {
            if (job.cancelled)
                sayStopped(job);
            else
                emit notice(tr("Emptied the trash: %Ln items deleted.", "", count));
        });
}

QString FileOps::rename(const QString &path, const QString &name) {
    const QString clean = name.trimmed();
    const QFileInfo info(path);
    if (clean.isEmpty() || clean == info.fileName())
        return {};
    if (clean.contains('/'))
        return tr("A name can't contain \"/\".");
    if (!canStart(Lane::Files))
        return tr("Try again once the work under way is done.");
    const QString destination = QDir(info.absolutePath()).filePath(clean);
    // Refuse an existing entry up front so fallback rename paths can't
    // overwrite a dangling symlink, while still allowing case-only renames
    // on case-insensitive drives (where both paths name the same item).
    if (taken(destination) && !sameItem(path, destination))
        return tr("%1 already exists here.").arg(clean);
    if (!QFile::rename(path, destination))
        return taken(destination) ? tr("%1 already exists here.").arg(clean)
                                  : tr("Couldn't rename %1.").arg(info.fileName());
    remember({Renaming, info.fileName(), 1, {identified({false, destination, path})}});
    emit renamed(path, destination);
    emit done(info.absolutePath(), clean);
    return {};
}

QString FileOps::suggestNewFolderName(const QString &folder) const {
    // Not "New Folder", the menu's command: many languages word a command
    // as a verb and a name as a noun.
    QString name = tr("Untitled Folder");
    for (int n = 2; taken(QDir(folder).filePath(name)); ++n)
        name = tr("Untitled Folder %1").arg(n);
    return name;
}

QString FileOps::createFolder(const QString &folder, const QString &name) {
    const QString clean = name.trimmed();
    if (clean.isEmpty())
        return {};
    if (clean.contains('/'))
        return tr("A name can't contain \"/\".");
    if (!canStart(Lane::Files))
        return tr("Try again once the work under way is done.");
    if (!QFileInfo(folder).isDir() || inTrash(folder))
        return tr("Folders can't be made here.");
    const QString destination = QDir::cleanPath(QDir(folder).filePath(clean));
    if (taken(destination))
        return tr("%1 already exists here.").arg(clean);
    if (!QDir(folder).mkdir(clean))
        return taken(destination) ? tr("%1 already exists here.").arg(clean)
                                  : tr("Couldn't create a folder here.");
    remember({MakingFolder, clean, 1, {identified({true, destination, {}})}});
    emit done(folder, clean);
    return {};
}

// Undo and redo.

// Adds a change to the undos or redos, letting go of the oldest past the
// latest few.
static void keep(QList<FileOps::Change> &list, const FileOps::Change &change) {
    list << change;
    if (list.size() > historyLength)
        list.removeFirst();
}

void FileOps::remember(const Change &change) {
    keep(s_undo, change);
    s_redo.clear();
    tellEveryone();
}

void FileOps::renumber(const Job &job) {
    if (job.renumbered.isEmpty())
        return;
    // An item made again more than once goes from what it was before the
    // job to what it is last, followed through each change in order.
    using Id = std::pair<quint64, quint64>;
    QHash<Id, Id> now, before;
    for (const Job::Renumbered &item : job.renumbered) {
        const Id was{item.device, item.inode}, is{item.nowDevice, item.nowInode};
        const Id first = before.contains(was) ? before.take(was) : was;
        now.insert(first, is);
        before.insert(is, first);
    }
    for (QList<Change> *history : {&s_undo, &s_redo})
        for (Change &change : *history)
            for (Step &step : change.steps)
                if (const auto it = now.constFind({step.device, step.inode}); it != now.cend()) {
                    step.device = it->first;
                    step.inode = it->second;
                }
}

void FileOps::forgetHistory() {
    s_undo.clear();
    s_redo.clear();
    tellEveryone();
}

QString FileOps::undoName() const {
    if (s_undo.isEmpty())
        return {};
    switch (s_undo.last().kind) {
    case Renaming: return tr("Undo Rename");
    case Moving: return tr("Undo Move");
    case Copying: return tr("Undo Copy");
    case Duplicating: return tr("Undo Duplicate");
    case MakingFolder: return tr("Undo New Folder");
    case Compressing: return tr("Undo Compress");
    case Extracting: return tr("Undo Extract");
    case Trashing: return tr("Undo Delete");
    }
    return {};
}

// What undoing or redoing `change` did, in a sentence.
static QString didMessage(const FileOps::Change &change, bool undoing) {
    const QString &name = change.name;
    const int n = change.count;
    switch (change.kind) {
    case FileOps::Renaming:
        return undoing ? FileOps::tr("Undid renaming %1.").arg(name) : FileOps::tr("Redid renaming %1.").arg(name);
    case FileOps::Moving:
        return undoing ? FileOps::tr("Undid moving %Ln items.", "", n) : FileOps::tr("Redid moving %Ln items.", "", n);
    case FileOps::Copying:
        return undoing ? FileOps::tr("Undid copying %Ln items.", "", n) : FileOps::tr("Redid copying %Ln items.", "", n);
    case FileOps::Duplicating:
        return undoing ? FileOps::tr("Undid duplicating %1.").arg(name) : FileOps::tr("Redid duplicating %1.").arg(name);
    case FileOps::MakingFolder:
        return undoing ? FileOps::tr("Undid making %1.").arg(name) : FileOps::tr("Redid making %1.").arg(name);
    case FileOps::Compressing:
        return undoing ? FileOps::tr("Undid compressing into %1.").arg(name)
                       : FileOps::tr("Redid compressing into %1.").arg(name);
    case FileOps::Extracting:
        if (n > 1)
            return undoing ? FileOps::tr("Undid extracting %Ln archives.", "", n)
                           : FileOps::tr("Redid extracting %Ln archives.", "", n);
        return undoing ? FileOps::tr("Undid extracting %1.").arg(name) : FileOps::tr("Redid extracting %1.").arg(name);
    case FileOps::Trashing:
        return undoing ? FileOps::tr("Undid moving %Ln items to the trash.", "", n)
                       : FileOps::tr("Redid moving %Ln items to the trash.", "", n);
    }
    return {};
}

// Whether everything is where `steps` left it, so flipping them (the last
// first) does what it says: each item where it was put, and nothing in the
// place it goes back to. A sentence saying what's changed when not.
static QString unchanged(const QList<FileOps::Step> &steps, bool undoing) {
    // What the steps before have moved, which isn't on disk yet.
    QHash<QString, bool> after;
    const auto there = [&](const QString &path) {
        const auto it = after.constFind(path);
        return it != after.cend() ? *it : taken(path);
    };
    for (auto step = steps.crbegin(); step != steps.crend(); ++step) {
        const auto [now, next] = ends(*step);
        // An item in the trash is the one trashed only while its note still
        // says it came from here: once it was deleted for good, the name
        // there can have gone to another.
        const bool trashed = step->trash && !step->other.isEmpty();
        // Nor is anything else put where it was.
        if (!now.isEmpty()
            && (!there(now) || (trashed && FileOps::originalPath(now) != step->path)
                || (!after.contains(now) && !sameAsLeft(*step, now)))) {
            const QString name = QFileInfo(step->path).fileName();
            return undoing ? FileOps::tr("Can't undo that: %1 isn't where it was left.").arg(name)
                           : FileOps::tr("Can't redo that: %1 isn't where it was left.").arg(name);
        }
        if (!next.isEmpty() && there(next)) {
            const QFileInfo blocked(next);
            const QString folder = QFileInfo(blocked.absolutePath()).fileName();
            return undoing ? FileOps::tr("Can't undo that: %1 already exists in %2.").arg(blocked.fileName(), folder)
                           : FileOps::tr("Can't redo that: %1 already exists in %2.").arg(blocked.fileName(), folder);
        }
        if (!now.isEmpty())
            after[now] = false;
        if (!next.isEmpty())
            after[next] = true;
    }
    return {};
}

// Gives a folder made again its permissions and modified time.
static void settle(const FileOps::Step &step) {
    ::chmod(QFile::encodeName(step.path).constData(), step.mode & 07777);
    setModifiedTime(step.path, step.modified);
}

// Makes the change in `step` the other way (back, or forward again),
// turning `step` around to match. A move across drives that doesn't all
// go leaves `moved`, the steps that put back what did.
static bool flip(FileOps::Step &step, QString *error, FileOps::Job *job, QList<FileOps::Step> *moved) {
    if (step.folder) {
        const QByteArray path = QFile::encodeName(step.path);
        const QString name = QFileInfo(step.path).fileName();
        // Made open to its owner, so what goes back in can; it gets its own
        // permissions once that has (settle()).
        if (step.gone && ::mkdir(path.constData(), (step.mode & 07777) | S_IRWXU) != 0) {
            *error = FileOps::tr("Couldn't create %1.").arg(name);
            return false;
        }
        struct stat now;
        if (!step.gone && ::lstat(path.constData(), &now) == 0)
            step.mode = now.st_mode;
        if (!step.gone && ::rmdir(path.constData()) != 0) {
            *error = FileOps::tr("Couldn't remove %1.").arg(name);
            return false;
        }
        // Removed, it keeps the inode it had; made again, it has another.
        step.gone = !step.gone;
        if (!step.gone) {
            const FileOps::Step was = step;
            step = identified(step);
            if (job && was.inode != 0 && step.inode != 0)
                job->renumbered << FileOps::Job::Renumbered{was.device, was.inode, step.device, step.inode};
        }
        return true;
    }
    if (!step.trash) {
        // The folder it came from may have gone with it, as a merge's does.
        QDir().mkpath(QFileInfo(step.other).absolutePath());
        QList<FileOps::Step> went;
        if (!put(step.path, step.other, true, error, job, nullptr, &went)) {
            *moved = went;
            return false;
        }
        std::swap(step.path, step.other);
        step = identified(step);
        return true;
    }
    if (step.other.isEmpty()) {
        // A copy in a folder copied read-only, as its original was, can go
        // only while its folder lets it, which then gets its permissions
        // back.
        const QByteArray folder = QFile::encodeName(QFileInfo(step.path).absolutePath());
        struct stat holder;
        const bool opened = ::access(folder.constData(), W_OK) != 0 && ::stat(folder.constData(), &holder) == 0
                            && ::chmod(folder.constData(), (holder.st_mode & 07777) | S_IWUSR) == 0;
        const auto close = qScopeGuard([&] {
            if (opened)
                ::chmod(folder.constData(), holder.st_mode & 07777);
        });
        QString why;
        step.other = FileOps::trashOne(step.path, &why);
        if (step.other.isEmpty())
            *error = FileOps::tr("Couldn't move %1 to the trash: %2").arg(QFileInfo(step.path).fileName(), why);
        step = identified(step);
        return !step.other.isEmpty();
    }
    const QString back = FileOps::restoreOne(step.other, error, job);
    if (back.isEmpty())
        return false;
    step.path = back;
    step.other.clear();
    step = identified(step);
    return true;
}

void FileOps::undo() {
    step(true);
}

void FileOps::redo() {
    step(false);
}

void FileOps::step(bool undoing) {
    QList<Change> &from = undoing ? s_undo : s_redo;
    if (from.isEmpty()) {
        emit notice(undoing ? tr("There's nothing to undo.") : tr("There's nothing to redo."));
        return;
    }
    if (!idle(Lane::History))
        return;
    if (const QString problem = unchanged(from.last().steps, undoing); !problem.isEmpty()) {
        emit failed(problem);
        return;
    }
    // Taken off while it runs, nothing else changing the history meanwhile.
    const Change change = from.takeLast();
    tellEveryone();
    inBackground(
        [undoing](const Job &job) {
            return undoing ? counting(job, tr("Undoing %L1 of %Ln items…", "", job.total), tr("Undoing…"))
                           : counting(job, tr("Redoing %L1 of %Ln items…", "", job.total), tr("Redoing…"));
        },
        [steps = change.steps](Job &job) mutable {
            Outcome result;
            job.total = steps.size();
            result.left = steps.size();
            QList<Step> moved;
            while (result.left > 0 && !job.cancelled && flip(steps[result.left - 1], &result.error, &job, &moved)) {
                --result.left;
                ++job.done;
            }
            // What went back into a folder made again changed it.
            for (qsizetype i = result.left; i < steps.size(); ++i)
                if (steps[i].folder && !steps[i].gone)
                    settle(steps[i]);
            // What a step stopped partway had moved is put back before it
            // goes again; what's been put back is done with, never redone.
            result.steps = steps.mid(0, result.left);
            for (Step &step : moved) {
                step.back = true;
                result.steps << step;
            }
            for (const Step &step : steps.mid(result.left))
                if (!step.back)
                    result.steps << step;
            result.left += moved.size();
            return result;
        },
        [this, change, undoing](const Outcome &result, const Job &job) {
            // What was flipped goes over to the other list, turned around so
            // it flips back the last first too; what wasn't stays.
            if (result.left > 0)
                (undoing ? s_undo : s_redo) << Change{change.kind, change.name, change.count, result.steps.mid(0, result.left)};
            if (result.left < result.steps.size()) {
                QList<Step> flipped = result.steps.mid(result.left);
                std::reverse(flipped.begin(), flipped.end());
                keep(undoing ? s_redo : s_undo, Change{change.kind, change.name, change.count, flipped});
            }
            tellEveryone();
            if (!result.error.isEmpty())
                emit failed(result.error);
            else if (job.cancelled && result.left > 0)
                sayStopped(job);
            else
                emit notice(didMessage(change, undoing));
            // A rename undone or redone moves the item back or on again;
            // each flipped step is now at `path`, from `other`.
            if (change.kind == Renaming)
                for (const Step &step : result.steps.mid(result.left))
                    if (!step.trash && !step.folder)
                        emit renamed(step.other, step.path);
            // What's back in a folder is selected there, as after a paste.
            for (const Step &step : result.steps.mid(result.left))
                if (!step.folder && (!step.trash || step.other.isEmpty())) {
                    const QFileInfo item(step.path);
                    emit done(item.absolutePath(), item.fileName());
                    break;
                }
        },
        Lane::History);
}

QString FileOps::linkProblem(const QString &path) {
    const QByteArray encoded = QFile::encodeName(path);
    struct stat st{};
    if (::stat(encoded.constData(), &st) == 0)
        return {};
    const int err = errno;
    struct stat lst{};
    if (::lstat(encoded.constData(), &lst) != 0 || !S_ISLNK(lst.st_mode))
        return {};
    const QString name = QFileInfo(path).fileName();
    const QString kind = FolderModel::linkKindForError(err);
    if (kind == QLatin1String("loop"))
        return tr("Can't open %1: the link loops back on itself.").arg(name);
    if (kind == QLatin1String("unreadable"))
        return tr("Can't open %1: permission was refused.").arg(name);
    return tr("Can't open %1: the link's target doesn't exist.").arg(name);
}

// The type apps are registered for: a folder's, or the file's by its name
// and contents.
static QString mimeFor(const QString &path) {
    const QFileInfo info(path);
    if (info.isDir())
        return QStringLiteral("inode/directory");
    if (info.isSymLink() && !info.exists())
        return QStringLiteral("inode/symlink");
    return QMimeDatabase().mimeTypeForFile(info).name();
}

QString FileOps::omarchyEditor() {
    const QString path = QDir::homePath() + "/.local/state/omarchy/defaults/editor";
    QString editor;
    if (QFileInfo(path).isFile()) {
        QFile setting(path);
        if (setting.open(QIODevice::ReadOnly))
            editor = QString::fromUtf8(setting.readLine()).trimmed();
    } else {
        editor = QStringLiteral("plain");
    }
    // sublime-text-4 ships subl; older settings say sublime_text.
    if (editor == "sublime_text")
        editor = "subl";
    if (editor.isEmpty() || QStandardPaths::findExecutable(editor).isEmpty())
        editor = "nvim";
    return editor;
}

QString FileOps::editorAppName(const QVariantList &apps) {
    const QString editor = omarchyEditor();
    for (const QVariant &app : apps)
        if (QFileInfo(app.toMap().value("executable").toString()).fileName() == editor)
            return app.toMap().value("name").toString();
    return {};
}

QVariantList FileOps::foldHandlerRepeats(QVariantList apps) {
    if (apps.isEmpty() || apps.first().toMap().value("id") != "omarchy-launch-editor.desktop"
        || !apps.first().toMap().value("isDefault").toBool())
        return apps;
    const QString name = apps.first().toMap().value("name").toString();
    for (qsizetype i = apps.size() - 1; i > 0; --i)
        if (apps.at(i).toMap().value("name").toString() == name)
            apps.removeAt(i);
    return apps;
}

// App metadata lookups (g_app_info_get_all, g_app_info_get_all_for_type,
// g_app_info_get_default_for_type) scan desktop files on disk and run on the
// UI thread whenever the selection changes in Columns view. Cache them keyed
// by the mtimes of the config/applications locations and a local epoch bumped
// by setDefaultApp().
struct AppCache {
    QByteArray stamp;
    QString editorName;
    bool hasEditorName = false;
    QHash<QString, QString> defaultNames;
    QHash<QString, QVariantList> appsByMime;
    QVariantList allApps;
    bool hasAllApps = false;
};

static quint64 s_appCacheEpoch = 0;

static void appendStatStamp(QByteArray &out, const QString &path) {
    struct stat st{};
    if (::stat(QFile::encodeName(path).constData(), &st) == 0) {
        out += QByteArray::number(qint64(st.st_mtim.tv_sec));
        out += ':';
        out += QByteArray::number(qint64(st.st_mtim.tv_nsec));
        out += ':';
        out += QByteArray::number(qint64(st.st_size));
    }
    out += '|';
}

static AppCache &appCache() {
    static AppCache cache;
    const QString home = QDir::homePath();
    QByteArray stamp;
    stamp.reserve(512);
    stamp += QByteArray::number(s_appCacheEpoch);
    stamp += '|';
    stamp += qgetenv("HOME");
    stamp += '|';
    stamp += qgetenv("PATH");
    stamp += '|';
    stamp += qgetenv("XDG_CONFIG_HOME");
    stamp += '|';
    stamp += qgetenv("XDG_DATA_HOME");
    stamp += '|';
    stamp += qgetenv("XDG_DATA_DIRS");
    stamp += '|';
    appendStatStamp(stamp, home + "/.local/state/omarchy/defaults/editor");
    for (const QString &dir : QStandardPaths::standardLocations(QStandardPaths::GenericConfigLocation))
        appendStatStamp(stamp, dir + "/mimeapps.list");
    for (const QString &dir : QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation)) {
        appendStatStamp(stamp, dir + "/applications");
        appendStatStamp(stamp, dir + "/applications/mimeapps.list");
    }
    if (cache.stamp != stamp) {
        cache.stamp = stamp;
        cache.editorName.clear();
        cache.hasEditorName = false;
        cache.defaultNames.clear();
        cache.appsByMime.clear();
        cache.allApps.clear();
        cache.hasAllApps = false;
    }
    return cache;
}

// An app's name, except Omarchy's editor handler, which opens text files in
// the editor picked under Setup > Default > Editor: it's named after that
// editor (Visual Studio Code, Neovim), found as the app that runs it, rather
// than its own "Editor".
static QString appName(GAppInfo *app) {
    const QString own = QString::fromUtf8(g_app_info_get_name(app));
    if (qstrcmp(g_app_info_get_id(app), "omarchy-launch-editor.desktop") != 0)
        return own;
    AppCache &cache = appCache();
    if (!cache.hasEditorName) {
        QVariantList visible;
        GList *all = g_app_info_get_all();
        for (GList *l = all; l; l = l->next) {
            auto *info = G_APP_INFO(l->data);
            if (const char *executable = g_app_info_get_executable(info); executable && g_app_info_should_show(info))
                visible << QVariantMap{{"executable", QString::fromUtf8(executable)},
                                       {"name", QString::fromUtf8(g_app_info_get_name(info))}};
        }
        g_list_free_full(all, g_object_unref);
        cache.editorName = FileOps::editorAppName(visible);
        cache.hasEditorName = true;
    }
    return cache.editorName.isEmpty() ? own : cache.editorName;
}

// Default GAppInfo for `mime` (caller unrefs), or null.
static GAppInfo *defaultAppInfo(const QString &mime) {
    char *type = g_content_type_from_mime_type(mime.toUtf8().constData());
    if (!type)
        return nullptr;
    GAppInfo *app = g_app_info_get_default_for_type(type, FALSE);
    g_free(type);
    return app;
}

// Launches desktop app `appId` with `path`; returns empty on success (or
// `missing` if `appId` isn't found), or a sentence saying why launch failed.
static QString launchDesktopApp(const QString &path, const QString &appId, const QString &missing = {}) {
    GDesktopAppInfo *app = g_desktop_app_info_new(appId.toUtf8().constData());
    if (!app)
        return missing;
    GList *files = g_list_append(nullptr, g_file_new_for_path(QFile::encodeName(path).constData()));
    GError *error = nullptr;
    QString problem;
    if (!g_app_info_launch(G_APP_INFO(app), files, nullptr, &error))
        problem = FileOps::tr("Couldn't open %1 with %2: %3")
                      .arg(QFileInfo(path).fileName(), QString::fromUtf8(g_app_info_get_name(G_APP_INFO(app))),
                           QString::fromUtf8(error ? error->message : ""));
    if (error)
        g_error_free(error);
    g_list_free_full(files, g_object_unref);
    g_object_unref(app);
    if (problem.isEmpty())
        FolderModel::recordRecentAsync(path);
    return problem;
}

QString FileOps::defaultAppName(const QString &mime) {
    if (mime.isEmpty() || mime == "inode/directory" || mime == "inode/symlink")
        return {};
    AppCache &cache = appCache();
    if (const auto it = cache.defaultNames.constFind(mime); it != cache.defaultNames.cend())
        return *it;
    QString name;
    if (GAppInfo *app = defaultAppInfo(mime)) {
        name = appName(app);
        g_object_unref(app);
    }
    cache.defaultNames.insert(mime, name);
    return name;
}

QString FileOps::defaultAppFor(const QString &path) {
    const QString mime = mimeFor(path);
    if (mime == "inode/symlink")
        return {};
    GAppInfo *app = defaultAppInfo(mime);
    if (!app)
        return {};
    const QString id = QString::fromUtf8(g_app_info_get_id(app));
    g_object_unref(app);
    return id;
}

QString FileOps::openInDefaultApp(const QString &path) {
    if (const QString problem = linkProblem(path); !problem.isEmpty())
        return problem;
    // xdg-open asks only for the file's exact type, so a type with no
    // default of its own (Ruby, C++, shell scripts) opened nothing at all.
    const QString id = defaultAppFor(path);
    const QString missing = tr("No app is set up to open %1.").arg(QFileInfo(path).fileName());
    if (id.isEmpty())
        return missing;
    return launchDesktopApp(path, id, missing);
}

QVariantList FileOps::appsFor(const QString &path, const QString &knownMime) const {
    const QString mime = knownMime.isEmpty() ? mimeFor(path) : knownMime;
    if (mime.isEmpty() || mime == "inode/symlink")
        return {};
    AppCache &cache = appCache();
    if (const auto it = cache.appsByMime.constFind(mime); it != cache.appsByMime.cend())
        return *it;
    QVariantList apps;
    char *type = g_content_type_from_mime_type(mime.toUtf8().constData());
    if (!type)
        return apps;
    QString defaultId;
    if (GAppInfo *fallback = defaultAppInfo(mime)) {
        defaultId = QString::fromUtf8(g_app_info_get_id(fallback));
        g_object_unref(fallback);
    }
    GList *all = g_app_info_get_all_for_type(type);
    for (GList *l = all; l; l = l->next) {
        auto *info = G_APP_INFO(l->data);
        const QString id = QString::fromUtf8(g_app_info_get_id(info));
        // Hidden apps aren't offered, but the default is always listed,
        // even a hidden one (Omarchy's editor handler), so it can be named.
        if (!g_app_info_should_show(info) && id != defaultId)
            continue;
        const QVariantMap app{{"id", id}, {"name", appName(info)}, {"isDefault", id == defaultId}};
        if (id == defaultId)
            apps.prepend(app);
        else
            apps << app;
    }
    g_list_free_full(all, g_object_unref);
    g_free(type);
    // Named after Neovim, the editor handler and Neovim itself would be two
    // entries of one name: the handler, which follows the picked editor,
    // stands for both.
    apps = foldHandlerRepeats(apps);
    cache.appsByMime.insert(mime, apps);
    return apps;
}

QVariantList FileOps::allApps(const QString &path, const QString &knownMime) const {
    AppCache &cache = appCache();
    if (!cache.hasAllApps) {
        QVariantList apps;
        QSet<QString> ids;
        GList *all = g_app_info_get_all();
        for (GList *l = all; l; l = l->next) {
            auto *info = G_APP_INFO(l->data);
            // An app that takes a file or a URL: a calculator has nothing to do
            // with either. %u and %U are URIs to GIO, so an app that only names
            // those (a browser, say) is offered too. Hidden apps are left out:
            // they stand for another, like Omarchy's editor handler, which its
            // type's apps already name.
            if (!g_app_info_should_show(info))
                continue;
            if (!g_app_info_supports_files(info) && !g_app_info_supports_uris(info))
                continue;
            const QString id = QString::fromUtf8(g_app_info_get_id(info));
            // The same app is found in both /usr and ~/.local, and some ship
            // twice under one name.
            if (id.isEmpty() || ids.contains(id))
                continue;
            ids.insert(id);
            apps << QVariantMap{{"id", id}, {"name", appName(info)}};
        }
        g_list_free_full(all, g_object_unref);
        std::sort(apps.begin(), apps.end(), [](const QVariant &a, const QVariant &b) {
            return QString::localeAwareCompare(a.toMap().value("name").toString(), b.toMap().value("name").toString()) < 0;
        });
        cache.allApps = apps;
        cache.hasAllApps = true;
    }
    const QVariantList base = cache.allApps;
    if (path.isEmpty() && knownMime.isEmpty())
        return base;
    QVariantList combined = appsFor(path, knownMime);
    const qsizetype firstOther = (!combined.isEmpty() && combined.first().toMap().value("isDefault").toBool()) ? 1 : 0;
    std::sort(combined.begin() + firstOther, combined.end(), [](const QVariant &a, const QVariant &b) {
        return QString::localeAwareCompare(a.toMap().value("name").toString(), b.toMap().value("name").toString()) < 0;
    });
    QSet<QString> seen;
    seen.reserve(combined.size());
    for (const QVariant &app : combined)
        seen.insert(app.toMap().value("id").toString());
    for (const QVariant &app : base)
        if (!seen.contains(app.toMap().value("id").toString()))
            combined << app;
    return foldHandlerRepeats(std::move(combined));
}

void FileOps::openWith(const QString &path, const QString &appId) {
    if (const QString problem = linkProblem(path); !problem.isEmpty()) {
        emit failed(problem);
        return;
    }
    if (const QString problem = launchDesktopApp(path, appId); !problem.isEmpty())
        emit failed(problem);
}

void FileOps::setDefaultApp(const QString &path, const QString &appId) {
    GDesktopAppInfo *app = g_desktop_app_info_new(appId.toUtf8().constData());
    if (!app)
        return;
    // Set for the file's exact type, so a Ruby file's choice doesn't change
    // what every plain-text file opens with.
    const QString mime = mimeFor(path);
    char *type = g_content_type_from_mime_type(mime.toUtf8().constData());
    GError *error = nullptr;
    if (!type || !g_app_info_set_as_default_for_type(G_APP_INFO(app), type, &error))
        emit failed(tr("Couldn't make %1 the default app for %2: %3")
                        .arg(QString::fromUtf8(g_app_info_get_name(G_APP_INFO(app))), QMimeDatabase().mimeTypeForName(mime).comment(),
                             QString::fromUtf8(error ? error->message : "")));
    else
        ++s_appCacheEpoch;
    if (error)
        g_error_free(error);
    g_free(type);
    g_object_unref(app);
}

void FileOps::openTerminal(const QString &folder) {
    // xdg-terminal-exec starts the terminal Omarchy is set up with.
    if (!QProcess::startDetached("xdg-terminal-exec", {"--dir=" + folder}, folder))
        emit failed(tr("Couldn't start a terminal: xdg-terminal-exec isn't installed."));
}

QVariantMap FileOps::driveAt(const QString &root) const {
    for (const Disk &disk : Disks::instance()->list())
        if (disk.mounts.contains(root) && Disks::fit(disk, 0) == Disks::Fits)
            return {{"id", disk.identity}, {"title", Disks::title(disk)}, {"label", disk.label}};
    return {};
}

QVariantList FileOps::formatChoices() const {
    // Only what this machine can make; exFAT, the first, is the default.
    QVariantList choices;
    const auto disks = Disks::instance();
    for (const Disks::FileSystem &fs : Disks::fileSystems())
        if (disks->canFormat(QString::fromLatin1(fs.type)))
            choices << QVariantMap{{"type", QString::fromLatin1(fs.type)}, {"name", QString::fromLatin1(fs.name)},
                                   {"detail", QCoreApplication::translate("Disks", fs.detail)}, {"labelLimit", fs.labelLimit}};
    return choices;
}

void FileOps::format(const QString &id, const QString &label, const QString &type) {
    const QString name = label.trimmed();
    const Disks::FileSystem *fs = Disks::fileSystem(type);
    if (!fs) {
        emit failed(tr("Folio can't make that kind of drive."));
        return;
    }
    // Checked before anything's erased, as udisks only checks once it is:
    // ext4 counts a name in bytes, and FAT keeps plain ASCII without what
    // DOS kept for paths.
    if ((type == "ext4" ? name.toUtf8().size() : name.size()) > fs->labelLimit) {
        emit failed(tr("%1 keeps at most %2 characters of a drive's name.").arg(QString::fromLatin1(fs->name)).arg(fs->labelLimit));
        return;
    }
    const auto odd = std::find_if(name.begin(), name.end(), [](QChar c) {
        return c.unicode() < 32 || c.unicode() > 126 || QStringView(u"\"*/:<>?\\|").contains(c);
    });
    if (type == "vfat" && odd != name.end()) {
        emit failed(tr("FAT32 can't have %1 in a drive's name.").arg(*odd));
        return;
    }
    // Asked before anything's erased: without its mkfs, the drive would be
    // left with no partition at all.
    const auto disks = Disks::instance();
    if (!disks->canFormat(type)) {
        emit failed(tr("This computer can't make %1 drives.").arg(QString::fromLatin1(fs->name)));
        return;
    }
    if (!idle(Lane::Drive))
        return;
    const std::optional<Disk> disk = disks->diskWithId(id);
    if (!disk || Disks::fit(*disk, 0) != Disks::Fits) {
        emit failed(tr("That drive is gone."));
        return;
    }
    for (const QString &root : disk->mounts)
        emit releasing(root);
    const QString drive = Disks::name(*disk);
    inBackground(
        [drive](const Job &) { return tr("Formatting %1…").arg(drive); },
        [disks, disk = *disk, name, type](Job &job) { return disks->formatDisk(disk, type, name, job.cancelled); },
        [this, drive](const Disks::WorkResult &result, const Job &) {
            emit drivesChanged();
            if (!result.error.isEmpty())
                emit failed(tr("Couldn't format %1. %2").arg(drive, result.error));
            else if (!result.completed)
                emit notice(tr("Stopped before formatting %1. Nothing on it was erased.").arg(drive));
            else if (!result.afterError.isEmpty())
                emit failed(tr("Formatted %1, but couldn't mount it. %2").arg(drive, result.afterError));
            else
                emit notice(tr("Formatted %1.").arg(drive));
        },
        Lane::Drive);
}

bool FileOps::canBurn(const QString &path) const {
    const QFileInfo info(path);
    if (!info.isFile())
        return false;
    // Older MIME databases don't make an .iso a kind of raw disk image, so
    // each is asked for by name. Extension-only matching keeps context menus
    // from reading file bytes synchronously on the UI thread.
    const QMimeType type = QMimeDatabase().mimeTypeForFile(info, QMimeDatabase::MatchExtension);
    return type.inherits("application/x-cd-image") || type.inherits("application/x-raw-disk-image");
}

QVariantList FileOps::burnTargets(const QString &image) const {
    const qint64 size = QFileInfo(image).size();
    QVariantList targets;
    for (const Disk &disk : Disks::instance()->list()) {
        const Disks::Fit fit = Disks::fit(disk, size);
        if (fit == Disks::Unfit || Disks::holds(disk, image))
            continue;
        const QString title = Disks::title(disk);
        targets << QVariantMap{{"id", disk.identity},
                               {"title", title},
                               {"text", fit == Disks::Fits ? title : tr("%1 (too small)").arg(title)},
                               {"enabled", fit == Disks::Fits}};
    }
    return targets;
}

void FileOps::burn(const QString &image, const QString &id) {
    if (!idle(Lane::Drive))
        return;
    const QFileInfo info(image);
    const auto disks = Disks::instance();
    const std::optional<Disk> disk = disks->diskWithId(id);
    if (!disk || Disks::fit(*disk, info.size()) != Disks::Fits || Disks::holds(*disk, image)) {
        emit failed(tr("%1 can't be burned onto that drive.").arg(info.fileName()));
        return;
    }
    for (const QString &root : disk->mounts)
        emit releasing(root);
    const QString file = info.fileName();
    const QString drive = Disks::name(*disk);
    const qint64 size = info.size();
    inBackground(
        [file, drive, size](const Job &job) {
            return job.bytes > 0 ? tr("Burning %1 to %2: %3 of %4…").arg(file, drive, Disks::size(job.bytes), Disks::size(size))
                                 : tr("Burning %1 to %2…").arg(file, drive);
        },
        [disks, disk = *disk, image, size](Job &job) {
            job.totalBytes = size;
            return disks->burnImage(disk, image, job.cancelled, job.bytes);
        },
        [this, file, drive](const Disks::WorkResult &result, const Job &job) {
            emit drivesChanged();
            // Said on the desktop too when it ends while Folio's away, but not
            // when stopped, which was done here.
            const auto notify = [this](const QString &summary, const QString &body, bool urgent) {
                Notifications::instance()->send({summary, body, urgent}, this, [this] { emit activateRequested(); });
            };
            if (!result.error.isEmpty() && !job.cancelled)
                notify(tr("Couldn't burn %1 to %2").arg(file, drive), result.error, true);
            else if (!job.cancelled && !result.afterError.isEmpty())
                notify(tr("Burned %1").arg(file), tr("Couldn't eject %1. %2").arg(drive, result.afterError), false);
            else if (!job.cancelled)
                notify(tr("Burned %1").arg(file), tr("%1 is ejected and safe to remove.").arg(drive), false);
            if (!result.error.isEmpty())
                emit failed(tr("Couldn't burn %1 to %2. %3").arg(file, drive, result.error));
            else if (job.cancelled && job.bytes == 0)
                emit notice(tr("Stopped before burning %1. Nothing on %2 was erased.").arg(file, drive));
            else if (job.cancelled)
                emit notice(tr("Stopped burning. %1 now holds only part of %2.").arg(drive, file));
            else if (!result.afterError.isEmpty())
                emit failed(tr("Burned %1 to %2, but couldn't eject it. %3").arg(file, drive, result.afterError));
            else
                emit notice(tr("Burned %1 to %2. It's safe to remove now.").arg(file, drive));
        },
        Lane::Drive);
}

bool FileOps::idle(Lane lane) {
    if (m_busy.isEmpty() && !m_pending && canStart(lane)) {
        emit asked();
        return true;
    }
    emit failed(tr("Try again once the work under way is done."));
    return false;
}

void FileOps::setBusy(const QString &busy) {
    if (busy == m_busy)
        return;
    m_busy = busy;
    emit busyChanged();
}

void FileOps::setProgress(qreal progress) {
    if (progress == m_progress)
        return;
    m_progress = progress;
    emit progressChanged();
}
