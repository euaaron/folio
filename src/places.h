#pragma once

#include <QFutureWatcher>
#include <QHash>
#include <QList>
#include <QMap>
#include <QObject>
#include <QProcess>
#include <QPair>
#include <QSet>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>

struct Disk;

struct FolioBookmark {
    QString uri;
    QString localPath;
    QString label;
};

// The sidebar's own rows: the user's places, pinned folders, views and
// drives (plugins add the rest). Each list is small, so it is handed to QML
// as plain maps rather than a model.
class Places : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString home READ home CONSTANT)
    Q_PROPERTY(QVariantList places READ places NOTIFY changed)
    Q_PROPERTY(QVariantList pinned READ pinned NOTIFY changed)
    Q_PROPERTY(QVariantList views READ views NOTIFY changed)
    Q_PROPERTY(QVariantList devices READ devices NOTIFY changed)
    Q_PROPERTY(QVariantMap mounting READ mounting NOTIFY mountingChanged)

public:
    // `home` is overridable for tests; the real home also consults the XDG
    // user-dirs, so renamed or translated folders are found.
    explicit Places(const QString &home = {}, QObject *parent = nullptr);
    ~Places() override;

    QString home() const { return m_home; }
    QVariantList places() const { return m_places; }
    QVariantList pinned() const { return m_pinned; }
    QVariantList views() const { return m_views; }
    QVariantList devices() const { return m_devices; }
    QVariantMap mounting() const;

    Q_INVOKABLE void refresh();

    // Pins live in Folio's own JSON bookmark file. On first use, existing GTK
    // bookmarks are imported without changing the source. Returns an empty
    // string, or why it couldn't be pinned. Unpinning emits `failed` if Folio's
    // bookmark file couldn't be saved.
    Q_INVOKABLE QString pin(const QString &path);
    Q_INVOKABLE void unpin(const QString &path);
    Q_INVOKABLE bool isPinned(const QString &path) const;
    // Moves a pin to the row occupied by another pin.
    Q_INVOKABLE bool movePin(const QString &path, const QString &destination);

    // Home's folders can be left out of its section (Hide in the sidebar's
    // menu) and put back (Show in Home in the folder's own menu, in home).
    // Kept by name in ~/.config/folio/hidden-in-home, a JSON array.
    Q_INVOKABLE void hideFromHome(const QString &path);
    Q_INVOKABLE void showInHome(const QString &path);
    Q_INVOKABLE bool hiddenFromHome(const QString &path) const;
    // A folder renamed: its pin (and pins under it), or its place among those
    // hidden from Home, follows it to its new name. Saving either failing says
    // so (failed).
    Q_INVOKABLE void renamed(const QString &from, const QString &to);

    // Lets go of the drive at `path`: ejects it when it can be (so a stick
    // or card is safe to pull out), otherwise unmounts it. Off the UI
    // thread, through UDisks; `failed` says why when it can't.
    Q_INVOKABLE void eject(const QString &path, const QString &expectedIdentity);
    // Whatever shows a folder on the drive mounted at `root` leaves it,
    // before the drive is let go of or changed.
    Q_INVOKABLE void leave(const QString &root);
    // Mounts the drive that's listed but not mounted yet (its row's "volume",
    // its udisks filesystem object path). Off the UI thread, through UDisks,
    // which asks polkit for a password when the drive needs one; `mounted`
    // says where it landed, `failed` why it couldn't.
    Q_INVOKABLE void mount(const QString &volume, const QString &expectedIdentity = {},
                           const QString &expectedVolumeKey = {});
    // The Devices row whose root is `path` (a drive's mount point, a
    // phone's, an Apple device's staging folder), or empty. The folder
    // menu asks, so Device Info shows on empty space in a device root.
    Q_INVOKABLE QVariantMap deviceAt(const QString &path) const;
    // Reads a Devices row's info (its partitions, their sizes and free
    // space) off the UI thread — asking a phone can take its time —
    // and answers with `deviceInfoReady`. Nothing is mounted to measure
    // it: an unmounted partition says so instead of its free space.
    Q_INVOKABLE void requestDeviceInfo(const QVariantMap &row);
    // Controls an Android phone's screen with scrcpy, detached: the
    // phone keeps its screen on, or turns it off while controlled
    // (`screenOff`, the menu's Screen off entry). scrcpy missing,
    // or dying at once (USB debugging off, this computer not yet
    // authorized on the phone), says so through `failed`.
    Q_INVOKABLE void controlDevice(const QVariantMap &row, bool screenOff);
    // Asks scrcpy which cameras the phone has (`--list-cameras`),
    // off the UI thread, and answers with `camerasReady` (the cached
    // list first, when there is one, so the submenu opens filled).
    Q_INVOKABLE void requestCameras(const QVariantMap &row);
    // Streams one of the phone's cameras into a v4l2loopback device
    // other apps see as a webcam (scrcpy's camera source), with a
    // preview window whose closing stops it, as does stopWebcam.
    // Video only for now. No loopback device, scrcpy missing, or
    // scrcpy dying at once says so through `failed`, with the
    // commands that set the loopback up when that's what's missing.
    Q_INVOKABLE void startWebcam(const QVariantMap &row, const QString &cameraId);
    Q_INVOKABLE void stopWebcam(const QVariantMap &row);
    Q_INVOKABLE bool webcamRunning(const QVariantMap &row) const;
    // One camera as `scrcpy --list-cameras` reports it: its id, which
    // way it faces, its largest size, and the frame rates it offers.
    // scrcpy doesn't name lenses, so neither does Folio.
    struct PhoneCamera {
        QString id;
        QString facing;
        QSize size;
        QList<int> fps;
    };
    static QList<PhoneCamera> parseListCameras(const QString &output);
    // Their submenu rows ({id, label}): "Back · 4080×3060", told
    // apart by camera id when facing and size alone collide.
    static QVariantList cameraRows(const QList<PhoneCamera> &cameras);
    // scrcpy's arguments to stream a camera to the loopback sink:
    // 16:9 up to 1920 wide at 30 fps, a preview window titled for
    // the phone. `--camera-ar`/`--max-size` rather than an explicit
    // size, so a phone without 1920x1080 still streams its closest.
    static QStringList webcamArguments(const QString &serial, const QString &name,
                                       const QString &cameraId, const QString &sink);
    // The v4l2loopback device to stream into, from /dev/videoN paths
    // and their card names: the first loopback not already in use,
    // never a real webcam. Empty when there is none.
    static QString v4l2Sink(const QMap<QString, QString> &devices,
                            const QSet<QString> &inUse);
    // Pairs wireless debugging with the 6-digit code the phone shows
    // (Depuração por Wi-Fi > Parear com código), then connects, so
    // the WiFi row, auto-mount and wireless Control Device follow.
    // The code goes to adb over stdin, never argv or a log. Answers
    // with `pairingFinished`.
    Q_INVOKABLE void pairAdb(const QString &endpoint, const QString &code);
    // The adb serial an MTP URI carries as its host's last part
    // (mtp://SAMSUNG_SAMSUNG_Android_RQCXA08VBFB/ -> RQCXA08VBFB),
    // or empty when the host doesn't end in one.
    static QString androidSerial(const QString &uri);
    // scrcpy's arguments for a phone: its serial when known, its
    // name as the window title, and the screen off when asked.
    static QStringList scrcpyArguments(const QString &serial, const QString &name,
                                       bool screenOff, QSize window = {});
    // The phone's display size from `adb shell wm size` (an override
    // size wins over the physical one), or empty.
    static QSize parseWmSize(const QString &output);
    // A window with the phone's aspect ratio fitting `screen` with
    // room to spare: a tiling window manager otherwise stretches
    // scrcpy wide and the phone pillarboxes in the middle.
    static QSize scrcpyWindowSize(QSize device, QSize screen);
    // An Android phone adb reaches over WiFi (wireless debugging):
    // its ip:port endpoint, the model adb reports, and the hardware
    // serial when Folio asked the phone for it (so the same phone on
    // USB, listed through MTP, isn't listed twice).
    struct AdbWireless {
        QString endpoint;
        QString model;
        QString serial;
    };
    // The wireless endpoints among `adb devices -l` lines (state
    // "device", serial an ip:port), with their models.
    static QList<AdbWireless> parseAdbDevices(const QString &output);
    // The connectable endpoints `adb mdns services` discovers
    // (_adb-tls-connect._tcp; pairing services are not connectable).
    static QStringList parseAdbMdns(const QString &output);
    // The pairing endpoints `adb mdns services` discovers
    // (_adb-tls-pairing._tcp, shown while the phone's pairing
    // dialog is open).
    static QStringList parseAdbPairing(const QString &output);
    // Their sidebar rows: mounted ones (adbfs FUSE at the runtime
    // mount point) first, then ones a click mounts. A phone whose
    // serial is already listed over USB MTP is left out — the cable
    // is the better transport, and one phone is one row.
    static QVariantList adbWirelessDevices(const QList<AdbWireless> &phones,
                                           const QSet<QString> &usbSerials,
                                           const QString &runtimeDir,
                                           const QSet<QString> &mountedEndpoints);
    // Where a wireless phone mounts read-write through adbfs:
    // <runtimeDir>/folio/adb/<endpoint>, made safe.
    static QString adbMountPoint(const QString &runtimeDir, const QString &endpoint);
    // adbfs's arguments to open the phone's primary storage there.
    static QStringList adbfsArguments(const QString &mountPoint);
    // The read-only physical device `path` sits on (its root or a folder
    // inside it), or empty: the pane's read-only banner asks. Only rows
    // udisks can remount count, so a phone never offers to force write.
    Q_INVOKABLE QVariantMap readOnlyDeviceAt(const QString &path) const;
    static QVariantMap readOnlyDevice(const QVariantList &devices, const QString &path);
    // Whether a failed mount is worth retrying read-only: a dirty or
    // otherwise unwriteable filesystem may still open that way, where
    // permission, busy and gone are answers read-only won't change.
    static bool mountRetryReadOnly(const QString &error);
    // Lets a read-only device go and mounts it again asking to write
    // anyway ("force", for a dirty NTFS volume), coming back to
    // `returnPath` through `remounted`; when forcing fails it mounts
    // read-only again and `failed` says why. Never done unasked: the
    // pane confirms first, as forcing can corrupt the volume.
    Q_INVOKABLE void forceWrite(const QVariantMap &row, const QString &returnPath);
    // Which kind of device a row is: "afc", "gvfs" (MTP/PTP), or
    // "physical" (a drive udisks knows).
    static QString deviceInfoKind(const QVariantMap &row);
    // One partition of a Device Info answer: its name, whole size and
    // free space (-1 when unknown), and a note when there is one
    // ("Not mounted", or why it couldn't be read).
    static QVariantMap partitionInfo(const QString &name, qint64 total, qint64 free,
                                     const QString &note = {}, qint64 diskSize = 0);
    // The used share of a partition (0..1) for Device Info's donut,
    // or -1 when total or free is unknown. Clamped: a filesystem may
    // report more free than its whole size (reserved blocks, quotas).
    static double usedFraction(qint64 total, qint64 free);
    // The Data volume's index in an APFS container, as `apfsutil`
    // lists them ("Volume 4" blocks with Role/Name lines), or -1 when
    // there is none to pick: the caller mounts volume 0 instead.
    static int apfsDataVolume(const QString &apfsutilOutput);
    // Where an APFS container mounts read-only:
    // <runtimeDir>/folio/apfs/<label>, label made safe. Not
    // /run/media/<user>: udisks owns that folder and the user may
    // only read it, so Folio cannot create a mount folder there.
    static QString apfsMountPoint(const QString &runtimeDir, const QString &label);

    struct Mount {
        Mount() = default;
        Mount(QString rootPath, QString devicePath, QString filesystemType, QString displayLabel)
            : root(std::move(rootPath)), device(std::move(devicePath)), type(std::move(filesystemType)),
              label(std::move(displayLabel)) {}

        QString root;
        QString device;
        QString type;
        QString label;
        // What UDisks can do with it and the bytes left on it for the user;
        // -1 when that isn't known.
        bool canEject = false;
        bool canUnmount = false;
        qint64 free = -1;
        // The partition's whole size, and the disk it sits on (its name
        // as udisks knows it, and its whole size), for Device Info.
        qint64 total = -1;
        QString diskName;
        qint64 diskSize = 0;
        QString identity;
        QString disk;
        QString filesystem;
        QString volumeKey;
        QStringList mounts;
        // Mounted read-only (a dirty NTFS volume Folio could only open
        // that way, an installer image…): the pane says so, and offers
        // to force write where udisks knows the filesystem.
        bool readOnly = false;
    };
    // Combines UDisks disks with mounted filesystem details (free space, type,
    // device path), skipping system and ignored disks/partitions while keeping
    // eligible unmatched local block mounts (such as LVM volumes) navigable.
    static QList<Mount> mountsForDisks(const QList<Disk> &disks, const QList<Mount> &mounted,
                                       const QString &systemDevice = {});
    // The physical drives among the mounts, one entry per partition:
    // removable and extra internal disks, never the system's own partitions.
    // Mounted drives say how they're let go of ("release": "eject", "unmount",
    // or empty when they can't be) and how much is free; unmounted filesystems
    // follow with an empty path, no release, and their UDisks "volume" to mount.
    static QVariantList physicalDrives(const QList<Mount> &mounts);

    // A phone or camera GVfs knows about (Android over MTP, an iPhone or
    // iPad over AFC, a camera over PTP): its activation-root URI, the name
    // GVfs gives it, and where it's mounted, if it is.
    struct GvfsVolume {
        QString uri;
        QString name;
        QString path;
        // GIO's themed icon names ("phone", "camera-photo"), if it gave any.
        QStringList icons;
        bool canEject = false;
        bool canUnmount = false;
    };
    // Whether a URI is one of those devices, rather than a server or a
    // local drive (which Devices already lists through UDisks).
    static bool isGvfsDeviceUri(const QString &uri);
    // Their sidebar rows, in the same shape as physicalDrives': mounted
    // ones first with how they're let go of, then unmounted ones with
    // their URI as "volume" to mount. One row per URI: GVfs also reports
    // shadow mounts of the same device, which are not separate rows. An
    // Apple device is one row for all its volumes — AFC app documents
    // (port 3), AFC media when GVfs offers it, and the same device as a
    // PTP camera (gphoto2), which is how its photos and storage size
    // are reached: its path is a staging folder under `runtimeDir`
    // holding Media and Apps links, and it keeps its "volume" while a
    // mount is still missing, so a click completes the set first.
    static QVariantList gvfsDevices(const QList<GvfsVolume> &volumes,
                                    const QString &runtimeDir = {});
    // The Apple device a URI belongs to, normalized so its AFC and
    // gphoto2 spellings match (afc://00008112-0016…/ is the camera
    // gphoto2://Apple_Inc._iPad_000081120016…/), or empty for a
    // device that isn't Apple's.
    static QString appleDeviceKey(const QString &uri);
    // The sidebar glyph: a camera for PTP, a phone for the rest, unless
    // GIO's own icon says the PTP device is a phone.
    static QString gvfsGlyph(const QString &uri, const QStringList &icons);
    // The device's own name from either AFC volume's: the documents
    // volume is "Documents on iPad", the device is the iPad.
    static QString afcDeviceName(const QString &name);
    // Where an Apple device's staging folder lives, and the links it
    // holds (link name -> mount root) for whichever volumes are mounted.
    static QString afcStagingPath(const QString &runtimeDir, const QString &uri);
    static QList<QPair<QString, QString>> afcStagingLinks(const QString &mediaPath,
                                                           const QString &appsPath);
    // A GVfs mount or release finished (called from GIO's callbacks).
    // `request` tells a late answer to an earlier try (the device was
    // unplugged and plugged back in) from the current one's.
    void finishGvfsMount(const QString &uri, const QString &path, const QString &error,
                         quint64 request);
    void finishGvfsRelease(const QString &path, const QString &name, bool ejecting,
                            const QString &error, quint64 request);

signals:
    void changed();
    // A drive is about to be let go of: whatever shows a folder on it
    // leaves, so Folio itself doesn't keep it busy.
    void releasing(const QString &root);
    void failed(const QString &message);
    void mountingChanged();
    // The drive on `volume` (with `identity` and `volumeKey`) finished mounting:
    // `root` is where it landed, or empty if mounting didn't complete with a mount point.
    void mounted(const QString &volume, const QString &root, const QString &identity,
                 const QString &volumeKey);
    // A requestDeviceInfo answer: {name, detail, partitions}.
    void deviceInfoReady(const QVariantMap &info);
    void pairingFinished(bool ok, const QString &message);
    // A requestCameras answer: the phone's serial and its camera
    // rows ({id, label}), empty when scrcpy found none.
    void camerasReady(const QString &serial, const QVariantList &cameras);
    // A webcam started or stopped; menus re-ask webcamRunning.
    void webcamChanged();
    // A forceWrite remount landed at `root`; panes that left for it may
    // come back to `returnPath` (the same folder, writable or not).
    void remounted(const QString &root, const QString &returnPath);

private:
    friend class PlacesDisksTests;
    void refreshPlaces();
    void refreshDevices();
    // The phones and cameras plugged in right now, through GVfs's volume
    // monitor. Empty when no backend knows any (no gvfs-afc, say), which
    // is how an iPad stays absent until its packages are installed.
    QVariantList readGvfsDevices();
    // Android phones adb reaches over WiFi right now: `adb devices`
    // for the connected ones, `adb mdns services` for ones nearby
    // that a paired `adb connect` can still reach (tried once per
    // endpoint per session — an unpaired phone needs its pairing
    // code, which only the person can give). Presence is the
    // trigger: a phone on the same network shows up within one
    // poll, no Bluetooth pairing needed for Folio to notice it.
    QVariantList readAdbWirelessDevices(const QSet<QString> &usbSerials);
    // The adb serial a Devices row carries: a wireless row's ip:port
    // endpoint, else the serial in an MTP row's URI.
    static QString rowSerial(const QVariantMap &row);
    void mountAdbWireless(const QString &identity);
    void ejectAdbWireless(const QVariantMap &drive);
    void mountGvfs(const QString &uri);
    void ejectGvfs(const QVariantMap &drive);
    // One GVfs mount/release, started; the finishes above aggregate an
    // Apple device's pair into the one row the sidebar asked about.
    void startGvfsMount(const QString &uri, const QString &name);
    bool startGvfsRelease(const QString &path, const QString &name, bool ejecting);
    // The staging folder made to match the mounts, links only: a stale
    // link is replaced, a real file in the way is left alone, and
    // cleaning up removes links themselves, never what they point at.
    // The folder is left read-only so its links can't be pasted over
    // or deleted from inside Folio.
    bool materializeAfcStaging(const QString &stagingPath, const QString &mediaPath,
                               const QString &appsPath);
    void removeAfcStaging(const QString &stagingPath);
    // GIO's volume-monitor callbacks, in places.cpp.
    static void gvfsChanged(void *monitor, void *volume, Places *self);
    // Every mount and its free space, read off the UI thread: reading them
    // asks each filesystem, and a network one (an NFS or SMB server that's
    // gone away) can take its time answering, or never answer.
    static QList<Mount> readMounts();
    static QVariantMap readDeviceInfo(const QVariantMap &row);
    void mountsRead();
    void refreshPinned();
    QString bookmarksPath() const;
    QString legacyBookmarksPath() const;
    QString configPath() const;
    QString hiddenPath() const;
    QStringList readHidden() const;
    bool writeHidden(const QStringList &names);
    QList<FolioBookmark> readBookmarks(bool *ok = nullptr, bool *fromLegacy = nullptr) const;
    bool writeBookmarks(const QList<FolioBookmark> &bookmarks);
    QString userDirectory(int location, const QString &fallback) const;

    QString m_home;
    bool m_realHome;
    QVariantList m_places, m_pinned, m_views, m_devices;
    bool m_bookmarkImportFailureReported = false;
    // The names of home's folders left out of its section.
    QStringList m_hidden;
    QTimer m_poll;
    QFutureWatcher<QList<Mount>> m_mounts;
    // Another refresh was asked for while one was reading.
    bool m_rereadMounts = false;
    QSet<QString> m_releasingRoots;
    // Drives with a release in flight, so sibling partition rows of the
    // same disk can't start a second one while the first is pending.
    QSet<QString> m_releasingIdentities;
    // Unmounted filesystems (block object path -> {disk identity, volume key})
    // whose mount is currently in flight, so repeat clicks don't stack.
    struct MountingEntry {
        QString identity;
        QString volumeKey;
    };
    QHash<QString, MountingEntry> m_mounting;
    // GVfs mount/release tries in flight, by URI/path, so a stale
    // callback can't clear or answer for a retry.
    quint64 m_gvfsRequest = 0;
    QHash<QString, quint64> m_gvfsMountRequests;
    QHash<QString, quint64> m_gvfsReleaseRequests;
    // An Apple device's pair in flight, by the row's identity: which
    // volumes/mounts are still pending, where the mounted ones landed,
    // and what went wrong, so the row answers once for both.
    struct AfcGroupRequest {
        QString name;
        QSet<QString> pending;
        QHash<QString, QString> mountedPaths;
        QStringList errors;
        bool ejecting = false;
    };
    QHash<QString, AfcGroupRequest> m_afcMounts;
    QHash<QString, AfcGroupRequest> m_afcReleases;
    // Staging folders this process made, so a device that goes away
    // takes its folder with it.
    QSet<QString> m_afcStaging;
    // Wireless adb endpoints already offered an `adb connect`, and
    // ones already auto-mounted on appearing, so a phone that can't
    // be reached isn't retried every poll. Forgotten when the
    // endpoint stops being discovered, so coming back retries.
    QSet<QString> m_adbConnectTried;
    QSet<QString> m_adbAutoMounted;
    // Hardware serial by wireless endpoint, asked once (getprop).
    QHash<QString, QString> m_adbSerials;
    // Pairing endpoint currently advertised, for the USB row's menu.
    QString m_adbPairingEndpoint;
    // Camera rows by phone serial, from the last --list-cameras.
    QHash<QString, QVariantList> m_cameras;
    // Webcam streams running, by phone serial, and the loopback
    // sink each one holds.
    QHash<QString, QProcess *> m_webcams;
    QHash<QString, QString> m_webcamSinks;
    // GVolumeMonitor, kept opaque so this header needs no GIO.
    void *m_volumeMonitor = nullptr;
};
