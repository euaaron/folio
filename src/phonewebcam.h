#pragma once

#include <QHash>
#include <QList>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>

// The phone-as-webcam service: the cameras the person enables in
// Folio's setup dialog are v4l2loopback devices other apps list as
// webcams ("SM S928B Front", "SM S928B Back", …), and a systemd user
// service — this same binary, `folio phone-webcam` — feeds them
// with scrcpy, no window. One enabled camera streams all the time
// until Stop Webcam: a consumer that opens a loopback device before
// any producer has set its format negotiates a dummy format (or
// fails STREAMON outright) and may never recover, so on-demand
// starting is exactly what breaks. Several enabled cameras rotate
// on demand instead — Android opens one camera at a time — which
// the dialog warns can hit that same race. The service outlives
// Folio, so the cameras stay on offer with Folio closed.
namespace PhoneWebcam {

// One camera as scrcpy lists it, before it has a loopback label.
struct CameraInfo {
    QString id;
    QString facing; // "front", "back", …
};

// One camera in the service config: the scrcpy camera id and the
// loopback card label its stream feeds, which is the name apps
// show. Every camera of the phone is in the config; `enabled` is
// the person's selection, and only enabled cameras get a loopback
// device at all — the service creates and deletes them at runtime
// through /dev/v4l2loopback, so a disabled camera never appears
// in an app's list as a dead entry, and changing the selection
// needs no module reload and no admin prompt.
struct Camera {
    QString id;
    QString label;
    QString facing;
    bool enabled = true;
};

// Most phones report a handful of cameras; more than this is a
// listing Folio won't turn into loopback devices.
inline constexpr int maxCameras = 8;

struct Config {
    // The phone's hardware serial: the service finds it on USB, or
    // over WiFi by asking each wireless endpoint who it is.
    QString serial;
    QString name;
    QList<Camera> cameras;
};

QString serviceName(); // folio-phone-webcam.service
QString configPath();  // ~/.config/folio/phone-webcam.json
QString unitPath();    // ~/.config/systemd/user/folio-phone-webcam.service

// The loopback labels for a phone's cameras, in camera order:
// "<phone> Front", "<phone> Back", told apart by number when a
// facing repeats ("<phone> Back 2"). A phone name that says nothing
// ("SAMSUNG Android") becomes "Phone".
QStringList labelsFor(const QString &phoneName, const QList<CameraInfo> &cameras);

// The v4l2loopback devices there are: /dev/videoN -> card name, read
// from sysfs. Real webcams are in there too; callers match by label.
QMap<QString, QString> videoDevices(const QString &sysfsRoot = QStringLiteral("/sys/class/video4linux"));

// The labels among `labels` no video device carries yet.
QStringList missingLabels(const QStringList &labels, const QMap<QString, QString> &devices);

// A label safe to put in a modprobe config and show to apps: plain
// words only, whatever the phone calls itself. Device model strings
// are untrusted input — they reach a root helper — so anything else
// (quotes, commas, shell or config syntax) is dropped here, and the
// helper re-checks with validLabel before writing anything.
QString sanitizeLabel(const QString &label);
bool validLabel(const QString &label);

// Whether this process may create/delete loopback devices: the
// control device exists (module loaded) and is writable by the
// seated user (the one-time setup's udev rule grants that).
bool controlAccessible(const QString &path = QStringLiteral("/dev/v4l2loopback"));

// Whether the one-time setup has run: module config that loads
// v4l2loopback with no initial devices (the service adds the
// enabled cameras itself, so nothing dead is listed after a
// reboot either), the udev rule, and a usable control device.
// Until then Folio asks once, through pkexec.
bool dynamicSetupDone(
    const QString &modprobePath = QStringLiteral("/etc/modprobe.d/folio-phone-webcam.conf"),
    const QString &udevPath = QStringLiteral("/etc/udev/rules.d/70-folio-phone-webcam.rules"),
    const QString &controlPath = QStringLiteral("/dev/v4l2loopback"));

// What reconciling the loopback devices to a config means: add
// the enabled cameras that have no device, delete the disabled
// cameras' devices (or every camera's, when stopping). Devices
// carrying other labels — real webcams, another phone's leftovers
// the caller didn't name — are never touched.
struct ReconcilePlan {
    QStringList addLabels;
    QStringList removeDevices; // /dev/videoN paths
};
ReconcilePlan reconcilePlan(const Config &config,
                            const QMap<QString, QString> &devices,
                            bool removeAll = false);

// Carry out the plan through /dev/v4l2loopback ioctls — no module
// reload, no v4l2loopback-ctl package. Added devices prefer the
// high numbers 10+camera index, so a camera keeps its number
// across selection changes and real webcams keep the low ones.
// Empty on success; a delete refused as busy names its holder.
QString reconcileDevices(const Config &config, bool removeAll = false);

// Delete loopback devices by label, for a previous phone's
// cameras when the service is pointed at a new one. Best effort:
// labels with no device are already gone.
QString removeLabels(const QStringList &labels);

// Who holds these devices open, as "ffmpeg (pid 123) holds
// /dev/video12", from /proc's fd links. A module reload refused
// as "in use" names its holder instead of blaming apps in
// general — the holder can be a leftover test process.
QStringList deviceHolders(const QSet<QString> &devices,
                          const QString &procRoot = QStringLiteral("/proc"));

// The camera enabled by default in the setup dialog: the first
// front one (a webcam faces the person), else the first camera.
// -1 when the phone has none.
int defaultCamera(const QList<CameraInfo> &cameras);

// The enabled cameras, in config order.
QList<Camera> enabledCameras(const Config &config);

// One enabled camera streams until the service stops; several
// rotate by which one an app holds open.
bool alwaysOn(const Config &config);

// The modprobe options line: the module loads with no devices of
// its own; the service creates exactly the enabled cameras.
QString modprobeOptions();

// The udev rule granting the seated user the control device, so
// the service can add/delete cameras without admin each time.
QString udevRule();

// The one-time root setup as commands to paste, for the journal and
// for anyone who'd rather do it by hand. The normal path is Folio
// asking once, through pkexec, the first time a phone is used as a
// webcam (runSetup below).
QString setupCommands();

// `folio phone-webcam-setup LABEL…`: the root half of the one-time
// setup, run through pkexec. Fixed paths, labels re-validated, no
// shell: writes the modprobe (devices=0), modules-load and udev
// config, loads v4l2loopback if needed, and retriggers udev so
// the control device is usable without a reboot. Existing devices
// are left alone — the service deletes the disabled ones itself.
// Refuses to run unprivileged.
int runSetup(const QStringList &labels);

// The systemd user unit that runs the service from this binary.
QString unitContents(const QString &executable);

QByteArray configJson(const Config &config);
bool parseConfig(const QByteArray &json, Config *config);

// Which of `devices` an app holds open right now, from /proc's fd
// links, leaving out the service's own and its scrcpy producer's
// processes (and any other scrcpy, which is a producer, not an app
// picking a camera). PipeWire holding a device counts: that is an
// app picking the camera through the portal.
QSet<QString> consumerDevices(const QString &procRoot, const QSet<QString> &devices,
                              const QSet<qint64> &excludePids);

// scrcpy's arguments to stream a camera into its loopback device,
// windowless: 16:9 up to 1920 wide at 30 fps. `--camera-ar`/
// `--max-size` rather than an explicit size, so a phone without
// 1920x1080 still streams its closest.
QStringList scrcpyArguments(const QString &serial, const QString &cameraId,
                            const QString &device);

// Which camera should be streaming, given which devices apps hold
// open, one update a second. The most recently picked held device
// wins (switching camera in the app), starting at the first update
// that sees it held — every second of delay is a second the app
// sits on a formatless device — and the stream stops after three
// updates with nothing held. Android opens one camera at a time,
// so at most one streams. Only used with several cameras enabled;
// a single one is always on.
class Switch {
public:
    explicit Switch(QStringList devices);

    // The device that should be streaming now, or empty.
    QString update(const QSet<QString> &held);
    QString active() const { return m_active; }
    // The producer died on its own: forget the stream, and make the
    // device earn its start again, so a dying scrcpy isn't restarted
    // every second.
    void producerDied();

private:
    QStringList m_devices;
    QString m_active;
    QHash<QString, int> m_heldTicks;
    QHash<QString, qint64> m_pickedAt;
    qint64 m_tick = 0;
    int m_idleTicks = 0;
};

// `folio phone-webcam [--config PATH]`: the service itself.
int runDaemon(const QStringList &args);

} // namespace PhoneWebcam
