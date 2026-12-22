#pragma once

#include <QHash>
#include <QList>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>

// The phone-as-webcam service: every camera the phone has is a
// v4l2loopback device other apps list as a webcam ("SM S928B Front",
// "SM S928B Back", …), and a systemd user service — this same binary,
// `folio phone-webcam` — watches those devices. When an app opens
// one, the service streams that camera into it with scrcpy, no
// window; when the app lets go, or picks another camera, the stream
// stops or switches. The service outlives Folio, so the cameras stay
// on offer with Folio closed. Folio's menu entry only turns the
// service on and off and writes its config and unit.
namespace PhoneWebcam {

// One camera as scrcpy lists it, before it has a loopback label.
struct CameraInfo {
    QString id;
    QString facing; // "front", "back", …
};

// One camera in the service config: the scrcpy camera id and the
// loopback card label its stream feeds, which is the name apps show.
struct Camera {
    QString id;
    QString label;
    QString facing;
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

// Whether the loopbacks on offer already match this phone's
// cameras. A different phone, or the same phone with a different
// camera count, has labels no device carries: setup runs again and
// regenerates them. Nothing assumes a particular phone.
bool setupNeeded(const QStringList &labels, const QMap<QString, QString> &devices);

// The modprobe options line creating one loopback per label: high
// video numbers so real webcams keep theirs, exclusive_caps=0 so
// apps list the cameras before anything streams into them.
QString modprobeOptions(const QStringList &labels);

// The one-time root setup as commands to paste, for the journal and
// for anyone who'd rather do it by hand. The normal path is Folio
// asking once, through pkexec, the first time a phone is used as a
// webcam (runSetup below).
QString setupCommands(const QStringList &labels);

// `folio phone-webcam-setup LABEL…`: the root half of the one-time
// setup, run through pkexec. Fixed paths, labels re-validated, no
// shell: writes the modprobe and modules-load config for exactly
// these labels, reloads v4l2loopback, and checks the devices
// appeared. Refuses to run unprivileged.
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
// open, one update a second. A device must be held two updates
// running before its camera starts (apps probing every camera at
// once hold each only briefly), the most recently picked wins when
// several are held (switching camera in the app), and the stream
// stops after three updates with nothing held. Android opens one
// camera at a time, so at most one streams.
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
