#include "places.h"
#include "phonewebcam.h"
#include "disks.h"
#include "fileops.h"
#include "foldermodel.h"

#include <QCollator>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoopLocker>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUrl>
#include <QFileInfo>
#include <QGuiApplication>
#include <QScreen>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QtConcurrent>
#include <algorithm>
#include <memory>

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

namespace {

// Whether `path` is one of home's own folders, which only Home lists.
bool inHome(const QString &path, const QString &home) {
    return QFileInfo(path).absolutePath() == QDir::cleanPath(home);
}

// Home's own folders, all but the dot-hidden ones and those hidden from
// Home (as refreshPlaces lists them), are already under Home.
bool listedUnderHome(const QString &path, const QString &home, const QStringList &hidden) {
    const QString clean = QDir::cleanPath(home);
    const QFileInfo info(path);
    return path == clean || (inHome(path, home) && !info.isHidden() && !hidden.contains(info.fileName()));
}

// Home's folders read capitalized there, as the XDG ones are: go as Go,
// omarchy as Omarchy.
QString homeName(const QString &name) {
    return name.isEmpty() ? name : name.left(1).toUpper() + name.mid(1);
}

// Omarchy's own folder reads as the name it goes by.
QString displayName(const QString &name) {
    return name == "omarchy" ? QStringLiteral("Omarchy") : name;
}

FolioBookmark makeBookmark(const QString &uri, const QString &label) {
    const QUrl url(uri);
    if (!url.isValid() || url.scheme().isEmpty())
        return {};
    return {uri, url.isLocalFile() ? QDir::cleanPath(url.toLocalFile()) : QString(), label};
}

FolioBookmark parseBookmarkLine(const QString &line) {
    qsizetype start = 0;
    while (start < line.size() && line.at(start).isSpace())
        ++start;
    if (start == line.size())
        return {};
    const qsizetype space = line.indexOf(QLatin1Char(' '), start);
    const QString uri = (space < 0 ? line.mid(start) : line.mid(start, space - start)).trimmed();
    return makeBookmark(uri, space < 0 ? QString() : line.mid(space).trimmed());
}

// Reads Folio-owned bookmarks into sidebar pins. Remote addresses are
// retained for plugins, but only local folders can be shown as pins today.
QVariantList parseBookmarks(const QList<FolioBookmark> &bookmarks, const QString &home, const QStringList &hidden) {
    QVariantList pinned;
    QStringList seen;
    for (const FolioBookmark &entry : bookmarks) {
        if (entry.localPath.isEmpty())
            continue;
        // Home's visible folders are already under Home; Omarchy also seeds
        // a few of those as bookmarks for the file dialogs.
        if (listedUnderHome(entry.localPath, home, hidden) || seen.contains(entry.localPath)
            || !QFileInfo(entry.localPath).isDir())
            continue;
        seen << entry.localPath;
        const QString label = entry.label.trimmed();
        pinned << QVariantMap{{"name", label.isEmpty() ? displayName(QFileInfo(entry.localPath).fileName()) : label},
                              {"path", entry.localPath}, {"icon", "folder"}};
    }
    return pinned;
}

// Whether `device` is a real block device (not loop, zram, or a USB bus node).
bool isBlockDevice(const QString &device) {
    return device.startsWith("/dev/") && !device.startsWith("/dev/loop")
           && !device.startsWith("/dev/zram") && !device.startsWith("/dev/bus/");
}

// Whether a mount could be a physical drive to show in the sidebar: a real
// block device (not loop or zram), not a pseudo-filesystem, and not mounted
// where the system lives.
bool isPhysicalMount(const QString &root, const QString &device, const QString &type) {
    static const QStringList pseudo{"tmpfs", "devtmpfs", "squashfs", "overlay", "ramfs", "fuse.portal",
                                    "fuse.gvfsd-fuse", "efivarfs", "autofs"};
    return isBlockDevice(device) && !Disks::isSystemMount(root) && !pseudo.contains(type);
}

// Whether two device paths name the same block device (directly, or through
// symlinks such as /dev/mapper/luks-... -> /dev/dm-1).
bool sameDevice(const QString &a, const QString &b) {
    if (a.isEmpty() || b.isEmpty())
        return false;
    if (a == b)
        return true;
    const QString ca = QFileInfo(a).canonicalFilePath();
    const QString cb = QFileInfo(b).canonicalFilePath();
    return !ca.isEmpty() && !cb.isEmpty() && ca == cb;
}

// Whether a volume is mounted anywhere the system itself lives (or is the root
// device itself).
bool isSystemVolume(const Disk::Volume &volume, const QString &systemDevice) {
    if (!systemDevice.isEmpty() && sameDevice(volume.device, systemDevice))
        return true;
    return std::any_of(volume.mounts.begin(), volume.mounts.end(),
                       [](const QString &m) { return Disks::isSystemMount(QDir::cleanPath(m)); });
}

QString shortestMount(QStringList mounts) {
    if (mounts.isEmpty())
        return {};
    std::sort(mounts.begin(), mounts.end(), [](const QString &a, const QString &b) { return a.size() < b.size(); });
    return QDir::cleanPath(mounts.first());
}

// Distinguishes two filesystems that may reuse the same dm-N object path on
// the same disk (e.g. locking one LUKS partition and unlocking another).
QString volumeKeyFor(const Disk::Volume &volume) {
    if (volume.cryptoBacking.isEmpty() && volume.uuid.isEmpty())
        return {};
    return volume.cryptoBacking + '\n' + volume.uuid;
}

} // namespace

Places::Places(const QString &home, QObject *parent)
    : QObject(parent), m_home(home.isEmpty() ? QDir::homePath() : home), m_realHome(home.isEmpty()) {
    // Drives get plugged in and folders come and go: a gentle poll keeps
    // the sidebar honest without any background service.
    connect(&m_mounts, &QFutureWatcherBase::finished, this, &Places::mountsRead);
    m_poll.setInterval(15000);
    connect(&m_poll, &QTimer::timeout, this, &Places::refresh);
    if (m_realHome) {
        m_poll.start();
        // A phone plugged in (or let go of) shows up at once, not at the
        // next poll.
        auto *monitor = g_volume_monitor_get();
        m_volumeMonitor = monitor;
        for (const char *name : {"volume-added", "volume-removed", "volume-changed",
                                 "mount-added", "mount-removed", "mount-changed"})
            g_signal_connect(monitor, name, G_CALLBACK(&Places::gvfsChanged), this);
    }
    refresh();
}

Places::~Places() {
    for (const QString &stagingPath : m_afcStaging)
        removeAfcStaging(stagingPath);
    if (m_volumeMonitor) {
        auto *monitor = static_cast<GVolumeMonitor *>(m_volumeMonitor);
        g_signal_handlers_disconnect_by_data(monitor, this);
        g_object_unref(monitor);
    }
}

void Places::gvfsChanged(void *, void *, Places *self) {
    self->refreshDevices();
}

void Places::refresh() {
    // Told only when a list changed: each time it's told, the sidebar
    // makes all its rows again, and the poll mostly finds nothing new.
    const QVariantList places = m_places, pinned = m_pinned, views = m_views;
    refreshPlaces();
    refreshPinned();
    refreshDevices();
    if (m_places != places || m_pinned != pinned || m_views != views)
        emit changed();
}

QString Places::userDirectory(int location, const QString &fallback) const {
    if (m_realHome) {
        const QString path = QStandardPaths::writableLocation(QStandardPaths::StandardLocation(location));
        if (!path.isEmpty() && path != m_home)
            return path;
    }
    return m_home + "/" + fallback;
}

// The sidebar's Home section is every folder in home but the hidden ones,
// the way they appear in the home folder itself, so whatever someone keeps
// at the top of their home (Work, omarchy, Dropbox) is one click away
// without pinning it.
void Places::refreshPlaces() {
    QVariantList places;
    auto add = [&](const QString &name, const QString &path, const QString &icon) {
        places << QVariantMap{{"name", name}, {"path", path}, {"icon", icon}};
    };
    // The XDG folders keep their own glyphs, wherever user-dirs points.
    const QHash<QString, QString> icons{
        {userDirectory(QStandardPaths::DocumentsLocation, "Documents"), "documents"},
        {userDirectory(QStandardPaths::DownloadLocation, "Downloads"), "downloads"},
        {userDirectory(QStandardPaths::PicturesLocation, "Pictures"), "pictures"},
        {userDirectory(QStandardPaths::MusicLocation, "Music"), "music"},
        {userDirectory(QStandardPaths::MoviesLocation, "Videos"), "videos"},
    };

    QStringList names = QDir(m_home).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::NoSort);
    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(names.begin(), names.end(), [&](const QString &a, const QString &b) {
        const int cmp = collator.compare(a, b);
        return cmp != 0 ? cmp < 0 : a < b;
    });
    m_hidden = readHidden();
    names.removeIf([&](const QString &name) { return m_hidden.contains(name); });
    // Capitalize home folders unless two visible ones would share a label
    // (e.g. Work and work), in which case keep their exact names.
    QHash<QString, int> labelCounts;
    for (const QString &name : names)
        ++labelCounts[homeName(name)];
    for (const QString &name : names) {
        const QString path = m_home + "/" + name;
        const QString label = homeName(name);
        // Omarchy's own folder shows Omarchy's mark.
        add(labelCounts.value(label) > 1 ? name : label, path,
            icons.value(path, name == "omarchy" ? QStringLiteral(":/omarchy.svg") : QStringLiteral("folder")));
    }

    m_places = places;

    // Views: lists that aren't a folder of their own. The sidebar names
    // them, so a language switch renames them at once.
    m_views = {QVariantMap{{"path", FolderModel::recentPath()}, {"icon", "recent"}},
               QVariantMap{{"path", QDir::cleanPath(FileOps::homeTrash() + "/files")}, {"icon", "trash"}}};
}

QString Places::configPath() const {
    // Tests use a temporary home, whose settings live inside it.
    return m_realHome ? QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
                      : m_home + "/.config";
}

QString Places::bookmarksPath() const {
    return configPath() + "/folio/bookmarks.json";
}

QString Places::legacyBookmarksPath() const {
    return configPath() + "/gtk-3.0/bookmarks";
}

QString Places::hiddenPath() const {
    return configPath() + "/folio/hidden-in-home";
}

// A JSON array of names, so a name with any character in it (a newline
// even) is kept whole.
QStringList Places::readHidden() const {
    QFile file(hiddenPath());
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QStringList names;
    for (const QJsonValue &name : QJsonDocument::fromJson(file.readAll()).array())
        if (!name.toString().isEmpty())
            names << name.toString();
    return names;
}

bool Places::writeHidden(const QStringList &names) {
    QDir().mkpath(QFileInfo(hiddenPath()).absolutePath());
    QSaveFile file(hiddenPath());
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.write(QJsonDocument(QJsonArray::fromStringList(names)).toJson());
    return file.commit();
}

bool Places::hiddenFromHome(const QString &path) const {
    const QString clean = QDir::cleanPath(path);
    return inHome(clean, m_home) && m_hidden.contains(QFileInfo(clean).fileName());
}

void Places::hideFromHome(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    if (!inHome(clean, m_home) || hiddenFromHome(clean))
        return;
    QStringList names = readHidden();
    names << QFileInfo(clean).fileName();
    if (!writeHidden(names)) {
        emit failed(tr("Couldn't save the hidden folders to %1.").arg(hiddenPath()));
        return;
    }
    refreshPlaces();
    refreshPinned();
    emit changed();
}

void Places::showInHome(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    QStringList names = readHidden();
    if (!inHome(clean, m_home) || names.removeAll(QFileInfo(clean).fileName()) == 0)
        return;
    if (!writeHidden(names)) {
        emit failed(tr("Couldn't save the hidden folders to %1.").arg(hiddenPath()));
        return;
    }
    refreshPlaces();
    refreshPinned();
    emit changed();
}

void Places::renamed(const QString &from, const QString &to) {
    const QString before = QDir::cleanPath(from), after = QDir::cleanPath(to);
    if (hiddenFromHome(before)) {
        QStringList names = readHidden();
        names.removeAll(QFileInfo(before).fileName());
        if (inHome(after, m_home))
            names << QFileInfo(after).fileName();
        if (!writeHidden(names))
            emit failed(tr("Couldn't save the hidden folders to %1.").arg(hiddenPath()));
    }
    // A pin (at the renamed folder or under it) keeps its label, and only its
    // path changes. Skip regular file renames so a file reusing a removed
    // folder's name never rewrites saved bookmarks under that old path.
    if (!before.isEmpty() && !after.isEmpty() && before != after && QFileInfo(after).isDir()) {
        const QString beforePrefix = before.endsWith('/') ? before : before + '/';
        const QString afterPrefix = after.endsWith('/') ? after : after + '/';
        bool readable = false;
        QList<FolioBookmark> bookmarks = readBookmarks(&readable);
        if (!readable) {
            const auto affected = [&](const QVariant &pin) {
                const QString path = pin.toMap().value("path").toString();
                return path == before || path.startsWith(beforePrefix);
            };
            if (std::any_of(m_pinned.cbegin(), m_pinned.cend(), affected))
                emit failed(tr("Couldn't save the pin to %1.").arg(bookmarksPath()));
        } else {
            bool moved = false;
            for (FolioBookmark &entry : bookmarks) {
                if (entry.localPath.isEmpty())
                    continue;
                QString updated;
                if (entry.localPath == before)
                    updated = after;
                else if (entry.localPath.startsWith(beforePrefix))
                    updated = afterPrefix + entry.localPath.mid(beforePrefix.size());
                else
                    continue;
                entry.uri = QString::fromUtf8(QUrl::fromLocalFile(updated).toEncoded());
                entry.localPath = updated;
                moved = true;
            }
            if (moved && !writeBookmarks(bookmarks))
                emit failed(tr("Couldn't save the pin to %1.").arg(bookmarksPath()));
        }
    }
    refreshPlaces();
    refreshPinned();
    emit changed();
}

QList<FolioBookmark> Places::readBookmarks(bool *ok, bool *fromLegacy) const {
    if (ok)
        *ok = true;
    if (fromLegacy)
        *fromLegacy = false;
    QFile file(bookmarksPath());
    if (!file.exists()) {
        QFile legacy(legacyBookmarksPath());
        if (!legacy.exists())
            return {};
        if (!legacy.open(QIODevice::ReadOnly)) {
            if (ok)
                *ok = false;
            return {};
        }
        if (fromLegacy)
            *fromLegacy = true;
        QList<FolioBookmark> imported;
        const QStringList lines = QString::fromUtf8(legacy.readAll()).split('\n');
        for (const QString &line : lines) {
            const FolioBookmark entry = parseBookmarkLine(line);
            if (!entry.uri.isEmpty())
                imported << entry;
        }
        return imported;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        if (ok)
            *ok = false;
        return {};
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isArray()) {
        if (ok)
            *ok = false;
        return {};
    }
    QList<FolioBookmark> bookmarks;
    for (const QJsonValue &value : document.array()) {
        if (!value.isObject()) {
            if (ok)
                *ok = false;
            return {};
        }
        const QJsonObject object = value.toObject();
        const QJsonValue labelValue = object.value(QStringLiteral("label"));
        if (!labelValue.isUndefined() && !labelValue.isNull() && !labelValue.isString()) {
            if (ok)
                *ok = false;
            return {};
        }
        const FolioBookmark entry = makeBookmark(object.value(QStringLiteral("uri")).toString(), labelValue.toString());
        if (entry.uri.isEmpty()) {
            if (ok)
                *ok = false;
            return {};
        }
        bookmarks << entry;
    }
    return bookmarks;
}

bool Places::writeBookmarks(const QList<FolioBookmark> &bookmarks) {
    QDir().mkpath(QFileInfo(bookmarksPath()).absolutePath());
    QSaveFile file(bookmarksPath());
    if (!file.open(QIODevice::WriteOnly))
        return false;
    QJsonArray array;
    for (const FolioBookmark &bookmark : bookmarks)
        array << QJsonObject{{QStringLiteral("uri"), bookmark.uri}, {QStringLiteral("label"), bookmark.label}};
    file.write(QJsonDocument(array).toJson(QJsonDocument::Indented));
    return file.commit();
}

void Places::refreshPinned() {
    bool readable = false, imported = false;
    QList<FolioBookmark> bookmarks = readBookmarks(&readable, &imported);
    if (!readable)
        return;
    // The first successful write adopts existing legacy GTK bookmarks without
    // changing the source. Keep all valid URI entries, including remote ones
    // used by shell plugins.
    if (imported) {
        if (QFileInfo::exists(bookmarksPath())) {
            bookmarks = readBookmarks(&readable);
            if (!readable)
                return;
        } else if (!writeBookmarks(bookmarks)) {
            if (!m_bookmarkImportFailureReported) {
                m_bookmarkImportFailureReported = true;
                const QString path = bookmarksPath();
                QTimer::singleShot(0, this, [this, path] {
                    emit failed(tr("Couldn't import pins to %1.").arg(path));
                });
            }
            return;
        }
        m_bookmarkImportFailureReported = false;
    }
    m_pinned = parseBookmarks(bookmarks, m_home, m_hidden);
}

bool Places::isPinned(const QString &path) const {
    const QString clean = QDir::cleanPath(path);
    for (const QVariant &p : m_pinned)
        if (p.toMap().value("path").toString() == clean)
            return true;
    return false;
}

QString Places::pin(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    const QFileInfo info(clean);
    if (!info.isDir())
        return tr("Only folders can be pinned.");
    if (listedUnderHome(clean, m_home, m_hidden))
        return tr("%1 is already under Home.").arg(displayName(info.fileName()));
    if (isPinned(clean))
        return {};
    bool readable = false;
    QList<FolioBookmark> bookmarks = readBookmarks(&readable);
    if (!readable)
        return tr("Couldn't save the pin to %1.").arg(bookmarksPath());
    bookmarks << FolioBookmark{QString::fromUtf8(QUrl::fromLocalFile(clean).toEncoded()), clean, {}};
    if (!writeBookmarks(bookmarks))
        return tr("Couldn't save the pin to %1.").arg(bookmarksPath());
    refreshPinned();
    emit changed();
    return {};
}

void Places::unpin(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    bool readable = false;
    QList<FolioBookmark> bookmarks = readBookmarks(&readable);
    if (!readable) {
        emit failed(tr("Couldn't save the pin to %1.").arg(bookmarksPath()));
        return;
    }
    const int before = bookmarks.size();
    bookmarks.erase(std::remove_if(bookmarks.begin(), bookmarks.end(), [&](const FolioBookmark &entry) {
        return !entry.localPath.isEmpty() && entry.localPath == clean;
    }), bookmarks.end());
    if (bookmarks.size() == before)
        return;
    if (!writeBookmarks(bookmarks)) {
        emit failed(tr("Couldn't save the pin to %1.").arg(bookmarksPath()));
        return;
    }
    refreshPinned();
    emit changed();
}

bool Places::movePin(const QString &path, const QString &destination) {
    const QString fromPath = QDir::cleanPath(path);
    const QString toPath = QDir::cleanPath(destination);
    auto isPin = [&](const QString &candidate) {
        return !candidate.isEmpty() && !listedUnderHome(candidate, m_home, m_hidden)
               && QFileInfo(candidate).isDir();
    };
    if (fromPath == toPath || !isPin(fromPath) || !isPin(toPath))
        return false;

    bool readable = false;
    const QList<FolioBookmark> bookmarks = readBookmarks(&readable);
    if (!readable) {
        emit failed(tr("Couldn't save the pin order to %1.").arg(bookmarksPath()));
        return false;
    }
    QList<FolioBookmark> moved, kept;
    qsizetype fromFirst = -1, toFirst = -1, toInKept = -1;
    for (qsizetype i = 0; i < bookmarks.size(); ++i) {
        const QString &localPath = bookmarks[i].localPath;
        if (localPath == fromPath) {
            if (fromFirst < 0)
                fromFirst = i;
            moved << bookmarks[i];
        } else {
            if (localPath == toPath && toFirst < 0) {
                toFirst = i;
                toInKept = kept.size();
            }
            kept << bookmarks[i];
        }
    }
    if (fromFirst < 0 || toFirst < 0)
        return false;

    // Keep duplicate bookmarks for the moved pin together and place them
    // right before or after the destination's first entry, leaving untouched
    // bookmarks where they are.
    const qsizetype insertAt = fromFirst < toFirst ? toInKept + 1 : toInKept;
    QList<FolioBookmark> reordered;
    reordered.reserve(bookmarks.size());
    for (qsizetype i = 0; i < insertAt; ++i)
        reordered << kept[i];
    reordered << moved;
    for (qsizetype i = insertAt; i < kept.size(); ++i)
        reordered << kept[i];

    if (!writeBookmarks(reordered)) {
        emit failed(tr("Couldn't save the pin order to %1.").arg(bookmarksPath()));
        return false;
    }
    refreshPinned();
    emit changed();
    return true;
}

QVariantList Places::physicalDrives(const QList<Mount> &mounts) {
    QVariantList drives;
    QStringList seenDevices;
    auto hasDevice = [&](const QString &device) {
        return std::any_of(seenDevices.begin(), seenDevices.end(),
                           [&](const QString &d) { return sameDevice(d, device); });
    };
    for (const Mount &m : mounts) {
        if (m.root.isEmpty())
            continue;
        // Keep each mounted partition as a sidebar row. One UDisks drive
        // may have several mounted partitions; repeated mount points for
        // the same partition still collapse to one row.
        if (!isPhysicalMount(m.root, m.device, m.type) || hasDevice(m.device))
            continue;
        seenDevices << m.device;
        const QString name = m.label.isEmpty() ? QFileInfo(m.root).fileName() : m.label;
        // UDisks powers down a removable drive when possible, or ejects its
        // media. Otherwise it can still unmount its filesystems.
        const QString release = m.canEject ? "eject" : m.canUnmount ? "unmount" : "";
        drives << QVariantMap{{"name", name.isEmpty() ? m.root : name}, {"path", m.root}, {"icon", "drive"},
                              {"release", release}, {"free", m.free}, {"identity", m.identity},
                              {"disk", m.disk}, {"filesystem", m.filesystem}, {"volumeKey", m.volumeKey},
                              {"mounts", m.mounts}, {"device", m.device}, {"total", m.total},
                              {"readOnly", m.readOnly}, {"type", m.type},
                              {"diskName", m.diskName}, {"diskSize", m.diskSize}};
    }
    // Unmounted filesystems follow the mounted ones, deduplicated against
    // already-mounted partitions so a drive never appears twice during
    // mount/unmount transitions.
    QSet<QString> seenVolumes;
    for (const Mount &m : mounts) {
        if (!m.root.isEmpty() || m.filesystem.isEmpty() || !isBlockDevice(m.device)
            || hasDevice(m.device) || seenVolumes.contains(m.filesystem))
            continue;
        seenDevices << m.device;
        seenVolumes.insert(m.filesystem);
        const QString name = m.label.isEmpty() ? QFileInfo(m.device).fileName() : m.label;
        drives << QVariantMap{{"name", name}, {"path", QString()}, {"icon", "drive"}, {"release", QString()},
                              {"free", qint64(-1)}, {"identity", m.identity}, {"disk", m.disk},
                              {"volume", m.filesystem}, {"volumeKey", m.volumeKey},
                              {"device", m.device}, {"total", m.total}, {"type", m.type},
                              {"diskName", m.diskName}, {"diskSize", m.diskSize}};
    }
    return drives;
}

bool Places::isGvfsDeviceUri(const QString &uri) {
    const QString scheme = QUrl(uri).scheme();
    return scheme == "mtp" || scheme == "afc" || scheme == "gphoto2";
}

QString Places::appleDeviceKey(const QString &uri) {
    const QUrl url(uri);
    QString device;
    if (url.scheme() == "afc") {
        device = url.host();
    } else if (url.scheme() == "gphoto2"
               && url.host().contains(QStringLiteral("apple"), Qt::CaseInsensitive)) {
        // gphoto2 names an Apple device for its maker, model and UDID:
        // Apple_Inc._iPad_0000811200160986342BC01E.
        device = url.host().section(QLatin1Char('_'), -1);
    } else {
        return {};
    }
    QString key;
    for (const QChar character : device)
        if (character.isLetterOrNumber())
            key += character.toLower();
    // A UDID is hex, 24 digits on newer devices, 40 on older ones;
    // anything shorter or non-hex is some other device's serial.
    const bool hex = std::all_of(key.begin(), key.end(), [](const QChar character) {
        return character.isDigit() || (character >= 'a' && character <= 'f');
    });
    return key.size() >= 16 && hex ? key : QString();
}

QString Places::gvfsGlyph(const QString &uri, const QStringList &icons) {
    const bool phoneIcon = std::any_of(icons.begin(), icons.end(), [](const QString &icon) {
        return icon.startsWith("phone");
    });
    // An iPhone or iPad on its own (locked, so no AFC yet) is still a
    // phone, not a camera.
    return QUrl(uri).scheme() == "gphoto2" && !phoneIcon && appleDeviceKey(uri).isEmpty()
               ? QStringLiteral("camera")
               : QStringLiteral("phone");
}

QString Places::androidSerial(const QString &uri) {
    if (!uri.startsWith(QStringLiteral("mtp://")))
        return {};
    // From the URI as written, not QUrl's host: QUrl lowercases it,
    // and adb's serial is case-sensitive (RQCXA08VBFB).
    const QString host = uri.mid(6).section(QLatin1Char('/'), 0, 0);
    const QString serial = host.section(QLatin1Char('_'), -1);
    // A serial is one word of letters and digits, with a digit in
    // it; a host ending in anything else (a model name, say) isn't
    // carrying one.
    const bool plausible = serial.size() >= 6
        && std::all_of(serial.begin(), serial.end(),
                       [](const QChar character) { return character.isLetterOrNumber(); })
        && std::any_of(serial.begin(), serial.end(),
                       [](const QChar character) { return character.isDigit(); });
    return plausible ? serial : QString();
}

QStringList Places::scrcpyArguments(const QString &serial, const QString &name,
                                    bool screenOff, QSize window) {
    QStringList arguments;
    if (!serial.isEmpty())
        arguments << QStringLiteral("--serial") << serial;
    if (!name.isEmpty())
        arguments << QStringLiteral("--window-title") << name;
    if (window.isValid()) {
        arguments << QStringLiteral("--window-width") << QString::number(window.width())
                  << QStringLiteral("--window-height") << QString::number(window.height());
    }
    if (screenOff)
        arguments << QStringLiteral("--turn-screen-off");
    return arguments;
}

QSize Places::parseWmSize(const QString &output) {
    QSize physical, override;
    for (const QString &line : output.split(QLatin1Char('\n'))) {
        const QString size = line.section(QLatin1Char(':'), 1).trimmed();
        const QStringList parts = size.split(QLatin1Char('x'));
        if (parts.size() != 2)
            continue;
        const QSize parsed(parts.at(0).toInt(), parts.at(1).toInt());
        if (!parsed.isValid())
            continue;
        if (line.startsWith(QStringLiteral("Override size")))
            override = parsed;
        else if (line.startsWith(QStringLiteral("Physical size")))
            physical = parsed;
    }
    return override.isValid() ? override : physical;
}

QSize Places::scrcpyWindowSize(QSize device, QSize screen) {
    if (!device.isValid() || !screen.isValid())
        return {};
    // 90% of the screen at most, the phone's shape exactly: on an
    // ultrawide a portrait phone is height-bound, a landscape one
    // width-bound.
    const QSize room(screen.width() * 9 / 10, screen.height() * 9 / 10);
    QSize window = device;
    window.scale(room, Qt::KeepAspectRatio);
    return window.isValid() ? window : QSize();
}

QString Places::rowSerial(const QVariantMap &row) {
    const QString wireless = row.value("adbSerial").toString();
    return wireless.isEmpty() ? androidSerial(row.value("uri").toString()) : wireless;
}

QList<Places::PhoneCamera> Places::parseListCameras(const QString &output) {
    // "    --camera-id=0    (back, 4080x3060, fps={15, 24, 30, 60}, …)"
    static const QRegularExpression line(
        QStringLiteral(R"(--camera-id=(\S+)\s+\((\w+),\s*(\d+)x(\d+),\s*fps=\{([^}]*)\})"));
    QList<PhoneCamera> cameras;
    for (auto match = line.globalMatch(output); match.hasNext();) {
        const QRegularExpressionMatch found = match.next();
        PhoneCamera camera;
        camera.id = found.captured(1);
        camera.facing = found.captured(2);
        camera.size = QSize(found.captured(3).toInt(), found.captured(4).toInt());
        for (const QString &rate : found.captured(5).split(QLatin1Char(','))) {
            bool ok = false;
            const int fps = rate.trimmed().toInt(&ok);
            if (ok)
                camera.fps << fps;
        }
        cameras << camera;
    }
    return cameras;
}

QList<Places::AdbWireless> Places::parseAdbDevices(const QString &output) {
    QList<AdbWireless> phones;
    for (const QString &line : output.split(QLatin1Char('\n'))) {
        const QStringList fields = line.simplified().split(QLatin1Char(' '));
        // "192.168.1.64:37123 device product:… model:SM_S928B …":
        // a wireless endpoint is an ip:port serial in state device.
        // USB serials and unauthorized/offline phones are not rows.
        if (fields.size() < 2 || fields.at(1) != QStringLiteral("device"))
            continue;
        const QString endpoint = fields.first();
        const QString host = endpoint.section(QLatin1Char(':'), 0, -2);
        bool portOk = false;
        endpoint.section(QLatin1Char(':'), -1).toInt(&portOk);
        if (!portOk || host.count(QLatin1Char('.')) != 3)
            continue;
        AdbWireless phone;
        phone.endpoint = endpoint;
        for (const QString &field : fields)
            if (field.startsWith(QStringLiteral("model:")))
                phone.model = field.mid(6).replace(QLatin1Char('_'), QLatin1Char(' '));
        phones << phone;
    }
    return phones;
}

QStringList Places::parseAdbMdns(const QString &output) {
    QStringList endpoints;
    for (const QString &line : output.split(QLatin1Char('\n'))) {
        // "adb-RQCXA08VBFB-… _adb-tls-connect._tcp 192.168.1.64:37123"
        // Pairing services (_adb-tls-pairing._tcp) can't be connected
        // to without the code on the phone, so they don't count.
        if (!line.contains(QStringLiteral("_adb-tls-connect._tcp")))
            continue;
        const QString endpoint = line.simplified().section(QLatin1Char(' '), -1);
        if (endpoint.contains(QLatin1Char(':')) && !endpoints.contains(endpoint))
            endpoints << endpoint;
    }
    return endpoints;
}

QStringList Places::parseAdbPairing(const QString &output) {
    QStringList endpoints;
    for (const QString &line : output.split(QLatin1Char('\n'))) {
        if (!line.contains(QStringLiteral("_adb-tls-pairing._tcp")))
            continue;
        const QString endpoint = line.simplified().section(QLatin1Char(' '), -1);
        if (endpoint.contains(QLatin1Char(':')) && !endpoints.contains(endpoint))
            endpoints << endpoint;
    }
    return endpoints;
}

QString Places::adbMountPoint(const QString &runtimeDir, const QString &endpoint) {
    QString safe;
    for (const QChar character : endpoint)
        safe += character.isLetterOrNumber() || character == QLatin1Char('.')
                        || character == QLatin1Char('-')
                    ? character
                    : QLatin1Char('-');
    const QString base = runtimeDir.isEmpty() ? QDir::tempPath() : runtimeDir;
    return base + QStringLiteral("/folio/adb/") + safe;
}

QStringList Places::adbfsArguments(const QString &mountPoint) {
    // The primary storage as the root, not the whole device tree:
    // /storage/self/primary is where the person's files live.
    return {mountPoint, QStringLiteral("-o"), QStringLiteral("modules=subdir"),
            QStringLiteral("-o"), QStringLiteral("subdir=/storage/self/primary")};
}

QVariantList Places::adbWirelessDevices(const QList<AdbWireless> &phones,
                                        const QSet<QString> &usbSerials,
                                        const QString &runtimeDir,
                                        const QSet<QString> &mountedEndpoints) {
    QVariantList mounted, unmounted;
    for (const AdbWireless &phone : phones) {
        // The same phone on the cable is already a row, over the
        // better transport; wireless is for when the cable isn't.
        if (!phone.serial.isEmpty() && usbSerials.contains(phone.serial))
            continue;
        const QString identity = QStringLiteral("adb-wireless://") + phone.endpoint;
        const bool isMounted = mountedEndpoints.contains(phone.endpoint);
        const QString point = adbMountPoint(runtimeDir, phone.endpoint);
        QVariantMap row{{"name", phone.model.isEmpty()
                                     ? tr("Android (WiFi)")
                                     : tr("%1 (WiFi)").arg(phone.model)},
                        {"path", isMounted ? point : QString()},
                        {"icon", QStringLiteral("phone")},
                        {"release", isMounted ? QStringLiteral("unmount") : QString()},
                        {"free", qint64(-1)},
                        {"identity", identity},
                        {"uri", identity},
                        {"adbSerial", phone.endpoint},
                        {"disk", QString()},
                        {"filesystem", QString()},
                        {"volumeKey", QString()}};
        if (isMounted) {
            row.insert("mounts", QStringList{point});
            mounted << row;
        } else {
            row.insert("volume", identity);
            unmounted << row;
        }
    }
    return mounted + unmounted;
}

QString Places::afcDeviceName(const QString &name) {
    QString device = name;
    // GVfs names the documents volume for what it holds, in English
    // whatever the locale: "Documents on iPad".
    if (device.startsWith(QStringLiteral("Documents on ")))
        device.remove(0, QStringLiteral("Documents on ").size());
    if (device.endsWith(QStringLiteral(" (Documents)")))
        device.chop(QStringLiteral(" (Documents)").size());
    return device.isEmpty() ? name : device;
}

QString Places::afcStagingPath(const QString &runtimeDir, const QString &uri) {
    if (runtimeDir.isEmpty())
        return {};
    QString device = QUrl(uri).host();
    for (QChar &character : device)
        if (!character.isLetterOrNumber() && character != '-' && character != '_'
            && character != '.')
            character = '-';
    if (device.isEmpty() || device == "." || device == "..")
        device = QStringLiteral("device");
    return runtimeDir + "/folio/devices/" + device;
}

QList<QPair<QString, QString>> Places::afcStagingLinks(const QString &mediaPath,
                                                        const QString &appsPath) {
    QList<QPair<QString, QString>> links;
    if (!mediaPath.isEmpty())
        links << qMakePair(tr("Media"), mediaPath);
    if (!appsPath.isEmpty())
        links << qMakePair(tr("Apps"), appsPath);
    return links;
}

QVariantList Places::gvfsDevices(const QList<GvfsVolume> &volumes, const QString &runtimeDir) {
    QVariantList mounted, unmounted;
    QSet<QString> seen;
    QList<GvfsVolume> devices;
    for (const GvfsVolume &volume : volumes) {
        if (!isGvfsDeviceUri(volume.uri) || seen.contains(volume.uri))
            continue;
        seen.insert(volume.uri);
        devices << volume;
    }
    // Apple devices GVfs knows over AFC: their gphoto2 camera volume
    // is the same iPad, not a second row.
    QSet<QString> appleDevices;
    for (const GvfsVolume &volume : devices)
        if (QUrl(volume.uri).scheme() == "afc")
            appleDevices.insert(appleDeviceKey(volume.uri));
    appleDevices.remove(QString());
    QSet<QString> grouped;
    for (const GvfsVolume &volume : devices) {
        const QUrl url(volume.uri);
        if (url.scheme() == "gphoto2" && appleDevices.contains(appleDeviceKey(volume.uri)))
            continue;
        if (url.scheme() != "afc") {
            const bool isMounted = !volume.path.isEmpty();
            const QString name = volume.name.isEmpty() ? url.host() : volume.name;
            QVariantMap row{{"name", name},
                            {"path", volume.path},
                            {"icon", gvfsGlyph(volume.uri, volume.icons)},
                            {"release", isMounted ? (volume.canEject ? "eject"
                                                      : volume.canUnmount ? "unmount" : "")
                                                  : ""},
                            {"free", qint64(-1)},
                            {"identity", volume.uri},
                            {"uri", volume.uri},
                            {"disk", QString()},
                            {"filesystem", QString()},
                            {"volumeKey", QString()}};
            if (isMounted) {
                row.insert("mounts", QStringList{volume.path});
                mounted << row;
            } else {
                row.insert("volume", volume.uri);
                unmounted << row;
            }
            continue;
        }
        // One row per Apple device: its app documents (AFC port 3),
        // its media (AFC, or the same device as a gphoto2 camera when
        // GVfs offers no AFC media volume) are the same iPad, opened
        // through a staging folder with Media and Apps links.
        const QString deviceKey = url.host().toLower();
        if (grouped.contains(deviceKey))
            continue;
        grouped.insert(deviceKey);
        const GvfsVolume *media = nullptr;
        const GvfsVolume *apps = nullptr;
        const GvfsVolume *camera = nullptr;
        for (const GvfsVolume &candidate : devices) {
            const QUrl candidateUrl(candidate.uri);
            if (candidateUrl.scheme() == "gphoto2"
                && appleDeviceKey(candidate.uri) == appleDeviceKey(volume.uri))
                camera = &candidate;
            if (candidateUrl.scheme() != "afc" || candidateUrl.host().toLower() != deviceKey)
                continue;
            if (candidateUrl.port() == 3)
                apps = &candidate;
            else
                media = &candidate;
        }
        const QString identity = "afc://" + url.host() + "/";
        QString name = media && !media->name.isEmpty() ? media->name
                       : apps                          ? afcDeviceName(apps->name)
                                                       : url.host();
        if (name.isEmpty())
            name = url.host();
        const QString cameraPath = camera ? camera->path : QString();
        // Media is the AFC media mount, or the camera mount standing
        // in for it: photos live behind gphoto2 either way.
        const QString mediaPath = media && !media->path.isEmpty() ? media->path : cameraPath;
        const QString appsPath = apps ? apps->path : QString();
        const bool anyMounted = !mediaPath.isEmpty() || !appsPath.isEmpty();
        const bool allMounted = (!media || !media->path.isEmpty())
                                && (!apps || !appsPath.isEmpty())
                                && (!camera || !cameraPath.isEmpty());
        const bool canUnmount = (media && !media->path.isEmpty() && media->canUnmount)
                                || (apps && !appsPath.isEmpty() && apps->canUnmount)
                                || (camera && !cameraPath.isEmpty() && camera->canUnmount);
        const bool canEject = (media && !media->path.isEmpty() && media->canEject)
                              || (apps && !appsPath.isEmpty() && apps->canEject)
                              || (camera && !cameraPath.isEmpty() && camera->canEject);
        const QString stagingPath = afcStagingPath(runtimeDir, identity);
        QVariantMap row{{"name", name},
                        {"path", anyMounted ? (stagingPath.isEmpty()
                                                   ? (mediaPath.isEmpty() ? appsPath : mediaPath)
                                                   : stagingPath)
                                            : QString()},
                        {"icon", QStringLiteral("phone")},
                        {"release", anyMounted ? (canUnmount ? "unmount" : canEject ? "eject" : "")
                                               : ""},
                        {"free", qint64(-1)},
                        {"identity", identity},
                        {"disk", QString()},
                        {"filesystem", QString()},
                        {"volumeKey", QString()},
                        {"mediaUri", media ? media->uri : QString()},
                        {"appsUri", apps ? apps->uri : QString()},
                        {"cameraUri", camera ? camera->uri : QString()},
                        {"mediaPath", mediaPath},
                        {"appsPath", appsPath},
                        {"cameraPath", cameraPath}};
        QStringList mounts;
        if (media && !media->path.isEmpty())
            mounts << media->path;
        if (!appsPath.isEmpty())
            mounts << appsPath;
        if (!cameraPath.isEmpty() && !mounts.contains(cameraPath))
            mounts << cameraPath;
        if (anyMounted)
            row.insert("mounts", mounts);
        // Kept while a mount is missing, so clicking the row completes
        // the pair instead of opening half a device.
        if (!allMounted)
            row.insert("volume", identity);
        (anyMounted ? mounted : unmounted) << row;
    }
    return mounted + unmounted;
}

QString Places::deviceInfoKind(const QVariantMap &row) {
    if (row.contains("mediaUri") || row.contains("appsUri")
        || row.value("identity").toString().startsWith("afc://"))
        return QStringLiteral("afc");
    if (isGvfsDeviceUri(row.value("uri").toString())
        || isGvfsDeviceUri(row.value("identity").toString()))
        return QStringLiteral("gvfs");
    return QStringLiteral("physical");
}

double Places::usedFraction(qint64 total, qint64 free) {
    if (total <= 0 || free < 0)
        return -1;
    return std::clamp(double(total - free) / double(total), 0.0, 1.0);
}

QVariantMap Places::partitionInfo(const QString &name, qint64 total, qint64 free,
                                  const QString &note, qint64 diskSize) {
    // shareFraction is the partition's slice of its whole disk, the
    // donut an unmounted partition can still draw when its free
    // space is unknown.
    const double share = total > 0 && diskSize > 0
                             ? std::clamp(double(total) / double(diskSize), 0.0, 1.0)
                             : -1;
    return {{"name", name}, {"total", total}, {"free", free}, {"note", note},
            {"usedFraction", usedFraction(total, free)}, {"shareFraction", share}};
}

int Places::apfsDataVolume(const QString &apfsutilOutput) {
    int volume = -1;
    int data = -1;
    for (const QString &line : apfsutilOutput.split(QLatin1Char('\n'))) {
        const QString trimmed = line.trimmed();
        if (trimmed.startsWith(QStringLiteral("Volume "))) {
            bool ok = false;
            const int index = trimmed.mid(7).split(QLatin1Char(' ')).first().toInt(&ok);
            volume = ok ? index : -1;
        } else if (volume >= 0 && data < 0
                   && (trimmed == QStringLiteral("Role:               Data")
                       || trimmed.startsWith(QStringLiteral("Role:"))
                              && trimmed.endsWith(QStringLiteral("Data"))
                       || trimmed.startsWith(QStringLiteral("Name:"))
                              && trimmed.endsWith(QStringLiteral("- Data"))))
            data = volume;
    }
    return data;
}

QString Places::apfsMountPoint(const QString &runtimeDir, const QString &label) {
    QString safe;
    for (const QChar character : label)
        safe += character.isLetterOrNumber() || character == QLatin1Char('-')
                        || character == QLatin1Char('_') || character == QLatin1Char(' ')
                    ? character
                    : QLatin1Char('-');
    safe = safe.trimmed();
    if (safe.isEmpty())
        safe = QStringLiteral("APFS");
    const QString base = runtimeDir.isEmpty() ? QDir::tempPath() : runtimeDir;
    return base + QStringLiteral("/folio/apfs/") + safe;
}

namespace {

// Runs a helper to its end (mounting is already off the UI thread):
// its exit code, and everything it said.
QPair<int, QString> runHelper(const QString &program, const QStringList &arguments) {
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(program, arguments);
    if (!process.waitForStarted(5000))
        return {-1, process.errorString()};
    if (!process.waitForFinished(60000)) {
        process.kill();
        return {-1, Places::tr("it took too long to answer")};
    }
    return {process.exitCode(), QString::fromUtf8(process.readAll()).trimmed()};
}

// Mounts an APFS container read-only through apfs-fuse (udisks has
// no APFS driver): the Data volume when apfsutil can name it, else
// the first. Returns where to open (the volume's root folder inside
// the mount, as apfs-fuse lays it out) or why it couldn't.
QPair<QString, QString> mountApfs(const QString &device, const QString &label) {
    const QString apfsFuse = QStandardPaths::findExecutable(QStringLiteral("apfs-fuse"));
    if (apfsFuse.isEmpty())
        return {{}, Places::tr("APFS opens read-only through apfs-fuse, which isn't installed. On Arch: yay -S apfs-fuse-git")};
    const QString runtimeDir =
        QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    const QString point = Places::apfsMountPoint(runtimeDir, label);
    if (!QDir().mkpath(point))
        return {{}, Places::tr("couldn't make the mount folder %1").arg(point)};

    QStringList arguments;
    if (const QString apfsutil = QStandardPaths::findExecutable(QStringLiteral("apfsutil"));
        !apfsutil.isEmpty()) {
        const auto listed = runHelper(apfsutil, {device});
        if (const int data = Places::apfsDataVolume(listed.second); data >= 0)
            arguments << QStringLiteral("-v") << QString::number(data);
    }
    arguments << device << point;

    auto attempt = runHelper(apfsFuse, arguments);
    if (attempt.first != 0
        && (attempt.second.contains(QStringLiteral("ermission"), Qt::CaseInsensitive)
            || attempt.second.contains(QStringLiteral("could not open"), Qt::CaseInsensitive))) {
        // The raw device belongs to root and the disk group; polkit
        // is the way in that doesn't hand over every disk. Mounted
        // as root, the files are lent back to the user by uid/gid.
        const QFileInfo home(QDir::homePath());
        const QString options = QStringLiteral("uid=%1,gid=%2,allow_other")
                                    .arg(home.ownerId()).arg(home.groupId());
        QStringList elevated{apfsFuse, QStringLiteral("-o"), options};
        elevated += arguments;
        attempt = runHelper(QStringLiteral("pkexec"), elevated);
    }
    if (attempt.first != 0) {
        if (attempt.second.contains(QStringLiteral("ncrypt"), Qt::CaseInsensitive)
            || attempt.second.contains(QStringLiteral("password"), Qt::CaseInsensitive))
            return {{}, Places::tr("the volume is encrypted (FileVault), and Folio can't ask for its password yet")};
        return {{}, attempt.second.isEmpty()
                        ? Places::tr("apfs-fuse refused the container")
                        : attempt.second.section(QLatin1Char('\n'), -1)};
    }
    const QString root = point + QStringLiteral("/root");
    return {QFileInfo(root).isDir() ? root : point, {}};
}

// Lets an apfs-fuse mount go: fusermount as the user who mounted it,
// or umount through polkit when root mounted it.
QString unmountApfs(const QString &point) {
    if (runHelper(QStringLiteral("fusermount3"), {QStringLiteral("-u"), point}).first == 0)
        return {};
    const auto attempt = runHelper(QStringLiteral("pkexec"),
                                   {QStringLiteral("umount"), point});
    return attempt.first == 0 ? QString()
                              : attempt.second.section(QLatin1Char('\n'), -1);
}

} // namespace

QVariantMap Places::deviceAt(const QString &path) const {
    const QString clean = QDir::cleanPath(path);
    for (const QVariant &device : m_devices) {
        const QVariantMap row = device.toMap();
        if (!row.value("path").toString().isEmpty()
            && QDir::cleanPath(row.value("path").toString()) == clean)
            return row;
    }
    return {};
}

QVariantMap Places::readOnlyDevice(const QVariantList &devices, const QString &path) {
    const QString clean = QDir::cleanPath(path);
    QVariantMap best;
    for (const QVariant &device : devices) {
        const QVariantMap row = device.toMap();
        const QString root = QDir::cleanPath(row.value("path").toString());
        // Only a physical filesystem udisks can let go of and mount
        // again: a phone's GVfs mount has no force to try.
        if (!row.value("readOnly").toBool() || root.isEmpty()
            || row.value("filesystem").toString().isEmpty())
            continue;
        if ((clean == root || clean.startsWith(root + QLatin1Char('/')))
            && root.size() > QDir::cleanPath(best.value("path").toString()).size())
            best = row;
    }
    return best;
}

QVariantMap Places::readOnlyDeviceAt(const QString &path) const {
    return readOnlyDevice(m_devices, path);
}

bool Places::mountRetryReadOnly(const QString &error) {
    // Answers read-only mounting cannot change: polkit said no, the
    // drive is busy or gone, or it was swapped under the menu. Anything
    // else (a dirty NTFS volume is the known one) may still open
    // read-only, which beats not opening at all.
    return !error.isEmpty()
           && error != Disks::tr("Permission was refused.")
           && error != Disks::tr("Something is still using it.")
           && error != Disks::tr("The drive is gone.")
           && error != tr("The drive was changed or removed.");
}

void Places::forceWrite(const QVariantMap &row, const QString &returnPath) {
    const QString filesystem = row.value("filesystem").toString();
    const QString root = QDir::cleanPath(row.value("path").toString());
    const QString identity = row.value("identity").toString();
    const QString name = row.value("name").toString();
    if (filesystem.isEmpty() || root.isEmpty() || identity.isEmpty()
        || m_releasingRoots.contains(root))
        return;
    leave(root);
    m_releasingRoots.insert(root);

    const auto disks = Disks::instance();
    auto *watcher = new QFutureWatcher<QStringList>(this);
    auto running = std::make_shared<QEventLoopLocker>();
    connect(watcher, &QFutureWatcherBase::finished, this,
            [this, watcher, root, returnPath, name, running] {
                Q_UNUSED(running);
                const QStringList answer = watcher->result();
                watcher->deleteLater();
                m_releasingRoots.remove(root);
                refresh();
                const QString landed = answer.value(0);
                const QString error = answer.value(1);
                if (!error.isEmpty())
                    emit failed(tr("Couldn't force write on %1: %2").arg(name, error));
                if (!landed.isEmpty()) {
                    // Back to the same folder on the new mount, whose
                    // root is usually the old one.
                    QString back = landed;
                    if (returnPath == root)
                        back = landed;
                    else if (returnPath.startsWith(root + QLatin1Char('/')))
                        back = landed + returnPath.mid(root.size());
                    emit remounted(landed, back);
                }
            });
    watcher->setFuture(QtConcurrent::run([disks, filesystem, identity]() -> QStringList {
        const std::optional<Disk> disk = disks->diskWithId(identity);
        if (!disk)
            return {{}, tr("The drive was changed or removed.")};
        if (const QString error = disks->unmount(filesystem); !error.isEmpty())
            return {{}, error};
        QString mountPoint;
        // "force" is ntfs3's word for mounting a dirty volume anyway;
        // udisks only passes options its allow list names, so on a
        // stock system this can be refused before the kernel is asked.
        if (const QString error = disks->mount(filesystem, &mountPoint, {QStringLiteral("force")});
            error.isEmpty())
            return {QDir::cleanPath(mountPoint), {}};
        else {
            // Back to read-only, as it was, rather than left unmounted:
            // the person still has their files, and the error says why
            // writing was refused.
            QString readOnlyPoint;
            if (const QString readOnlyError =
                    disks->mount(filesystem, &readOnlyPoint, {QStringLiteral("ro")});
                readOnlyError.isEmpty())
                return {QDir::cleanPath(readOnlyPoint), error};
            return {{}, error};
        }
    }));
}

void Places::controlDevice(const QVariantMap &row, bool screenOff) {
    const QString name = row.value("name").toString();
    // A wireless row carries its ip:port endpoint as the serial;
    // scrcpy speaks adb either way.
    const QString serial = rowSerial(row);
    const QString scrcpy = QStandardPaths::findExecutable(QStringLiteral("scrcpy"));
    if (scrcpy.isEmpty()) {
        emit failed(tr("scrcpy isn't installed. Install it with: sudo pacman -S scrcpy"));
        return;
    }
    // Detached in spirit — Folio doesn't own the phone's window —
    // but watched for its first seconds: scrcpy dying at once is
    // almost always USB debugging off or this computer not yet
    // authorized on the phone, and that must not fail silently.
    // A scrcpy still running after the grace period is the user's,
    // and its later exit (closing the window) says nothing.
    // Ask the phone its shape first: without an explicit size a
    // tiling window manager stretches scrcpy across the workspace
    // and the portrait phone pillarboxes in the middle.
    QSize window;
    if (!serial.isEmpty()) {
        const QString adb = QStandardPaths::findExecutable(QStringLiteral("adb"));
        if (!adb.isEmpty()) {
            QProcess sizing;
            sizing.start(adb, {QStringLiteral("-s"), serial, QStringLiteral("shell"),
                               QStringLiteral("wm"), QStringLiteral("size")});
            if (sizing.waitForFinished(3000)) {
                const QScreen *screen = QGuiApplication::primaryScreen();
                if (screen)
                    window = scrcpyWindowSize(
                        parseWmSize(QString::fromUtf8(sizing.readAllStandardOutput())),
                        screen->availableGeometry().size());
            }
        }
    }
    auto *process = new QProcess(this);
    process->setProgram(scrcpy);
    process->setArguments(scrcpyArguments(serial, name, screenOff, window));
    process->setStandardInputFile(QProcess::nullDevice());
    auto *watching = new bool(true);
    connect(process, &QProcess::finished, this,
            [this, process, watching, name](int exitCode, QProcess::ExitStatus status) {
                const QString output =
                    QString::fromUtf8(process->readAllStandardError()).trimmed();
                if (*watching && (status != QProcess::NormalExit || exitCode != 0)) {
                    QString reason = output.section(QLatin1Char('\n'), -1).trimmed();
                    if (reason.isEmpty())
                        reason = tr("scrcpy stopped.");
                    if (output.contains(QStringLiteral("unauthorized"), Qt::CaseInsensitive)
                        || output.contains(QStringLiteral("no devices"), Qt::CaseInsensitive)
                        || output.contains(QStringLiteral("not found"), Qt::CaseInsensitive))
                        reason += QLatin1Char(' ')
                            + tr("Enable USB debugging on the phone and authorize this "
                                 "computer, then try again.");
                    emit failed(tr("Couldn't control %1: %2").arg(name, reason));
                }
                delete watching;
                process->deleteLater();
            });
    connect(process, &QProcess::errorOccurred, this,
            [this, process, watching, name](QProcess::ProcessError error) {
                if (error == QProcess::FailedToStart && *watching) {
                    *watching = false;
                    emit failed(tr("Couldn't control %1: %2").arg(name, process->errorString()));
                }
            });
    QTimer::singleShot(5000, process, [watching] { *watching = false; });
    process->start();
}

namespace {

// systemctl --user, asked plainly: the webcam service's state and
// its starting and stopping. Returns the exit code, -1 when it
// couldn't run at all; `output` gets what it said.
int runSystemctl(const QStringList &arguments, QString *output = nullptr) {
    const QString systemctl = QStandardPaths::findExecutable(QStringLiteral("systemctl"));
    if (systemctl.isEmpty())
        return -1;
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(systemctl, QStringList{QStringLiteral("--user")} + arguments);
    if (!process.waitForFinished(15000)) {
        process.kill();
        return -1;
    }
    if (output)
        *output = QString::fromUtf8(process.readAll()).trimmed();
    return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1;
}

bool webcamServiceActive() {
    return runSystemctl({QStringLiteral("is-active"), QStringLiteral("--quiet"),
                         PhoneWebcam::serviceName()})
        == 0;
}

bool writeFile(const QString &path, const QByteArray &contents) {
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size()
        && file.commit();
}

} // namespace

namespace {

// Writes the service config/unit and turns it on. Empty on success.
QString enableWebcamService(const QByteArray &configJson) {
    if (!writeFile(PhoneWebcam::configPath(), configJson)
        || !writeFile(PhoneWebcam::unitPath(),
                      PhoneWebcam::unitContents(QCoreApplication::applicationFilePath())
                          .toUtf8()))
        return Places::tr("Couldn't write the webcam service's config.");
    QString output;
    runSystemctl({QStringLiteral("daemon-reload")});
    if (runSystemctl({QStringLiteral("enable"), QStringLiteral("--now"),
                      PhoneWebcam::serviceName()},
                     &output)
            != 0
        || !webcamServiceActive())
        return Places::tr("Couldn't start the webcam service: %1 "
                          "(journalctl --user -u %2 says more)")
            .arg(output, PhoneWebcam::serviceName());
    return {};
}

struct WebcamToggle {
    QString error = {};
    QByteArray configJson = {};
    QStringList labels = {};
    QString phoneName = {};
    QVariantList checked = {};
    QStringList present = {};
    bool needsSetup = false;
};

} // namespace

bool Places::webcamRunning(const QVariantMap &) const {
    // One service, one phone: the entry reads the same on either of
    // the phone's rows, and turning it on from a row points the
    // service at that row's phone.
    return webcamServiceActive();
}

void Places::toggleWebcam(const QVariantMap &row) {
    const QString name = row.value("name").toString();
    const QString serial = rowSerial(row);
    auto *watcher = new QFutureWatcher<WebcamToggle>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        const WebcamToggle result = watcher->result();
        watcher->deleteLater();
        emit webcamChanged();
        if (result.needsSetup) {
            m_pendingWebcamConfig = result.configJson;
            m_pendingWebcamLabels = result.labels;
            emit webcamSetupNeeded(result.phoneName, result.labels, result.checked,
                                   result.present);
        } else if (!result.error.isEmpty()) {
            emit failed(result.error);
        }
    });
    watcher->setFuture(QtConcurrent::run([name, serial]() -> WebcamToggle {
        if (webcamServiceActive()) {
            QString output;
            if (runSystemctl({QStringLiteral("disable"), QStringLiteral("--now"),
                              PhoneWebcam::serviceName()},
                             &output)
                != 0)
                return {Places::tr("Couldn't stop the webcam service: %1").arg(output)};
            // The daemon removes its devices on the way out; if it
            // died before it could, clear them here so no dead
            // camera stays in app lists.
            QFile configFile(PhoneWebcam::configPath());
            PhoneWebcam::Config config;
            if (configFile.open(QIODevice::ReadOnly)
                && PhoneWebcam::parseConfig(configFile.readAll(), &config))
                PhoneWebcam::reconcileDevices(config, true);
            return {};
        }
        const QString scrcpy = QStandardPaths::findExecutable(QStringLiteral("scrcpy"));
        const QString adb = QStandardPaths::findExecutable(QStringLiteral("adb"));
        if (scrcpy.isEmpty() || adb.isEmpty())
            return {Places::tr("scrcpy isn't installed. Install it with: sudo pacman -S scrcpy")};
        auto run = [](const QString &program, const QStringList &arguments) {
            QProcess process;
            process.setProcessChannelMode(QProcess::MergedChannels);
            process.start(program, arguments);
            if (!process.waitForFinished(20000)) {
                process.kill();
                return QString();
            }
            return QString::fromUtf8(process.readAll());
        };
        // The cameras, as scrcpy lists them, and the phone's model
        // and hardware serial, so the service can find it again on
        // either transport and name its webcams for the phone.
        QStringList listArguments;
        if (!serial.isEmpty())
            listArguments << QStringLiteral("--serial") << serial;
        listArguments << QStringLiteral("--list-cameras");
        const QList<PhoneCamera> cameras =
            parseListCameras(run(scrcpy, listArguments));
        if (cameras.isEmpty())
            return {Places::tr("Couldn't list %1's cameras. Is USB debugging on "
                               "and this computer authorized on the phone?")
                        .arg(name)};
        QString hardwareSerial = serial;
        if (serial.contains(QLatin1Char(':')))
            hardwareSerial = run(adb, {QStringLiteral("-s"), serial, QStringLiteral("shell"),
                                       QStringLiteral("getprop"),
                                       QStringLiteral("ro.serialno")})
                                 .trimmed();
        QString model;
        for (const QString &line :
             run(adb, {QStringLiteral("devices"), QStringLiteral("-l")})
                 .split(QLatin1Char('\n'))) {
            const QStringList fields = line.simplified().split(QLatin1Char(' '));
            if (fields.value(0) != serial && fields.value(0) != hardwareSerial)
                continue;
            for (const QString &field : fields)
                if (field.startsWith(QStringLiteral("model:")))
                    model = field.mid(6).replace(QLatin1Char('_'), QLatin1Char(' '));
        }
        QList<PhoneWebcam::CameraInfo> infos;
        for (const PhoneCamera &camera : cameras)
            infos << PhoneWebcam::CameraInfo{camera.id, camera.facing};
        const QString phoneName = model.isEmpty() ? name : model;
        const QStringList labels = PhoneWebcam::labelsFor(phoneName, infos);
        PhoneWebcam::Config config;
        config.serial = hardwareSerial;
        config.name = phoneName;
        for (int i = 0; i < labels.size(); ++i)
            config.cameras << PhoneWebcam::Camera{cameras.at(i).id, labels.at(i),
                                                  cameras.at(i).facing};
        WebcamToggle result;
        result.configJson = PhoneWebcam::configJson(config);
        result.labels = labels;
        result.phoneName = phoneName;
        // Which cameras start checked: last time's selection for
        // this same phone, else one front camera. One enabled
        // camera is the reliable default — it streams until Stop
        // Webcam, so apps never open a formatless device.
        QFile previous(PhoneWebcam::configPath());
        PhoneWebcam::Config previousConfig;
        if (previous.open(QIODevice::ReadOnly)
            && PhoneWebcam::parseConfig(previous.readAll(), &previousConfig)
            && previousConfig.serial == hardwareSerial) {
            for (const PhoneWebcam::Camera &camera : previousConfig.cameras) {
                const int index = labels.indexOf(camera.label);
                if (index >= 0 && camera.enabled)
                    result.checked << index;
            }
        }
        if (result.checked.isEmpty())
            result.checked << PhoneWebcam::defaultCamera(infos);
        // The dialog only needs to know whether confirming asks
        // for admin: once the dynamic setup has run, it never
        // does — the service creates exactly the enabled cameras.
        if (PhoneWebcam::dynamicSetupDone())
            result.present = labels;
        result.needsSetup = true;
        return result;
    }));
}

void Places::cancelWebcamSetup() {
    m_pendingWebcamConfig.clear();
    m_pendingWebcamLabels.clear();
}

void Places::confirmWebcamSetup(const QVariantList &selected) {
    PhoneWebcam::Config config;
    if (!PhoneWebcam::parseConfig(m_pendingWebcamConfig, &config)
        || m_pendingWebcamLabels.isEmpty()) {
        emit webcamSetupFinished(false, tr("Nothing to set up."));
        return;
    }
    const QStringList allLabels = m_pendingWebcamLabels;
    // Only enabled cameras get a loopback device, created and
    // deleted at runtime by the service: changing the selection
    // never reloads the module or asks for admin again. The
    // one-time setup below only grants that runtime control.
    int enabledCount = 0;
    for (int i = 0; i < config.cameras.size(); ++i) {
        config.cameras[i].enabled = selected.contains(QVariant(i));
        enabledCount += config.cameras.at(i).enabled;
    }
    if (enabledCount == 0) {
        emit webcamSetupFinished(false, tr("Enable at least one camera."));
        return;
    }
    const QByteArray configJson = PhoneWebcam::configJson(config);
    cancelWebcamSetup();
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        const QString error = watcher->result();
        watcher->deleteLater();
        emit webcamChanged();
        emit webcamSetupFinished(error.isEmpty(), error);
    });
    watcher->setFuture(QtConcurrent::run([configJson, allLabels]() -> QString {
        // A previous phone's cameras must not linger in app lists
        // once the service points at this one.
        QFile previousFile(PhoneWebcam::configPath());
        PhoneWebcam::Config previous;
        QStringList staleLabels;
        if (previousFile.open(QIODevice::ReadOnly)
            && PhoneWebcam::parseConfig(previousFile.readAll(), &previous))
            for (const PhoneWebcam::Camera &camera : previous.cameras)
                if (!allLabels.contains(camera.label))
                    staleLabels << camera.label;
        // Remember the selection even if setup fails, so the
        // dialog reopens as the person left it.
        writeFile(PhoneWebcam::configPath(), configJson);
        // Runtime control already granted: no admin prompt,
        // whatever the selection is. The service reconciles the
        // devices to exactly the enabled cameras.
        if (PhoneWebcam::dynamicSetupDone()) {
            PhoneWebcam::removeLabels(staleLabels);
            return enableWebcamService(configJson);
        }
        const QString pkexec = QStandardPaths::findExecutable(QStringLiteral("pkexec"));
        if (pkexec.isEmpty())
            return Places::tr("pkexec isn't installed, so Folio can't set up the "
                              "virtual webcam devices. Set them up once with:\n%1")
                .arg(PhoneWebcam::setupCommands());
        QProcess process;
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start(pkexec, QStringList{QCoreApplication::applicationFilePath(),
                                          QStringLiteral("phone-webcam-setup")}
                                  + allLabels);
        if (!process.waitForFinished(120000)) {
            process.kill();
            return Places::tr("Setting up the virtual webcam devices timed out.");
        }
        const QString output = QString::fromUtf8(process.readAll()).trimmed();
        if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
            return output.isEmpty()
                ? Places::tr("Setting up the virtual webcam devices was cancelled.")
                : output;
        // The helper grants the ACL itself, but if setfacl was
        // missing the uaccess ACL lands asynchronously after the
        // udev trigger — give it a few seconds before failing.
        for (int attempt = 0; attempt < 50 && !PhoneWebcam::dynamicSetupDone();
             ++attempt)
            QThread::msleep(100);
        if (!PhoneWebcam::dynamicSetupDone())
            return Places::tr("Setup ran, but Folio still can't create virtual "
                              "webcam devices.");
        PhoneWebcam::removeLabels(staleLabels);
        return enableWebcamService(configJson);
    }));
}

void Places::pairAdb(const QString &endpoint, const QString &code) {
    const QString trimmed = code.trimmed();
    const bool sixDigits = trimmed.size() == 6
        && std::all_of(trimmed.begin(), trimmed.end(),
                       [](const QChar character) { return character.isDigit(); });
    if (endpoint.isEmpty() || !sixDigits) {
        emit pairingFinished(false, tr("Enter the 6-digit code the phone shows."));
        return;
    }
    const QString adb = QStandardPaths::findExecutable(QStringLiteral("adb"));
    if (adb.isEmpty()) {
        emit pairingFinished(false, tr("adb isn't installed. On Arch: sudo pacman -S android-tools"));
        return;
    }
    auto *watcher = new QFutureWatcher<QPair<bool, QString>>(this);
    auto running = std::make_shared<QEventLoopLocker>();
    connect(watcher, &QFutureWatcherBase::finished, this,
            [this, watcher, running] {
                Q_UNUSED(running);
                const auto result = watcher->result();
                watcher->deleteLater();
                if (result.first) {
                    // Paired: forget the connect attempt that was
                    // refused before, and let discovery connect,
                    // list and auto-mount the phone.
                    m_adbConnectTried.clear();
                    refresh();
                }
                emit pairingFinished(result.first, result.second);
            });
    watcher->setFuture(QtConcurrent::run([adb, endpoint, trimmed] {
        QProcess process;
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start(adb, {QStringLiteral("pair"), endpoint});
        if (!process.waitForStarted(3000))
            return qMakePair(false, process.errorString());
        // The code travels over stdin, never argv (visible in ps)
        // and never a log.
        process.write(trimmed.toUtf8() + '\n');
        process.closeWriteChannel();
        if (!process.waitForFinished(20000)) {
            process.kill();
            return qMakePair(false, Places::tr("Pairing took too long. Keep the phone's pairing dialog open and try again."));
        }
        const QString output = QString::fromUtf8(process.readAll()).trimmed();
        if (process.exitCode() == 0
            && output.contains(QStringLiteral("Successfully paired"), Qt::CaseInsensitive))
            return qMakePair(true, Places::tr("Paired. The phone now mounts over WiFi when it's on this network."));
        QString reason = output.section(QLatin1Char('\n'), -1).trimmed();
        if (reason.isEmpty())
            reason = Places::tr("adb refused the pairing.");
        return qMakePair(false, reason);
    }));
}

void Places::requestDeviceInfo(const QVariantMap &row) {
    // A pool that's never torn down, as refreshDevices uses: a phone
    // that never answers must not keep Folio from quitting.
    static QThreadPool *const pool = new QThreadPool;
    QPointer<Places> self(this);
    (void)QtConcurrent::run(pool, [self, row] {
        const QVariantMap info = readDeviceInfo(row);
        if (self)
            QMetaObject::invokeMethod(self, [self, info] {
                if (self)
                    emit self->deviceInfoReady(info);
            }, Qt::QueuedConnection);
    });
}

namespace {

// A GVfs filesystem's whole size and free space, as GIO reports them
// (filesystem::size/free). False, with why, when it can't be read —
// an iPad that hasn't been trusted answers AFC with an error, and
// Device Info says so rather than inventing numbers.
bool filesystemSpace(const QString &uri, qint64 &total, qint64 &free, QString &error) {
    total = free = -1;
    GFile *file = g_file_new_for_uri(uri.toUtf8().constData());
    GError *failure = nullptr;
    GFileInfo *info = g_file_query_filesystem_info(
        file, G_FILE_ATTRIBUTE_FILESYSTEM_SIZE "," G_FILE_ATTRIBUTE_FILESYSTEM_FREE,
        nullptr, &failure);
    g_object_unref(file);
    if (!info) {
        error = QString::fromUtf8(failure ? failure->message : "");
        g_clear_error(&failure);
        return false;
    }
    if (g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_FILESYSTEM_SIZE))
        total = qint64(g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_FILESYSTEM_SIZE));
    if (g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE))
        free = qint64(g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE));
    g_object_unref(info);
    return total >= 0 || free >= 0;
}

// The storages inside an MTP device's root ("Internal storage", a
// card): each is a folder there, and each is a partition of its own
// to measure. Empty when the root can't be listed.
QList<QPair<QString, QString>> mtpStorages(const QString &uri) {
    QList<QPair<QString, QString>> storages;
    GFile *root = g_file_new_for_uri(uri.toUtf8().constData());
    GError *failure = nullptr;
    GFileEnumerator *children = g_file_enumerate_children(
        root, G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
                  G_FILE_ATTRIBUTE_STANDARD_TYPE,
        G_FILE_QUERY_INFO_NONE, nullptr, &failure);
    g_clear_error(&failure);
    if (children) {
        while (GFileInfo *child = g_file_enumerator_next_file(children, nullptr, nullptr)) {
            if (g_file_info_get_file_type(child) == G_FILE_TYPE_DIRECTORY) {
                const QString name = QString::fromUtf8(g_file_info_get_display_name(child));
                GFile *storage = g_file_get_child(root, g_file_info_get_name(child));
                storages << qMakePair(name, QString::fromUtf8(g_file_get_uri(storage)));
                g_object_unref(storage);
            }
            g_object_unref(child);
        }
        g_object_unref(children);
    }
    g_object_unref(root);
    return storages;
}

} // namespace

QVariantMap Places::readDeviceInfo(const QVariantMap &row) {
    const QString kind = deviceInfoKind(row);
    const QString name = row.value("name").toString();
    QVariantList partitions;
    QString detail;

    auto gvfsPartition = [&](const QString &partitionName, const QString &uri,
                             bool mounted) {
        if (!mounted || uri.isEmpty())
            return partitionInfo(partitionName, -1, -1, tr("Not mounted"));
        qint64 total, free;
        QString error;
        if (!filesystemSpace(uri, total, free, error))
            return partitionInfo(partitionName, -1, -1,
                                 error.isEmpty() ? tr("Couldn't be read") : error);
        return partitionInfo(partitionName, total, free);
    };

    if (kind == "afc") {
        // Media and Apps, as the staging folder names them. Media's
        // size comes from the camera volume when there is no AFC
        // media volume: gphoto2 reports the whole storage, where the
        // AFC documents volume can't say how big the device is.
        const QString mediaUri = row.value("mediaUri").toString().isEmpty()
                                     ? row.value("cameraUri").toString()
                                     : row.value("mediaUri").toString();
        const QString appsUri = row.value("appsUri").toString();
        if (!mediaUri.isEmpty())
            partitions << gvfsPartition(tr("Media"), mediaUri,
                                        !row.value("mediaPath").toString().isEmpty());
        if (!appsUri.isEmpty())
            partitions << gvfsPartition(tr("Apps"), appsUri,
                                        !row.value("appsPath").toString().isEmpty());
        if (partitions.isEmpty())
            partitions << gvfsPartition(name, row.value("identity").toString(),
                                        !row.value("path").toString().isEmpty());
    } else if (kind == "gvfs") {
        const QString uri = row.value("uri").toString().isEmpty()
                                ? row.value("identity").toString()
                                : row.value("uri").toString();
        const bool mounted = !row.value("path").toString().isEmpty();
        const auto storages = mounted && QUrl(uri).scheme() == "mtp" ? mtpStorages(uri)
                                                                     : QList<QPair<QString, QString>>();
        if (!storages.isEmpty()) {
            for (const auto &storage : storages)
                partitions << gvfsPartition(storage.first, storage.second, true);
        } else {
            partitions << gvfsPartition(name, uri, mounted);
        }
    } else {
        // A physical drive: udisks knows the disk and the partition's
        // size even unmounted; free space only once it's mounted, and
        // nothing is mounted just to measure it.
        const QString diskName = row.value("diskName").toString();
        detail = row.value("device").toString();
        const bool mounted = !row.value("path").toString().isEmpty();
        qint64 total = row.value("total").toLongLong();
        qint64 free = mounted ? row.value("free").toLongLong() : -1;
        if (mounted) {
            const QStorageInfo storage(row.value("path").toString());
            if (storage.isValid() && storage.isReady()) {
                if (total < 0 && storage.bytesTotal() > 0)
                    total = storage.bytesTotal();
                if (free < 0 && storage.bytesAvailable() > 0)
                    free = storage.bytesAvailable();
            }
        }
        partitions << partitionInfo(name, total, free,
                                    mounted ? QString() : tr("Not mounted"),
                                    row.value("diskSize").toLongLong());
        return {{"name", diskName.isEmpty() ? name : diskName},
                {"detail", detail},
                {"diskSize", row.value("diskSize").toLongLong()},
                {"partitions", partitions}};
    }
    return {{"name", name}, {"detail", detail}, {"diskSize", qint64(0)},
            {"partitions", partitions}};
}

namespace {

// adb, asked quickly: discovery runs on the sidebar's poll, and a
// phone that doesn't answer must not hold the window up.
QString runAdb(const QStringList &arguments) {
    const QString adb = QStandardPaths::findExecutable(QStringLiteral("adb"));
    if (adb.isEmpty())
        return {};
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(adb, arguments);
    if (!process.waitForStarted(2000) || !process.waitForFinished(3000)) {
        process.kill();
        return {};
    }
    return QString::fromUtf8(process.readAll());
}

bool isMountedAt(const QString &point) {
    QFile mountinfo(QStringLiteral("/proc/self/mountinfo"));
    if (!mountinfo.open(QIODevice::ReadOnly))
        return false;
    const QString text = QString::fromUtf8(mountinfo.readAll());
    return text.contains(QLatin1Char(' ') + point + QLatin1Char(' '));
}

} // namespace

QVariantList Places::readAdbWirelessDevices(const QSet<QString> &usbSerials) {
    if (QStandardPaths::findExecutable(QStringLiteral("adb")).isEmpty())
        return {};
    QList<AdbWireless> phones = parseAdbDevices(runAdb({QStringLiteral("devices"),
                                                         QStringLiteral("-l")}));
    QSet<QString> connected;
    for (const AdbWireless &phone : phones)
        connected.insert(phone.endpoint);
    // Nearby, paired before, but not connected (the phone came home,
    // Folio restarted): one `adb connect` per endpoint per session.
    // An unpaired phone refuses — its pairing code is the person's
    // to give, in Wireless debugging settings, once.
    const QString mdnsOutput = runAdb({QStringLiteral("mdns"),
                                       QStringLiteral("services")});
    const QStringList discovered = parseAdbMdns(mdnsOutput);
    const QStringList pairing = parseAdbPairing(mdnsOutput);
    m_adbPairingEndpoint = pairing.value(0);
    bool triedConnect = false;
    for (const QString &endpoint : discovered) {
        if (connected.contains(endpoint) || m_adbConnectTried.contains(endpoint))
            continue;
        m_adbConnectTried.insert(endpoint);
        triedConnect = true;
        runAdb({QStringLiteral("connect"), endpoint});
    }
    if (triedConnect) {
        phones = parseAdbDevices(runAdb({QStringLiteral("devices"), QStringLiteral("-l")}));
        connected.clear();
        for (const AdbWireless &phone : phones)
            connected.insert(phone.endpoint);
    }
    // Endpoints gone from discovery may come back; let them retry.
    m_adbConnectTried.intersect(QSet<QString>(discovered.begin(), discovered.end())
                                    + connected);
    m_adbAutoMounted.intersect(connected);

    const QString runtimeDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    QSet<QString> mountedEndpoints;
    for (AdbWireless &phone : phones) {
        if (!m_adbSerials.contains(phone.endpoint))
            m_adbSerials.insert(
                phone.endpoint,
                runAdb({QStringLiteral("-s"), phone.endpoint, QStringLiteral("shell"),
                        QStringLiteral("getprop"), QStringLiteral("ro.serialno")})
                    .trimmed());
        phone.serial = m_adbSerials.value(phone.endpoint);
        if (isMountedAt(adbMountPoint(runtimeDir, phone.endpoint)))
            mountedEndpoints.insert(phone.endpoint);
    }
    QVariantList rows = adbWirelessDevices(phones, usbSerials, runtimeDir, mountedEndpoints);
    // A phone advertising pairing but not connectable yet gets a
    // row of its own, so pairing starts from Devices instead of a
    // terminal. With the cable plugged in the USB row carries the
    // pairing entry instead (mountsRead), so no second row here.
    if (usbSerials.isEmpty()) {
        for (const QString &endpoint : pairing) {
            const QString host = endpoint.section(QLatin1Char(':'), 0, -2);
            const bool known = std::any_of(
                phones.begin(), phones.end(), [&host](const AdbWireless &phone) {
                    return phone.endpoint.section(QLatin1Char(':'), 0, -2) == host;
                });
            if (known)
                continue;
            rows << QVariantMap{{"name", tr("Android (WiFi)")},
                                {"path", QString()},
                                {"icon", QStringLiteral("phone")},
                                {"release", QString()},
                                {"free", qint64(-1)},
                                {"identity", QStringLiteral("adb-pair://") + endpoint},
                                {"uri", QStringLiteral("adb-pair://") + endpoint},
                                {"pairEndpoint", endpoint},
                                {"disk", QString()},
                                {"filesystem", QString()},
                                {"volumeKey", QString()}};
        }
    }
    // Present and paired means mount it, as asked: once per
    // appearance, only when adbfs can, and never for a phone the
    // cable already lists. A failed auto-mount isn't retried every
    // poll; the row stays for a click.
    if (!QStandardPaths::findExecutable(QStringLiteral("adbfs")).isEmpty()) {
        for (const QVariant &rowValue : rows) {
            const QVariantMap row = rowValue.toMap();
            const QString endpoint = row.value("adbSerial").toString();
            if (row.value("path").toString().isEmpty()
                && !m_adbAutoMounted.contains(endpoint)) {
                m_adbAutoMounted.insert(endpoint);
                mountAdbWireless(row.value("identity").toString());
            }
        }
    }
    return rows;
}

void Places::mountAdbWireless(const QString &identity) {
    const QString endpoint = identity.mid(QStringLiteral("adb-wireless://").size());
    if (endpoint.isEmpty() || m_mounting.contains(identity))
        return;
    QString name;
    for (const QVariant &d : m_devices)
        if (d.toMap().value("identity").toString() == identity)
            name = d.toMap().value("name").toString();
    if (name.isEmpty())
        name = tr("Android (WiFi)");
    const QString adbfs = QStandardPaths::findExecutable(QStringLiteral("adbfs"));
    if (adbfs.isEmpty()) {
        emit failed(tr("Couldn't mount %1: %2")
                        .arg(name, tr("adbfs isn't installed. On Arch: yay -S "
                                      "adbfs-rootless-git")));
        emit mounted(identity, {}, identity, {});
        return;
    }
    const QString point = adbMountPoint(
        QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation), endpoint);
    if (isMountedAt(point)) {
        emit mounted(identity, point, identity, {});
        return;
    }
    if (!QDir().mkpath(point)) {
        emit failed(tr("Couldn't mount %1: %2").arg(name, tr("couldn't make the mount folder %1").arg(point)));
        emit mounted(identity, {}, identity, {});
        return;
    }
    m_mounting.insert(identity, {identity, {}});
    emit mountingChanged();
    auto *watcher = new QFutureWatcher<QPair<int, QString>>(this);
    auto running = std::make_shared<QEventLoopLocker>();
    connect(watcher, &QFutureWatcherBase::finished, this,
            [this, watcher, identity, name, point, running] {
                Q_UNUSED(running);
                const auto result = watcher->result();
                watcher->deleteLater();
                m_mounting.remove(identity);
                emit mountingChanged();
                refresh();
                if (result.first != 0 || !isMountedAt(point)) {
                    emit failed(tr("Couldn't mount %1: %2")
                                    .arg(name, result.second.isEmpty()
                                                   ? tr("adbfs refused the phone")
                                                   : result.second.section(QLatin1Char('\n'), -1)));
                    emit mounted(identity, {}, identity, {});
                } else {
                    emit mounted(identity, point, identity, {});
                }
            });
    watcher->setFuture(QtConcurrent::run([adbfs, endpoint, point] {
        QProcess process;
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QStringLiteral("ANDROID_SERIAL"), endpoint);
        process.setProcessEnvironment(environment);
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start(adbfs, adbfsArguments(point));
        if (!process.waitForStarted(5000))
            return qMakePair(-1, process.errorString());
        if (!process.waitForFinished(30000)) {
            process.kill();
            return qMakePair(-1, Places::tr("it took too long to answer"));
        }
        return qMakePair(process.exitCode(),
                         QString::fromUtf8(process.readAll()).trimmed());
    }));
}

void Places::ejectAdbWireless(const QVariantMap &drive) {
    const QString path = drive.value("path").toString();
    const QString name = drive.value("name").toString();
    if (path.isEmpty() || m_releasingRoots.contains(path))
        return;
    leave(path);
    m_releasingRoots.insert(path);
    auto *watcher = new QFutureWatcher<QPair<int, QString>>(this);
    auto running = std::make_shared<QEventLoopLocker>();
    connect(watcher, &QFutureWatcherBase::finished, this,
            [this, watcher, path, name, running] {
                Q_UNUSED(running);
                const auto result = watcher->result();
                watcher->deleteLater();
                m_releasingRoots.remove(path);
                refresh();
                if (result.first != 0)
                    emit failed(tr("Couldn't unmount %1: %2")
                                    .arg(name, result.second.section(QLatin1Char('\n'), -1)));
            });
    watcher->setFuture(QtConcurrent::run([path] {
        return runHelper(QStringLiteral("fusermount3"),
                         {QStringLiteral("-u"), path});
    }));
}

QVariantList Places::readGvfsDevices() {
    QList<GvfsVolume> volumes;
    GVolumeMonitor *monitor = g_volume_monitor_get();
    GList *list = g_volume_monitor_get_volumes(monitor);
    for (GList *item = list; item; item = item->next) {
        auto *volume = static_cast<GVolume *>(item->data);
        GFile *root = g_volume_get_activation_root(volume);
        if (!root)
            continue;
        char *uri = g_file_get_uri(root);
        GvfsVolume entry;
        entry.uri = QString::fromUtf8(uri ? uri : "");
        g_free(uri);
        g_object_unref(root);
        if (!isGvfsDeviceUri(entry.uri))
            continue;
        char *name = g_volume_get_name(volume);
        entry.name = QString::fromUtf8(name ? name : "");
        g_free(name);
        if (GIcon *icon = g_volume_get_icon(volume)) {
            if (G_IS_THEMED_ICON(icon))
                for (const char *const *iconName = g_themed_icon_get_names(G_THEMED_ICON(icon));
                     iconName && *iconName; ++iconName)
                    entry.icons << QString::fromUtf8(*iconName);
            g_object_unref(icon);
        }
        if (GMount *mount = g_volume_get_mount(volume)) {
            GFile *mountRoot = g_mount_get_root(mount);
            char *path = mountRoot ? g_file_get_path(mountRoot) : nullptr;
            entry.path = QString::fromUtf8(path ? path : "");
            g_free(path);
            if (mountRoot)
                g_object_unref(mountRoot);
            entry.canEject = g_mount_can_eject(mount);
            entry.canUnmount = g_mount_can_unmount(mount);
            g_object_unref(mount);
        }
        volumes << entry;
    }
    g_list_free_full(list, g_object_unref);
    // A device mounted before Folio started (or by another app) can have
    // a mount no volume claims; it still belongs in Devices. Shadow
    // mounts are GVfs's own duplicates and never do.
    GList *mounts = g_volume_monitor_get_mounts(monitor);
    for (GList *item = mounts; item; item = item->next) {
        auto *mount = static_cast<GMount *>(item->data);
        if (g_mount_is_shadowed(mount))
            continue;
        GFile *root = g_mount_get_root(mount);
        char *uri = root ? g_file_get_uri(root) : nullptr;
        char *path = root ? g_file_get_path(root) : nullptr;
        GvfsVolume entry;
        entry.uri = QString::fromUtf8(uri ? uri : "");
        entry.path = QString::fromUtf8(path ? path : "");
        g_free(uri);
        g_free(path);
        if (root)
            g_object_unref(root);
        if (!isGvfsDeviceUri(entry.uri) || entry.path.isEmpty())
            continue;
        char *name = g_mount_get_name(mount);
        entry.name = QString::fromUtf8(name ? name : "");
        g_free(name);
        if (GIcon *icon = g_mount_get_icon(mount)) {
            if (G_IS_THEMED_ICON(icon))
                for (const char *const *iconName = g_themed_icon_get_names(G_THEMED_ICON(icon));
                     iconName && *iconName; ++iconName)
                    entry.icons << QString::fromUtf8(*iconName);
            g_object_unref(icon);
        }
        entry.canEject = g_mount_can_eject(mount);
        entry.canUnmount = g_mount_can_unmount(mount);
        volumes << entry;
    }
    g_list_free_full(mounts, g_object_unref);
    g_object_unref(monitor);
    const QString runtimeDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    QVariantList rows = gvfsDevices(volumes, runtimeDir);
    // Apple devices' staging folders follow their mounts: made or
    // refreshed while a volume is mounted, taken away when the device
    // goes or is let go of, so no dangling Media/Apps links linger.
    QSet<QString> staging;
    for (QVariant &rowValue : rows) {
        QVariantMap row = rowValue.toMap();
        const QString mediaPath = row.value("mediaPath").toString();
        const QString appsPath = row.value("appsPath").toString();
        if (mediaPath.isEmpty() && appsPath.isEmpty())
            continue;
        const QString stagingPath = afcStagingPath(runtimeDir, row.value("identity").toString());
        if (stagingPath.isEmpty())
            continue;
        if (materializeAfcStaging(stagingPath, mediaPath, appsPath)) {
            staging.insert(stagingPath);
        } else {
            // No staging folder to open: the mount itself still is.
            row.insert("path", mediaPath.isEmpty() ? appsPath : mediaPath);
            rowValue = row;
        }
    }
    for (const QString &stale : m_afcStaging - staging)
        removeAfcStaging(stale);
    m_afcStaging = staging;
    return rows;
}

bool Places::materializeAfcStaging(const QString &stagingPath, const QString &mediaPath,
                                   const QString &appsPath) {
    if (stagingPath.isEmpty() || !QDir().mkpath(stagingPath))
        return false;
    QFile::setPermissions(stagingPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                            | QFileDevice::ExeOwner);
    const auto links = afcStagingLinks(mediaPath, appsPath);
    QStringList wanted;
    for (const auto &link : links)
        wanted << link.first;
    // Links for volumes that are gone (and last locale's names for
    // them) come out; only links, never what they pointed at.
    for (const QString &name : {tr("Media"), tr("Apps"), QStringLiteral("Media"),
                                QStringLiteral("Apps")}) {
        const QString linkPath = stagingPath + "/" + name;
        if (!wanted.contains(name) && QFileInfo(linkPath).isSymLink())
            QFile::remove(linkPath);
    }
    bool any = false;
    for (const auto &link : links) {
        const QString linkPath = stagingPath + "/" + link.first;
        const QFileInfo info(linkPath);
        if (info.isSymLink() && info.symLinkTarget() == link.second) {
            any = true;
            continue;
        }
        if (info.isSymLink())
            QFile::remove(linkPath);
        else if (info.exists())
            continue; // A real file in the way is the user's; leave it.
        any = QFile::link(link.second, linkPath) || any;
    }
    // Read-only, so paste and delete in the staging root itself can't
    // take the links out; inside Media and Apps nothing changes.
    QFile::setPermissions(stagingPath, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
    return any;
}

void Places::removeAfcStaging(const QString &stagingPath) {
    if (stagingPath.isEmpty())
        return;
    QFile::setPermissions(stagingPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                            | QFileDevice::ExeOwner);
    for (const QString &name : {tr("Media"), tr("Apps"), QStringLiteral("Media"),
                                QStringLiteral("Apps")}) {
        const QString linkPath = stagingPath + "/" + name;
        if (QFileInfo(linkPath).isSymLink())
            QFile::remove(linkPath);
    }
    // Only ever the empty folder itself: anything else in there is
    // not ours to delete through.
    QDir().rmdir(stagingPath);
}

namespace {

// A GVfs mount or release finishing: who asked, and what to call it in a
// failure. The guard is empty when the window is already gone.
struct GvfsRequest {
    QPointer<Places> places;
    QString uri;
    QString name;
    QString path;
    bool ejecting = false;
    quint64 id = 0;
    // GVfs asked a question (a locked Apple device, or one that doesn't
    // trust this computer yet) that nobody here can answer.
    bool asked = false;
    // Kept alive until the callback, as GVfs may still ask it questions.
    GMountOperation *operation = nullptr;
};

void gvfsAsked(GMountOperation *operation, const char *, const char *const *, gpointer data) {
    // Left alone, GIO drops the question and the mount fails wordlessly;
    // remember it so the failure can say what to do on the device.
    static_cast<GvfsRequest *>(data)->asked = true;
    g_signal_stop_emission_by_name(operation, "ask-question");
}

void gvfsMounted(GObject *source, GAsyncResult *result, gpointer data) {
    auto *request = static_cast<GvfsRequest *>(data);
    GError *error = nullptr;
    const bool ok = g_file_mount_enclosing_volume_finish(G_FILE(source), result, &error);
    // Mounted meanwhile (an automounter got there first) is what was wanted.
    const bool already = error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED);
    if (request->places) {
        Places *places = request->places;
        if (ok || already) {
            char *path = g_file_get_path(G_FILE(source));
            const QString local = QString::fromUtf8(path ? path : "");
            g_free(path);
            places->finishGvfsMount(request->uri, local, {}, request->id);
        } else {
            places->finishGvfsMount(
                request->uri, {},
                request->asked ? Places::tr("unlock it, tap Trust if it asks, and try again")
                               : QString::fromUtf8(error ? error->message : ""),
                request->id);
        }
    }
    if (error)
        g_error_free(error);
    g_object_unref(request->operation);
    delete request;
}

void gvfsReleased(GObject *source, GAsyncResult *result, gpointer data) {
    auto *request = static_cast<GvfsRequest *>(data);
    GError *error = nullptr;
    const bool ok = request->ejecting
                        ? g_mount_eject_with_operation_finish(G_MOUNT(source), result, &error)
                        : g_mount_unmount_with_operation_finish(G_MOUNT(source), result, &error);
    if (request->places)
        request->places->finishGvfsRelease(request->path, request->name, request->ejecting,
                                           ok ? QString()
                                              : QString::fromUtf8(error ? error->message : ""),
                                           request->id);
    if (error)
        g_error_free(error);
    g_object_unref(request->operation);
    delete request;
}

} // namespace

void Places::startGvfsMount(const QString &uri, const QString &name) {
    auto *request = new GvfsRequest{this, uri, name, {}, false, ++m_gvfsRequest};
    m_gvfsMountRequests.insert(uri, request->id);
    GFile *file = g_file_new_for_uri(uri.toUtf8().constData());
    request->operation = g_mount_operation_new();
    g_signal_connect(request->operation, "ask-question", G_CALLBACK(gvfsAsked), request);
    // A phone asks on its own screen (trust this computer, allow access),
    // never here, so the operation has nothing to answer.
    g_file_mount_enclosing_volume(file, G_MOUNT_MOUNT_NONE, request->operation, nullptr,
                                  gvfsMounted, request);
    g_object_unref(file);
}

void Places::mountGvfs(const QString &uri) {
    if (m_mounting.contains(uri))
        return;
    QVariantMap row;
    for (const QVariant &d : m_devices) {
        const QVariantMap candidate = d.toMap();
        if (candidate.value("identity").toString() == uri
            || candidate.value("mediaUri").toString() == uri
            || candidate.value("appsUri").toString() == uri
            || candidate.value("cameraUri").toString() == uri) {
            row = candidate;
            break;
        }
    }
    const QString name = row.value("name").toString();
    if (name.isEmpty()) {
        emit failed(tr("%1 is no longer there.").arg(QUrl(uri).host()));
        emit mounted(uri, {}, uri, {});
        refresh();
        return;
    }
    const QString identity = row.value("identity").toString();
    const bool appleDevice = !row.value("mediaUri").toString().isEmpty()
                             || !row.value("appsUri").toString().isEmpty()
                             || !row.value("cameraUri").toString().isEmpty();
    if (!appleDevice) {
        if (!row.value("path").toString().isEmpty()) {
            emit mounted(uri, row.value("path").toString(), uri, {});
            return;
        }
        m_mounting.insert(uri, {uri, {}});
        emit mountingChanged();
        startGvfsMount(uri, name);
        return;
    }
    // Both AFC volumes mount for the one row; whichever is already
    // mounted is kept, and the staging folder opens with what worked.
    AfcGroupRequest group;
    group.name = name;
    // mediaPath is the camera mount standing in when AFC media is
    // missing, so it only counts as the media volume's own mount
    // when it isn't the camera's path.
    const QString afcMediaPath = row.value("mediaPath").toString()
                                         == row.value("cameraPath").toString()
                                     ? QString()
                                     : row.value("mediaPath").toString();
    const QHash<QString, QString> known{{row.value("mediaUri").toString(), afcMediaPath},
                                        {row.value("appsUri").toString(),
                                         row.value("appsPath").toString()},
                                        {row.value("cameraUri").toString(),
                                         row.value("cameraPath").toString()}};
    for (auto it = known.cbegin(); it != known.cend(); ++it) {
        if (it.key().isEmpty())
            continue;
        if (it.value().isEmpty())
            group.pending.insert(it.key());
        else
            group.mountedPaths.insert(it.key(), it.value());
    }
    if (group.pending.isEmpty()) {
        const QString stagingPath = afcStagingPath(
            QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation), identity);
        const bool staged = materializeAfcStaging(stagingPath, row.value("mediaPath").toString(),
                                                  row.value("appsPath").toString());
        if (staged)
            m_afcStaging.insert(stagingPath);
        emit mounted(identity, staged ? stagingPath : row.value("path").toString(), identity, {});
        return;
    }
    m_afcMounts.insert(identity, group);
    m_mounting.insert(identity, {identity, {}});
    emit mountingChanged();
    for (const QString &pending : group.pending)
        startGvfsMount(pending, name);
}

void Places::finishGvfsMount(const QString &uri, const QString &path, const QString &error,
                             quint64 request) {
    if (m_gvfsMountRequests.value(uri) != request)
        return; // A late answer to an earlier try; a retry owns the row now.
    m_gvfsMountRequests.remove(uri);
    // An Apple device's pair answers once, when both volumes have.
    for (auto it = m_afcMounts.begin(); it != m_afcMounts.end(); ++it) {
        if (!it->pending.contains(uri))
            continue;
        it->pending.remove(uri);
        if (error.isEmpty() && !path.isEmpty())
            it->mountedPaths.insert(uri, path);
        else if (!error.isEmpty() && !it->errors.contains(error))
            it->errors << error;
        if (!it->pending.isEmpty())
            return;
        const QString identity = it.key();
        const AfcGroupRequest group = it.value();
        m_afcMounts.erase(it);
        m_mounting.remove(identity);
        emit mountingChanged();
        refresh();
        QString mediaPath, appsPath;
        for (auto mounted = group.mountedPaths.cbegin(); mounted != group.mountedPaths.cend();
             ++mounted) {
            if (QUrl(mounted.key()).port() == 3)
                appsPath = mounted.value();
            else if (QUrl(mounted.key()).scheme() == "afc" || mediaPath.isEmpty())
                mediaPath = mounted.value();
        }
        const QString stagingPath = afcStagingPath(
            QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation), identity);
        const bool staged = materializeAfcStaging(stagingPath, mediaPath, appsPath);
        if (staged)
            m_afcStaging.insert(stagingPath);
        if (!group.errors.isEmpty())
            emit failed(tr("Couldn't mount %1: %2").arg(group.name, group.errors.join("; ")));
        // Half a device still opens: what mounted is in the staging
        // folder, and the failure above says what to fix for the rest.
        emit mounted(identity, staged ? stagingPath : QString(), identity, {});
        return;
    }
    QString name;
    for (const QVariant &d : m_devices)
        if (d.toMap().value("identity").toString() == uri)
            name = d.toMap().value("name").toString();
    m_mounting.remove(uri);
    emit mountingChanged();
    refresh();
    if (!error.isEmpty())
        emit failed(tr("Couldn't mount %1: %2").arg(name.isEmpty() ? QUrl(uri).host() : name, error));
    emit mounted(uri, error.isEmpty() ? path : QString(), uri, {});
}

bool Places::startGvfsRelease(const QString &path, const QString &name, bool ejecting) {
    GMount *found = nullptr;
    GVolumeMonitor *monitor = g_volume_monitor_get();
    GList *mounts = g_volume_monitor_get_mounts(monitor);
    for (GList *item = mounts; item && !found; item = item->next) {
        auto *mount = static_cast<GMount *>(item->data);
        GFile *root = g_mount_get_root(mount);
        char *mountPath = root ? g_file_get_path(root) : nullptr;
        if (mountPath && path == QString::fromUtf8(mountPath))
            found = static_cast<GMount *>(g_object_ref(mount));
        g_free(mountPath);
        if (root)
            g_object_unref(root);
    }
    g_list_free_full(mounts, g_object_unref);
    g_object_unref(monitor);
    if (!found)
        return false;
    auto *request = new GvfsRequest{this, {}, name, path, ejecting, ++m_gvfsRequest};
    m_gvfsReleaseRequests.insert(path, request->id);
    request->operation = g_mount_operation_new();
    if (ejecting)
        g_mount_eject_with_operation(found, G_MOUNT_UNMOUNT_NONE, request->operation, nullptr,
                                     gvfsReleased, request);
    else
        g_mount_unmount_with_operation(found, G_MOUNT_UNMOUNT_NONE, request->operation, nullptr,
                                       gvfsReleased, request);
    g_object_unref(found);
    return true;
}

void Places::ejectGvfs(const QVariantMap &drive) {
    const QString identity = drive.value("identity").toString();
    const QString path = drive.value("path").toString();
    const QString release = drive.value("release").toString();
    if (release.isEmpty() || path.isEmpty() || m_releasingRoots.contains(path))
        return;
    const bool appleDevice = !drive.value("mediaUri").toString().isEmpty()
                             || !drive.value("appsUri").toString().isEmpty()
                             || !drive.value("cameraUri").toString().isEmpty();
    if (!appleDevice) {
        leave(path);
        m_releasingRoots.insert(path);
        if (!startGvfsRelease(path, drive.value("name").toString(), release == "eject")) {
            m_releasingRoots.remove(path);
            refresh();
        }
        return;
    }
    // Both mounts let go together, and the staging folder with them.
    QStringList mountPaths;
    for (const QString &mountPath :
         {drive.value("mediaPath").toString(), drive.value("appsPath").toString(),
          drive.value("cameraPath").toString()})
        if (!mountPath.isEmpty() && !mountPaths.contains(mountPath))
            mountPaths << mountPath;
    if (mountPaths.isEmpty() || m_afcReleases.contains(identity))
        return;
    leave(path);
    m_releasingRoots.insert(path);
    AfcGroupRequest group;
    group.name = drive.value("name").toString();
    group.ejecting = release == "eject";
    for (const QString &mountPath : mountPaths) {
        leave(mountPath);
        m_releasingRoots.insert(mountPath);
        group.pending.insert(mountPath);
    }
    m_afcReleases.insert(identity, group);
    for (const QString &mountPath : mountPaths)
        if (!startGvfsRelease(mountPath, group.name, group.ejecting))
            finishGvfsRelease(mountPath, group.name, group.ejecting, {},
                              m_gvfsReleaseRequests.value(mountPath));
}

void Places::finishGvfsRelease(const QString &path, const QString &name, bool ejecting,
                               const QString &error, quint64 request) {
    if (m_gvfsReleaseRequests.contains(path) && m_gvfsReleaseRequests.value(path) != request)
        return;
    m_gvfsReleaseRequests.remove(path);
    m_releasingRoots.remove(path);
    for (auto it = m_afcReleases.begin(); it != m_afcReleases.end(); ++it) {
        if (!it->pending.contains(path))
            continue;
        it->pending.remove(path);
        if (!error.isEmpty() && !it->errors.contains(error))
            it->errors << error;
        if (!it->pending.isEmpty())
            return;
        const QString identity = it.key();
        const AfcGroupRequest group = it.value();
        m_afcReleases.erase(it);
        const QString stagingPath = afcStagingPath(
            QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation), identity);
        m_releasingRoots.remove(stagingPath);
        if (group.errors.isEmpty()) {
            removeAfcStaging(stagingPath);
            m_afcStaging.remove(stagingPath);
        }
        refresh();
        if (!group.errors.isEmpty())
            emit failed(group.ejecting
                            ? tr("Couldn't eject %1: %2").arg(group.name, group.errors.join("; "))
                            : tr("Couldn't unmount %1: %2").arg(group.name, group.errors.join("; ")));
        return;
    }
    refresh();
    if (!error.isEmpty())
        emit failed(ejecting ? tr("Couldn't eject %1: %2").arg(name, error)
                             : tr("Couldn't unmount %1: %2").arg(name, error));
}

QList<Places::Mount> Places::mountsForDisks(const QList<Disk> &disks, const QList<Mount> &mounted,
                                            const QString &systemDevice) {
    // Later entries in /proc/self/mountinfo cover earlier ones at the same path.
    QHash<QString, Mount> byRoot;
    for (const Mount &m : mounted)
        byRoot.insert(QDir::cleanPath(m.root), m);
    auto isMountedDevice = [&](const QString &device) {
        return std::any_of(mounted.begin(), mounted.end(),
                           [&](const Mount &m) { return sameDevice(m.device, device); });
    };

    QList<std::pair<QString, QString>> handled;
    auto markHandled = [&](const QStringList &roots, const QString &device) {
        for (const QString &r : roots)
            handled.append({QDir::cleanPath(r), device});
    };
    auto isHandled = [&](const QString &root, const QString &device) {
        return std::any_of(handled.begin(), handled.end(), [&](const auto &entry) {
            return entry.first == root && (entry.second.isEmpty() || sameDevice(entry.second, device));
        });
    };

    QList<Mount> mounts;
    QList<Mount> unmounted;
    for (const Disk &disk : disks) {
        // Fall back to whole-disk mount lists when a test constructs a Disk
        // directly without per-volume metadata.
        const bool hasVolumes = !disk.volumes.isEmpty();
        QList<Disk::Volume> volumes = disk.volumes;
        if (!hasVolumes && !disk.mounts.isEmpty()) {
            Disk::Volume fallback;
            fallback.block = disk.filesystems.value(0);
            fallback.label = disk.label;
            fallback.mounts = disk.mounts;
            volumes << fallback;
        }
        const bool diskHoldsSystem = Disks::holdsSystem(disk);
        if (disk.hintIgnore || disk.device.isEmpty() || (!hasVolumes && diskHoldsSystem)) {
            for (const Disk::Volume &volume : volumes)
                markHandled(volume.mounts, volume.device);
            markHandled(disk.mounts, {});
            continue;
        }
        // A disk that holds the system (e.g. a dual-boot NVMe) may still list
        // its non-system partitions, but can never be ejected as a whole.
        const bool ejectable = !diskHoldsSystem && (disk.canPowerOff || disk.ejectable);

        int unlabeledCount = 0;
        for (const Disk::Volume &volume : volumes) {
            if (!volume.hintIgnore && !isSystemVolume(volume, systemDevice) && volume.label.isEmpty())
                ++unlabeledCount;
        }

        for (Disk::Volume volume : volumes) {
            if (volume.hintIgnore || isSystemVolume(volume, systemDevice)) {
                markHandled(volume.mounts, volume.device);
                continue;
            }
            // An APFS container mounts through apfs-fuse, which udisks
            // knows nothing about: its mount is in the mount table
            // under the same device, and that is where it lives.
            if (volume.type == QStringLiteral("apfs") && volume.mounts.isEmpty())
                for (const Mount &mountedMount : mounted)
                    if (sameDevice(mountedMount.device, volume.device))
                        volume.mounts << mountedMount.root;
            if (volume.mounts.isEmpty()) {
                if (volume.block.isEmpty() || !isBlockDevice(volume.device) || isMountedDevice(volume.device))
                    continue;
                QString label = volume.label;
                if (label.isEmpty() && unlabeledCount == 1) {
                    const QString hardware = Disks::name(disk);
                    if (!disk.model.isEmpty()
                        || (!disk.vendor.isEmpty() && hardware != QFileInfo(disk.device).fileName()
                            && hardware != disk.label))
                        label = hardware;
                }
                Mount entry{QString(), volume.device, volume.type, label};
                entry.total = volume.size > 0 ? volume.size : -1;
                entry.diskName = Disks::name(disk);
                entry.diskSize = disk.size;
                entry.identity = disk.identity;
                entry.disk = Disks::activityKey(disk);
                entry.filesystem = volume.block;
                entry.volumeKey = volumeKeyFor(volume);
                unmounted << entry;
                continue;
            }
            QStringList candidates = volume.mounts;
            // Shortest path first, so a partition mounted twice is listed at its top.
            std::sort(candidates.begin(), candidates.end(),
                      [](const QString &a, const QString &b) { return a.size() < b.size(); });
            for (const QString &rawRoot : candidates) {
                const QString root = QDir::cleanPath(rawRoot);
                const auto it = byRoot.constFind(root);
                if (it == byRoot.cend())
                    continue;
                Mount mount = it.value();
                mount.root = root;
                if (mount.device.isEmpty())
                    mount.device = volume.device.isEmpty() ? disk.device : volume.device;
                // Do not attach this disk's release action when another block
                // device is mounted on top of the same path.
                if (!volume.device.isEmpty() && !sameDevice(volume.device, mount.device))
                    continue;
                if (!isPhysicalMount(root, mount.device, mount.type))
                    continue;
                // Prefer this partition's own filesystem label. When unlabeled,
                // keep human-named mount points (like /mnt/archive) as their
                // folder name, and replace udisks's UUID automount folder with
                // the drive's model name.
                QString label = !volume.label.isEmpty() ? volume.label : mount.label;
                if (label.isEmpty() && !volume.uuid.isEmpty()
                    && QFileInfo(root).fileName().compare(volume.uuid, Qt::CaseInsensitive) == 0)
                    label = Disks::name(disk);
                mount.label = label;
                if (volume.type == QStringLiteral("apfs")) {
                    // apfs-fuse is read-only and the mount table calls
                    // it fuse.*; the row keeps the filesystem's name.
                    mount.type = volume.type;
                    mount.readOnly = true;
                }
                if (mount.total < 0 && volume.size > 0)
                    mount.total = volume.size;
                mount.diskName = Disks::name(disk);
                mount.diskSize = disk.size;
                mount.canEject = ejectable;
                mount.canUnmount = !volume.block.isEmpty() || (!diskHoldsSystem && !disk.filesystems.isEmpty());
                mount.identity = disk.identity;
                mount.disk = Disks::activityKey(disk);
                mount.filesystem = volume.block;
                mount.volumeKey = volumeKeyFor(volume);
                mount.mounts = ejectable ? disk.mounts : volume.mounts;
                mounts << mount;
                markHandled(volume.mounts, mount.device);
                break;
            }
        }
    }

    // Keep eligible local block mounts without a UDisks drive association
    // (e.g. LVM logical volumes or mdraid data arrays) as navigation-only rows.
    QList<Mount> extra = mounted;
    std::sort(extra.begin(), extra.end(),
              [](const Mount &a, const Mount &b) { return a.root.size() < b.root.size(); });
    for (Mount mount : extra) {
        const QString root = QDir::cleanPath(mount.root);
        mount.root = root;
        const auto top = byRoot.constFind(root);
        if (top == byRoot.cend() || !sameDevice(top->device, mount.device))
            continue;
        if (!isPhysicalMount(root, mount.device, mount.type)
            || (!systemDevice.isEmpty() && sameDevice(mount.device, systemDevice))
            || isHandled(root, mount.device))
            continue;
        mount.canEject = false;
        mount.canUnmount = false;
        mount.identity.clear();
        mount.disk.clear();
        mount.filesystem.clear();
        mount.volumeKey.clear();
        mount.mounts.clear();
        mounts << mount;
    }
    mounts.append(unmounted);
    return mounts;
}

QList<Places::Mount> Places::readMounts() {
    const QList<Disk> disks = Disks::instance()->list();
    const QString systemDevice = QString::fromUtf8(QStorageInfo::root().device());

    // Resolve stacked mounts from the full mount table first, so a covering
    // non-physical mount (tmpfs, network share) hides the block device beneath
    // it without calling statvfs() on the covering mount.
    const auto volumes = QStorageInfo::mountedVolumes();
    QHash<QString, qsizetype> topmost;
    for (qsizetype i = 0; i < volumes.size(); ++i)
        topmost.insert(QDir::cleanPath(volumes.at(i).rootPath()), i);

    QList<Mount> mounted;
    for (qsizetype i = 0; i < volumes.size(); ++i) {
        const QStorageInfo &v = volumes.at(i);
        const QString root = QDir::cleanPath(v.rootPath());
        if (topmost.value(root) != i)
            continue;
        const QString device = QString::fromUtf8(v.device());
        const QString type = QString::fromUtf8(v.fileSystemType());
        // Skip pseudo, non-block and system mounts before calling
        // isReady()/bytesAvailable(), so a network filesystem cannot
        // hold up the sidebar.
        if (!isPhysicalMount(root, device, type) || !v.isValid() || !v.isReady())
            continue;
        Mount mount{root, device, type, v.name()};
        // A read-only medium (an installer image, a DVD) has nothing
        // free to speak of; it says nothing rather than "0 B free".
        mount.readOnly = v.isReadOnly();
        mount.free = v.isReadOnly() ? -1 : v.bytesAvailable();
        mount.total = v.bytesTotal() > 0 ? v.bytesTotal() : -1;
        mounted << mount;
    }
    return mountsForDisks(disks, mounted, systemDevice);
}

void Places::refreshDevices() {
    // One reading at a time: a filesystem that hangs holds up only the
    // next reading, never a pile of them, and never the window.
    if (m_mounts.isRunning()) {
        m_rereadMounts = true;
        return;
    }
    // In a pool that's never torn down: Qt's own waits for its work on the
    // way out, and a filesystem that never answers would then keep Folio
    // from quitting.
    static QThreadPool *const pool = new QThreadPool;
    m_mounts.setFuture(QtConcurrent::run(pool, &Places::readMounts));
}

void Places::mountsRead() {
    QList<Mount> mounts = m_mounts.result();
    QVariantList devices = physicalDrives(mounts);
    if (m_realHome) {
        const QVariantList gvfs = readGvfsDevices();
        devices += gvfs;
        QSet<QString> usbSerials;
        for (const QVariant &row : gvfs) {
            const QString serial = androidSerial(row.toMap().value("uri").toString());
            if (!serial.isEmpty())
                usbSerials.insert(serial);
        }
        devices += readAdbWirelessDevices(usbSerials);
        // The cable row offers WiFi pairing while the phone
        // advertises it, so setup happens plugged in, once.
        if (!m_adbPairingEndpoint.isEmpty())
            for (QVariant &row : devices) {
                QVariantMap map = row.toMap();
                if (map.value("uri").toString().startsWith(QStringLiteral("mtp://"))) {
                    map.insert("pairEndpoint", m_adbPairingEndpoint);
                    row = map;
                }
            }
    }
    if (devices != m_devices) {
        m_devices = devices;
        emit changed();
    }
    if (std::exchange(m_rereadMounts, false))
        refreshDevices();
}

void Places::leave(const QString &root) {
    emit releasing(root);
    // The process's own working directory follows the folder shown, and
    // would hold the drive too.
    if (const QString here = QDir::currentPath(); here == root || here.startsWith(root + "/"))
        QDir::setCurrent(m_home);
}

void Places::eject(const QString &path, const QString &expectedIdentity) {
    QVariantMap drive;
    for (const QVariant &d : m_devices) {
        if (d.toMap().value("path").toString() == path) {
            drive = d.toMap();
            break;
        }
    }
    if (isGvfsDeviceUri(expectedIdentity)
        && drive.value("identity").toString() == expectedIdentity) {
        ejectGvfs(drive);
        return;
    }
    if (expectedIdentity.startsWith(QStringLiteral("adb-wireless://"))
        && drive.value("identity").toString() == expectedIdentity) {
        ejectAdbWireless(drive);
        return;
    }
    const QString release = drive.value("release").toString();
    const QString identity = drive.value("identity").toString();
    if (release.isEmpty() || identity.isEmpty() || identity != expectedIdentity
        || m_releasingRoots.contains(path) || m_releasingIdentities.contains(identity))
        return;
    const bool ejecting = release == "eject";
    const QString name = drive.value("name").toString();
    const QString selectedFilesystem = drive.value("filesystem").toString();
    const bool mountingDisk = std::any_of(m_mounting.cbegin(), m_mounting.cend(),
                                          [&](const MountingEntry &e) { return e.identity == identity; });
    if (ejecting ? mountingDisk : m_mounting.contains(selectedFilesystem))
        return;
    const QStringList roots = drive.value("mounts").toStringList().isEmpty() ? QStringList{path}
                                                                             : drive.value("mounts").toStringList();
    if (ejecting && std::any_of(roots.begin(), roots.end(), [&](const QString &r) { return m_releasingRoots.contains(r); }))
        return;
    for (const QString &root : roots)
        leave(root);
    if (ejecting)
        m_releasingIdentities.insert(identity);
    else
        m_releasingRoots.insert(path);

    const auto disks = Disks::instance();
    auto *watcher = new QFutureWatcher<QString>(this);
    // Keep the app alive until the release finishes, dropped on the UI thread.
    auto running = std::make_shared<QEventLoopLocker>();
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, path, identity, name, ejecting, running] {
        Q_UNUSED(running);
        const QString error = watcher->result();
        watcher->deleteLater();
        if (ejecting)
            m_releasingIdentities.remove(identity);
        else
            m_releasingRoots.remove(path);
        refresh();
        if (!error.isEmpty())
            emit failed(ejecting ? tr("Couldn't eject %1: %2").arg(name, error)
                                 : tr("Couldn't unmount %1: %2").arg(name, error));
    });
    const bool apfs = drive.value("type").toString() == QStringLiteral("apfs");
    watcher->setFuture(QtConcurrent::run([disks, path, identity, selectedFilesystem, ejecting, apfs] {
        if (apfs && !ejecting)
            return unmountApfs(path);
        auto currentDisk = [&](bool forbidSystem) -> std::optional<Disk> {
            const std::optional<Disk> fresh = disks->diskWithId(identity);
            if (!fresh || (forbidSystem && Disks::holdsSystem(*fresh)))
                return std::nullopt;
            return fresh;
        };
        const std::optional<Disk> disk = currentDisk(ejecting);
        if (!disk)
            return Places::tr("The drive was changed or removed.");
        if (ejecting) {
            // Unmount nested children before their parent mount points, and
            // re-verify identity and system-disk status before each step.
            QStringList filesystems = disk->filesystems;
            if (!disk->volumes.isEmpty()) {
                QHash<QString, qsizetype> depth;
                for (const Disk::Volume &v : disk->volumes) {
                    qsizetype longest = 0;
                    for (const QString &m : v.mounts)
                        longest = std::max(longest, QDir::cleanPath(m).size());
                    depth.insert(v.block, longest);
                }
                std::stable_sort(filesystems.begin(), filesystems.end(),
                                 [&](const QString &a, const QString &b) { return depth.value(a) > depth.value(b); });
            }
            for (qsizetype i = 0; i < filesystems.size(); ++i) {
                const QString &filesystem = filesystems.at(i);
                if (i > 0) {
                    const std::optional<Disk> fresh = currentDisk(true);
                    if (!fresh)
                        return Places::tr("The drive was changed or removed.");
                    if (!fresh->filesystems.contains(filesystem))
                        continue;
                }
                if (const QString error = disks->unmount(filesystem); !error.isEmpty())
                    return error;
            }
            for (const QString &encrypted : disk->unlocked) {
                const std::optional<Disk> fresh = currentDisk(true);
                if (!fresh)
                    return Places::tr("The drive was changed or removed.");
                if (!fresh->unlocked.contains(encrypted))
                    continue;
                if (const QString error = disks->lock(encrypted); !error.isEmpty())
                    return error;
            }
            const std::optional<Disk> ready = currentDisk(true);
            if (!ready)
                return Places::tr("The drive was changed or removed.");
            return disks->eject(*ready);
        }
        // Unmount only the filesystem selected by this row (never sibling
        // partitions on the same non-ejectable disk, and never a system mount).
        const QString clean = QDir::cleanPath(path);
        for (const Disk::Volume &volume : disk->volumes) {
            if (!selectedFilesystem.isEmpty() && volume.block != selectedFilesystem)
                continue;
            const bool matches = std::any_of(volume.mounts.begin(), volume.mounts.end(),
                                             [&](const QString &m) { return QDir::cleanPath(m) == clean; });
            if (matches && !volume.block.isEmpty()) {
                if (isSystemVolume(volume, {}))
                    return Places::tr("The drive was changed or removed.");
                return disks->unmount(volume.block);
            }
        }
        if (disk->volumes.isEmpty()) {
            if (Disks::holdsSystem(*disk))
                return Places::tr("The drive was changed or removed.");
            if (!selectedFilesystem.isEmpty() && disk->filesystems.contains(selectedFilesystem))
                return disks->unmount(selectedFilesystem);
            for (qsizetype i = 0; i < disk->mounts.size() && i < disk->filesystems.size(); ++i)
                if (QDir::cleanPath(disk->mounts.at(i)) == clean)
                    return disks->unmount(disk->filesystems.at(i));
            if (disk->filesystems.size() == 1)
                return disks->unmount(disk->filesystems.first());
        }
        return QString();
    }));
}

QVariantMap Places::mounting() const {
    QVariantMap map;
    for (auto it = m_mounting.cbegin(); it != m_mounting.cend(); ++it)
        map.insert(it.key(), QVariantMap{{"identity", it.value().identity}, {"volumeKey", it.value().volumeKey}});
    return map;
}

void Places::mount(const QString &volume, const QString &expectedIdentity, const QString &expectedVolumeKey) {
    if (volume.isEmpty())
        return;
    if (isGvfsDeviceUri(volume)) {
        mountGvfs(volume);
        return;
    }
    if (volume.startsWith(QStringLiteral("adb-wireless://"))) {
        mountAdbWireless(volume);
        return;
    }
    if (m_mounting.contains(volume)) {
        // Join an in-flight mount only for the same disk and filesystem; a
        // stale menu for a replaced disk or reused dm-N resolves empty.
        const MountingEntry active = m_mounting.value(volume);
        const bool sameIdentity = expectedIdentity.isEmpty() || active.identity == expectedIdentity;
        const bool sameVolume = expectedVolumeKey.isEmpty() || active.volumeKey == expectedVolumeKey;
        if (!sameIdentity || !sameVolume)
            emit mounted(volume, {}, expectedIdentity, expectedVolumeKey);
        return;
    }

    QVariantMap drive;
    QString alreadyAt;
    QString alreadyIdentity;
    QString alreadyVolumeKey;
    bool replaced = false;
    for (const QVariant &d : m_devices) {
        const QVariantMap row = d.toMap();
        if (row.value("volume").toString() == volume) {
            drive = row;
            break;
        }
        if (row.value("filesystem").toString() == volume && !row.value("path").toString().isEmpty()) {
            const QString rowIdentity = row.value("identity").toString();
            const QString rowVolumeKey = row.value("volumeKey").toString();
            const bool sameIdentity = expectedIdentity.isEmpty() || rowIdentity == expectedIdentity;
            const bool sameVolume = expectedVolumeKey.isEmpty() || rowVolumeKey == expectedVolumeKey;
            if (sameIdentity && sameVolume) {
                alreadyAt = row.value("path").toString();
                alreadyIdentity = rowIdentity;
                alreadyVolumeKey = rowVolumeKey;
            } else {
                replaced = true;
            }
        }
    }
    if (drive.isEmpty()) {
        if (!alreadyAt.isEmpty()) {
            emit mounted(volume, alreadyAt, expectedIdentity.isEmpty() ? alreadyIdentity : expectedIdentity,
                         expectedVolumeKey.isEmpty() ? alreadyVolumeKey : expectedVolumeKey);
            return;
        }
        if (replaced) {
            emit mounted(volume, {}, expectedIdentity, expectedVolumeKey);
            return;
        }
        emit failed(tr("%1 is no longer there.").arg(QFileInfo(volume).fileName()));
        emit mounted(volume, {}, expectedIdentity, expectedVolumeKey);
        refresh();
        return;
    }

    const QString identity = drive.value("identity").toString();
    const QString volumeKey = drive.value("volumeKey").toString();
    const QString activityKey = drive.value("disk").toString().isEmpty() ? identity : drive.value("disk").toString();
    const QString name = drive.value("name").toString().isEmpty()
                             ? QFileInfo(volume).fileName()
                             : drive.value("name").toString();
    if (identity.isEmpty()
        || (!expectedIdentity.isEmpty() && identity != expectedIdentity)
        || (!expectedVolumeKey.isEmpty() && volumeKey != expectedVolumeKey)
        || m_releasingIdentities.contains(identity)) {
        emit mounted(volume, {}, expectedIdentity.isEmpty() ? identity : expectedIdentity,
                     expectedVolumeKey.isEmpty() ? volumeKey : expectedVolumeKey);
        return;
    }

    // Serialize against exclusive disk writes (format / burn) on the same
    // physical disk using a whole-disk key that survives formatting.
    auto hold = std::make_shared<Disks::Hold>(Disks::acquire(activityKey, Disks::Activity::Mount));
    if (!*hold) {
        emit failed(tr("Couldn't mount %1: %2").arg(name, Disks::tr("Something is still using it.")));
        emit mounted(volume, {}, identity, volumeKey);
        return;
    }

    m_mounting.insert(volume, {identity, volumeKey});
    emit mountingChanged();

    struct MountResult {
        QString root;
        QString error;
    };

    const auto disks = Disks::instance();
    auto *watcher = new QFutureWatcher<MountResult>(this);
    // Keep the app alive until the mount finishes, dropped on the UI thread.
    auto running = std::make_shared<QEventLoopLocker>();
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, volume, identity, volumeKey, name, running, hold] {
        Q_UNUSED(running);
        Q_UNUSED(hold);
        const MountResult result = watcher->result();
        watcher->deleteLater();
        m_mounting.remove(volume);
        emit mountingChanged();
        refresh();
        if (!result.error.isEmpty()) {
            emit failed(tr("Couldn't mount %1: %2").arg(name, result.error));
            emit mounted(volume, {}, identity, volumeKey);
        } else {
            emit mounted(volume, result.root, identity, volumeKey);
        }
    });

    watcher->setFuture(QtConcurrent::run([disks, volume, identity, volumeKey, name]() -> MountResult {
        auto findVolume = [&](const Disk &disk) -> std::optional<Disk::Volume> {
            for (const Disk::Volume &v : disk.volumes)
                if (v.block == volume && (volumeKey.isEmpty() || volumeKeyFor(v) == volumeKey))
                    return v;
            return std::nullopt;
        };

        const std::optional<Disk> disk = disks->diskWithId(identity);
        if (!disk || disk->hintIgnore)
            return {{}, Places::tr("The drive was changed or removed.")};
        const std::optional<Disk::Volume> vol = findVolume(*disk);
        if (!vol || vol->hintIgnore)
            return {{}, Places::tr("The drive was changed or removed.")};
        // Already mounted since the last sidebar refresh: open it directly.
        if (!vol->mounts.isEmpty())
            return {shortestMount(vol->mounts), {}};

        // APFS (a Hackintosh or Mac drive) has no udisks driver:
        // apfs-fuse opens it read-only, and the banner says so.
        if (vol->type == QStringLiteral("apfs")) {
            const auto mounted = mountApfs(vol->device,
                                           vol->label.isEmpty() ? name : vol->label);
            return {mounted.first, mounted.second};
        }

        QString mountPoint;
        if (const QString error = disks->mount(volume, &mountPoint); !error.isEmpty()) {
            // A filesystem that won't mount writable (a dirty NTFS
            // volume, say) may still open read-only; the pane says so
            // and offers to force write. Only when that fails too is
            // the first error the one worth showing.
            if (!mountRetryReadOnly(error)
                || !disks->mount(volume, &mountPoint, {QStringLiteral("ro")}).isEmpty())
                return {{}, error};
        }
        mountPoint = mountPoint.isEmpty() ? QString() : QDir::cleanPath(mountPoint);
        // If udisks answered AlreadyMounted without a path (or a fake didn't
        // populate mountPoint directly), read back where the volume landed.
        if (mountPoint.isEmpty()) {
            if (const std::optional<Disk> after = disks->diskWithId(identity)) {
                if (const std::optional<Disk::Volume> mountedVol = findVolume(*after))
                    mountPoint = shortestMount(mountedVol->mounts);
            }
        }
        return {mountPoint, {}};
    }));
}
