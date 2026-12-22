#include "phonewebcam.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QTimer>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace PhoneWebcam {

QString serviceName() { return QStringLiteral("folio-phone-webcam.service"); }

QString configPath() {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
        + QStringLiteral("/folio/phone-webcam.json");
}

QString unitPath() {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
        + QStringLiteral("/systemd/user/") + serviceName();
}

QString sanitizeLabel(const QString &label) {
    QString clean;
    for (const QChar character : label) {
        if (character.isLetterOrNumber() || character == QLatin1Char('-')
            || character == QLatin1Char('_') || character == QLatin1Char('.'))
            clean += character;
        else if (!clean.isEmpty() && !clean.endsWith(QLatin1Char(' ')))
            clean += QLatin1Char(' ');
    }
    // v4l2 card labels are truncated at 31 characters; a label that
    // only matches before truncation would never be found again.
    return clean.trimmed().left(31).trimmed();
}

bool validLabel(const QString &label) {
    return !label.isEmpty() && label.size() <= 31 && sanitizeLabel(label) == label;
}

QStringList labelsFor(const QString &phoneName, const QList<CameraInfo> &cameras) {
    QString base = phoneName.trimmed();
    base.remove(QStringLiteral(" (WiFi)"));
    // The MTP name ("SAMSUNG Android") names no phone in particular;
    // a model ("SM S928B") does.
    if (base.isEmpty() || base.contains(QStringLiteral("Android"), Qt::CaseInsensitive))
        base = QStringLiteral("Phone");
    // Room for the facing and its number inside the 31-char label.
    base = sanitizeLabel(base).left(20).trimmed();
    if (base.isEmpty())
        base = QStringLiteral("Phone");
    QStringList labels;
    QHash<QString, int> seen;
    for (const CameraInfo &camera : cameras.mid(0, maxCameras)) {
        QString facing = sanitizeLabel(camera.facing);
        if (!facing.isEmpty())
            facing[0] = facing.at(0).toUpper();
        if (facing.isEmpty())
            facing = QStringLiteral("Camera");
        const int nth = ++seen[facing];
        labels << sanitizeLabel(nth == 1 ? QStringLiteral("%1 %2").arg(base, facing)
                                         : QStringLiteral("%1 %2 %3").arg(base, facing).arg(nth));
    }
    return labels;
}

QMap<QString, QString> videoDevices(const QString &sysfsRoot) {
    QMap<QString, QString> devices;
    const QDir root(sysfsRoot);
    for (const QString &entry : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        QFile name(root.filePath(entry + QStringLiteral("/name")));
        if (name.open(QIODevice::ReadOnly))
            devices.insert(QStringLiteral("/dev/") + entry,
                           QString::fromUtf8(name.readAll()).trimmed());
    }
    return devices;
}

QStringList missingLabels(const QStringList &labels, const QMap<QString, QString> &devices) {
    const QSet<QString> present(devices.constBegin(), devices.constEnd());
    QStringList missing;
    for (const QString &label : labels)
        if (!present.contains(label))
            missing << label;
    return missing;
}

bool controlAccessible(const QString &path) {
    return ::access(path.toUtf8().constData(), R_OK | W_OK) == 0;
}

namespace {

bool fileContentsMatch(const QString &path, const QString &expected) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly)
        && QString::fromUtf8(file.readAll()).trimmed() == expected.trimmed();
}

} // namespace

bool dynamicSetupDone(const QString &modprobePath, const QString &udevPath,
                      const QString &controlPath) {
    return controlAccessible(controlPath)
        && fileContentsMatch(modprobePath,
                             QStringLiteral("options v4l2loopback %1")
                                 .arg(modprobeOptions()))
        && fileContentsMatch(udevPath, udevRule());
}

ReconcilePlan reconcilePlan(const Config &config,
                            const QMap<QString, QString> &devices, bool removeAll) {
    ReconcilePlan plan;
    for (const Camera &camera : config.cameras) {
        const QString device = devices.key(camera.label);
        if (camera.enabled && !removeAll) {
            if (device.isEmpty())
                plan.addLabels << camera.label;
        } else if (!device.isEmpty()) {
            plan.removeDevices << device;
        }
    }
    return plan;
}

namespace {

// The /dev/v4l2loopback control interface (v4l2loopback.h in the
// module source; the struct layout is the kernel ABI). Folio
// speaks it directly rather than depending on the
// v4l2loopback-utils package being installed.
struct LoopbackConfig {
    qint32 outputNr;
    qint32 unused;
    char cardLabel[32];
    quint32 minWidth;
    quint32 maxWidth;
    quint32 minHeight;
    quint32 maxHeight;
    qint32 maxBuffers;
    qint32 maxOpeners;
    qint32 debug;
    qint32 announceAllCaps;
};
constexpr unsigned long ctlAdd = _IOW('~', 1, LoopbackConfig);
constexpr unsigned long ctlRemove = _IOW('~', 2, quint32);

struct ControlDevice {
    int fd = -1;
    ControlDevice() : fd(::open("/dev/v4l2loopback", O_RDWR)) {}
    ~ControlDevice() {
        if (fd >= 0)
            ::close(fd);
    }
    ControlDevice(const ControlDevice &) = delete;
    ControlDevice &operator=(const ControlDevice &) = delete;
};

// Create one loopback device. `preferredNr` keeps a camera on its
// usual high number; if that number is taken (a real webcam, say)
// the driver picks a free one instead.
bool addDevice(int control, const QString &label, int preferredNr, QString *error) {
    for (const int nr : {preferredNr, -1}) {
        LoopbackConfig config{};
        config.outputNr = nr;
        config.unused = nr;
        const QByteArray name = label.toUtf8().left(31);
        std::memcpy(config.cardLabel, name.constData(), name.size());
        // Apps must list the camera before anything streams into
        // it, so announce capture and output together.
        config.announceAllCaps = 1;
        if (::ioctl(control, ctlAdd, &config) >= 0)
            return true;
        if (errno != EEXIST || nr < 0) {
            *error = QStringLiteral("couldn't create %1: %2")
                         .arg(label, QString::fromUtf8(std::strerror(errno)));
            return false;
        }
    }
    return false;
}

bool removeDevice(int control, const QString &device, QString *error) {
    bool ok = false;
    const quint32 nr = device.mid(QStringLiteral("/dev/video").size()).toUInt(&ok);
    if (!ok) {
        *error = QStringLiteral("not a video device: %1").arg(device);
        return false;
    }
    if (::ioctl(control, ctlRemove, nr) == 0)
        return true;
    const int failure = errno;
    *error = QStringLiteral("couldn't remove %1: %2")
                 .arg(device, QString::fromUtf8(std::strerror(failure)));
    if (failure == EBUSY) {
        const QStringList holders = deviceHolders({device});
        if (!holders.isEmpty())
            *error += QStringLiteral(" (%1)").arg(holders.join(QStringLiteral(", ")));
    }
    return false;
}

QString applyPlan(const Config &config, const ReconcilePlan &plan) {
    if (plan.addLabels.isEmpty() && plan.removeDevices.isEmpty())
        return {};
    ControlDevice control;
    if (control.fd < 0)
        return QStringLiteral("can't open /dev/v4l2loopback (%1); "
                              "turn Use as Webcam on in Folio to set it up")
            .arg(QString::fromUtf8(std::strerror(errno)));
    QStringList errors;
    for (const QString &device : plan.removeDevices) {
        QString error;
        if (!removeDevice(control.fd, device, &error))
            errors << error;
    }
    for (const QString &label : plan.addLabels) {
        int index = 0;
        for (int i = 0; i < config.cameras.size(); ++i)
            if (config.cameras.at(i).label == label)
                index = i;
        QString error;
        if (!addDevice(control.fd, label, 10 + index, &error))
            errors << error;
    }
    return errors.join(QStringLiteral("; "));
}

} // namespace

QString reconcileDevices(const Config &config, bool removeAll) {
    return applyPlan(config, reconcilePlan(config, videoDevices(), removeAll));
}

QString removeLabels(const QStringList &labels) {
    Config config;
    for (const QString &label : labels)
        config.cameras << Camera{QString(), label, QString(), false};
    return applyPlan(config, reconcilePlan(config, videoDevices(), true));
}

QStringList deviceHolders(const QSet<QString> &devices, const QString &procRoot) {
    QStringList holders;
    const QDir proc(procRoot);
    for (const QString &entry : proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool ok = false;
        const qint64 pid = entry.toLongLong(&ok);
        if (!ok)
            continue;
        const QDir fds(proc.filePath(entry + QStringLiteral("/fd")));
        for (const QString &fd :
             fds.entryList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot)) {
            const QString target = QFileInfo(fds.filePath(fd)).symLinkTarget();
            if (!devices.contains(target))
                continue;
            QFile comm(proc.filePath(entry + QStringLiteral("/comm")));
            const QString name = comm.open(QIODevice::ReadOnly)
                ? QString::fromUtf8(comm.readAll()).trimmed()
                : QStringLiteral("?");
            const QString holder = QStringLiteral("%1 (pid %2) holds %3")
                                       .arg(name)
                                       .arg(pid)
                                       .arg(target);
            if (!holders.contains(holder))
                holders << holder;
        }
    }
    holders.sort();
    return holders;
}

int defaultCamera(const QList<CameraInfo> &cameras) {
    for (int i = 0; i < cameras.size(); ++i)
        if (cameras.at(i).facing == QStringLiteral("front"))
            return i;
    return cameras.isEmpty() ? -1 : 0;
}

QList<Camera> enabledCameras(const Config &config) {
    QList<Camera> enabled;
    for (const Camera &camera : config.cameras)
        if (camera.enabled)
            enabled << camera;
    return enabled;
}

bool alwaysOn(const Config &config) { return enabledCameras(config).size() == 1; }

QString modprobeOptions() {
    // No initial devices: the service creates exactly the enabled
    // cameras at runtime, so a disabled (or stopped) webcam never
    // sits in app lists as a dead entry, boot included.
    return QStringLiteral("devices=0");
}

QString udevRule() {
    return QStringLiteral("KERNEL==\"v4l2loopback\", TAG+=\"uaccess\"\n");
}

QString setupCommands() {
    return QStringLiteral(
               "sudo pacman -S v4l2loopback-dkms\n"
               "echo 'options v4l2loopback %1' | sudo tee /etc/modprobe.d/folio-phone-webcam.conf\n"
               "echo v4l2loopback | sudo tee /etc/modules-load.d/folio-phone-webcam.conf\n"
               "echo '%2' | sudo tee /etc/udev/rules.d/70-folio-phone-webcam.rules\n"
               "sudo udevadm control --reload-rules\n"
               "sudo modprobe v4l2loopback\n"
               "sudo udevadm trigger --action=change /sys/class/misc/v4l2loopback\n"
               "sudo setfacl -m u:$USER:rw /dev/v4l2loopback")
        .arg(modprobeOptions(), udevRule().trimmed());
}

namespace {

bool writeRootFile(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate)
        && file.write(contents) == contents.size();
}

int runChecked(const QString &program, const QStringList &arguments, QString *output) {
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(program, arguments);
    if (!process.waitForFinished(30000)) {
        process.kill();
        process.waitForFinished(1000);
        return -1;
    }
    if (output)
        *output = QString::fromUtf8(process.readAll()).trimmed();
    return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1;
}

} // namespace

int runSetup(const QStringList &labels) {
    auto fail = [](const QString &message) {
        fprintf(stderr, "folio-phone-webcam-setup: %s\n", qPrintable(message));
        return 1;
    };
    if (geteuid() != 0)
        return fail(QStringLiteral("must run as root (through pkexec)"));
    if (labels.isEmpty() || labels.size() > maxCameras)
        return fail(QStringLiteral("expected 1-%1 camera labels").arg(maxCameras));
    for (const QString &label : labels)
        if (!validLabel(label))
            return fail(QStringLiteral("refusing unsafe label"));
    if (QSet<QString>(labels.constBegin(), labels.constEnd()).size() != labels.size())
        return fail(QStringLiteral("duplicate labels"));
    const QString modprobe = QStandardPaths::findExecutable(QStringLiteral("modprobe"));
    if (modprobe.isEmpty())
        return fail(QStringLiteral("modprobe not found"));
    QString output;
    if (runChecked(QStringLiteral("modinfo"), {QStringLiteral("v4l2loopback")}, &output) != 0)
        return fail(QStringLiteral("v4l2loopback isn't installed; "
                                   "install it with: sudo pacman -S v4l2loopback-dkms"));
    if (!writeRootFile(QStringLiteral("/etc/modprobe.d/folio-phone-webcam.conf"),
                       QStringLiteral("options v4l2loopback %1\n")
                           .arg(modprobeOptions())
                           .toUtf8())
        || !writeRootFile(QStringLiteral("/etc/modules-load.d/folio-phone-webcam.conf"),
                          "v4l2loopback\n")
        || !writeRootFile(
               QStringLiteral("/etc/udev/rules.d/70-folio-phone-webcam.rules"),
               udevRule().toUtf8()))
        return fail(QStringLiteral("couldn't write the module config in /etc"));
    // No module reload, ever: devices an earlier setup created at
    // load time stay until the service deletes the disabled ones,
    // and a busy module is never a reason to fail here. Loading
    // (when it isn't loaded yet) picks up devices=0 from the
    // config above; the udev retrigger applies the uaccess rule
    // to the control device without a reboot.
    const QString udevadm = QStandardPaths::findExecutable(QStringLiteral("udevadm"));
    if (!udevadm.isEmpty())
        runChecked(udevadm, {QStringLiteral("control"),
                             QStringLiteral("--reload-rules")},
                   &output);
    if (!QFile::exists(QStringLiteral("/dev/v4l2loopback"))
        && runChecked(modprobe, {QStringLiteral("v4l2loopback")}, &output) != 0)
        return fail(QStringLiteral("couldn't load v4l2loopback: %1").arg(output));
    if (!udevadm.isEmpty())
        runChecked(udevadm, {QStringLiteral("trigger"),
                             QStringLiteral("--action=change"),
                             QStringLiteral("/sys/class/misc/v4l2loopback")},
                   &output);
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (QFile::exists(QStringLiteral("/dev/v4l2loopback")))
            break;
        usleep(100000);
    }
    if (!QFile::exists(QStringLiteral("/dev/v4l2loopback")))
        return fail(QStringLiteral("the v4l2loopback control device didn't appear"));
    // The udev trigger above is asynchronous: logind applies the
    // uaccess ACL some time after this helper returns, and Folio
    // checks access immediately — that race is exactly how setup
    // "ran" yet Folio still couldn't create devices. Grant the
    // invoking user the ACL directly so access is true on return;
    // the udev rule keeps it true across reboots. Best effort:
    // without setfacl, Folio waits for the uaccess ACL instead.
    bool uidOk = false;
    const uint uid = qEnvironmentVariable("PKEXEC_UID").toUInt(&uidOk);
    const QString setfacl = QStandardPaths::findExecutable(QStringLiteral("setfacl"));
    if (uidOk && uid > 0 && !setfacl.isEmpty())
        runChecked(setfacl,
                   {QStringLiteral("-m"),
                    QStringLiteral("u:%1:rw").arg(uid),
                    QStringLiteral("/dev/v4l2loopback")},
                   &output);
    return 0;
}

QString unitContents(const QString &executable) {
    return QStringLiteral("[Unit]\n"
                          "Description=Phone cameras as webcams (Folio)\n"
                          "After=graphical-session.target\n"
                          "\n"
                          "[Service]\n"
                          "ExecStart=%1 phone-webcam\n"
                          "Restart=on-failure\n"
                          "RestartSec=3\n"
                          "\n"
                          "[Install]\n"
                          "WantedBy=default.target\n")
        .arg(executable);
}

QByteArray configJson(const Config &config) {
    QJsonArray cameras;
    for (const Camera &camera : config.cameras)
        cameras << QJsonObject{{"id", camera.id}, {"label", camera.label},
                               {"facing", camera.facing},
                               {"enabled", camera.enabled}};
    const QJsonObject root{{"serial", config.serial},
                           {"name", config.name},
                           {"cameras", cameras}};
    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

bool parseConfig(const QByteArray &json, Config *config) {
    const QJsonDocument document = QJsonDocument::fromJson(json);
    if (!document.isObject())
        return false;
    const QJsonObject root = document.object();
    Config parsed;
    parsed.serial = root.value("serial").toString();
    parsed.name = root.value("name").toString();
    for (const QJsonValue &value : root.value("cameras").toArray()) {
        const QJsonObject camera = value.toObject();
        if (!camera.value("id").toString().isEmpty()
            && !camera.value("label").toString().isEmpty())
            // Configs from before the selection was config-only
            // stored just the enabled cameras, with no flag: those
            // read as enabled, which is what they were.
            parsed.cameras << Camera{camera.value("id").toString(),
                                     camera.value("label").toString(),
                                     camera.value("facing").toString(),
                                     camera.value("enabled").toBool(true)};
    }
    if (parsed.serial.isEmpty() || parsed.cameras.isEmpty())
        return false;
    *config = parsed;
    return true;
}

QSet<QString> consumerDevices(const QString &procRoot, const QSet<QString> &devices,
                              const QSet<qint64> &excludePids) {
    QSet<QString> held;
    const QDir proc(procRoot);
    for (const QString &entry : proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool ok = false;
        const qint64 pid = entry.toLongLong(&ok);
        if (!ok || excludePids.contains(pid))
            continue;
        // Another scrcpy holding a device is producing into it, not
        // an app picking that camera.
        QFile comm(proc.filePath(entry + QStringLiteral("/comm")));
        if (comm.open(QIODevice::ReadOnly)
            && QString::fromUtf8(comm.readAll()).trimmed() == QStringLiteral("scrcpy"))
            continue;
        const QDir fds(proc.filePath(entry + QStringLiteral("/fd")));
        for (const QString &fd : fds.entryList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot)) {
            const QString target = QFileInfo(fds.filePath(fd)).symLinkTarget();
            if (devices.contains(target)) {
                held << target;
                if (held.size() == devices.size())
                    return held;
            }
        }
    }
    return held;
}

QStringList scrcpyArguments(const QString &serial, const QString &cameraId,
                            const QString &device) {
    QStringList arguments;
    if (!serial.isEmpty())
        arguments << QStringLiteral("--serial") << serial;
    arguments << QStringLiteral("--no-window")
              << QStringLiteral("--no-audio")
              << QStringLiteral("--video-source=camera")
              << QStringLiteral("--camera-id=%1").arg(cameraId)
              << QStringLiteral("--camera-ar=16:9")
              << QStringLiteral("--max-size=1920")
              << QStringLiteral("--camera-fps=30")
              << QStringLiteral("--v4l2-sink=%1").arg(device);
    return arguments;
}

Switch::Switch(QStringList devices) : m_devices(std::move(devices)) {}

QString Switch::update(const QSet<QString> &held) {
    ++m_tick;
    QString candidate;
    for (const QString &device : m_devices) {
        if (held.contains(device)) {
            if (m_heldTicks.value(device) == 0)
                m_pickedAt.insert(device, m_tick);
            m_heldTicks[device] = m_heldTicks.value(device) + 1;
            // The most recently picked held device wins; config
            // order breaks a tie (an app probing opens them all in
            // the same second, and the first is as good a guess as
            // any until one is held longer than the others).
            if (candidate.isEmpty()
                || m_pickedAt.value(device) > m_pickedAt.value(candidate))
                candidate = device;
        } else {
            m_heldTicks.remove(device);
            m_pickedAt.remove(device);
        }
    }
    if (candidate.isEmpty()) {
        if (!m_active.isEmpty() && ++m_idleTicks >= 3)
            m_active.clear();
        return m_active;
    }
    m_idleTicks = 0;
    if (candidate != m_active)
        m_active = candidate;
    return m_active;
}

void Switch::producerDied() {
    m_heldTicks.remove(m_active);
    m_pickedAt.remove(m_active);
    m_active.clear();
    m_idleTicks = 0;
}

namespace {

void log(const QString &message) {
    fprintf(stderr, "folio-phone-webcam: %s\n", qPrintable(message));
    fflush(stderr);
}

QString run(const QString &program, const QStringList &arguments, int timeoutMs = 10000) {
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(program, arguments);
    if (!process.waitForFinished(timeoutMs)) {
        process.kill();
        process.waitForFinished(1000);
        return {};
    }
    return QString::fromUtf8(process.readAll());
}

// The adb serial to stream from right now: the phone on USB if it's
// plugged in, else its wireless endpoint — asking each endpoint its
// hardware serial, and offering mDNS-discovered ones a connect
// first, so coming home to the same WiFi is enough.
QString resolveSerial(const QString &adb, const QString &hardwareSerial) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        QStringList endpoints;
        const QString devices = run(adb, {QStringLiteral("devices")});
        for (const QString &line : devices.split(QLatin1Char('\n'))) {
            const QStringList fields = line.simplified().split(QLatin1Char(' '));
            if (fields.size() < 2 || fields.at(1) != QStringLiteral("device"))
                continue;
            if (fields.first() == hardwareSerial)
                return hardwareSerial;
            if (fields.first().contains(QLatin1Char(':')))
                endpoints << fields.first();
        }
        for (const QString &endpoint : endpoints) {
            const QString serial = run(adb, {QStringLiteral("-s"), endpoint,
                                             QStringLiteral("shell"),
                                             QStringLiteral("getprop"),
                                             QStringLiteral("ro.serialno")})
                                       .trimmed();
            if (serial == hardwareSerial)
                return endpoint;
        }
        if (attempt == 1)
            break;
        const QString mdns = run(adb, {QStringLiteral("mdns"), QStringLiteral("services")});
        for (const QString &line : mdns.split(QLatin1Char('\n'))) {
            if (!line.contains(QStringLiteral("_adb-tls-connect._tcp")))
                continue;
            const QString endpoint = line.simplified().split(QLatin1Char(' ')).last();
            if (endpoint.contains(QLatin1Char(':')))
                run(adb, {QStringLiteral("connect"), endpoint}, 5000);
        }
    }
    return {};
}

volatile std::sig_atomic_t stopping = 0;
void onSignal(int) { stopping = 1; }

class Daemon : public QObject {
public:
    explicit Daemon(QString configFile) : m_configFile(std::move(configFile)) {
        connect(&m_timer, &QTimer::timeout, this, &Daemon::tick);
    }

    bool start() {
        if (!reloadConfig()) {
            log(QStringLiteral("no usable config at %1; turn Use as Webcam on in Folio")
                    .arg(m_configFile));
            return false;
        }
        m_timer.start(1000);
        tick();
        return true;
    }

private:
    bool reloadConfig() {
        QFile file(m_configFile);
        if (!file.open(QIODevice::ReadOnly))
            return false;
        Config config;
        if (!parseConfig(file.readAll(), &config))
            return false;
        if (config.serial != m_config.serial || config.cameras.size() != m_config.cameras.size()
            || [&] {
                   for (int i = 0; i < config.cameras.size(); ++i)
                       if (config.cameras.at(i).id != m_config.cameras.at(i).id
                           || config.cameras.at(i).label != m_config.cameras.at(i).label
                           || config.cameras.at(i).enabled
                               != m_config.cameras.at(i).enabled)
                           return true;
                   return false;
               }()) {
            stopProducer();
            m_config = config;
            m_switch = Switch({});
            m_reconcileError.clear();
            const QList<Camera> enabled = enabledCameras(config);
            log(alwaysOn(config)
                    ? QStringLiteral("offering %1's %2, always on")
                          .arg(m_config.name, enabled.first().label)
                    : QStringLiteral("offering %1's %2 cameras, on demand")
                          .arg(m_config.name)
                          .arg(enabled.size()));
        }
        m_configModified = QFileInfo(m_configFile).lastModified();
        return true;
    }

    // Make the loopback devices match the selection: enabled
    // cameras exist, disabled ones don't — an app must never list
    // a camera that can't stream. Runs every tick, so a delete
    // refused while an app holds the device lands once it lets
    // go; the same failure is only logged once.
    void reconcile() {
        const QString error = reconcileDevices(m_config);
        if (error != m_reconcileError) {
            m_reconcileError = error;
            if (!error.isEmpty())
                log(error);
        }
    }

    // Label -> device for the enabled cameras whose loopback
    // exists (all of them, once reconcile() has run).
    QMap<QString, QString> presentDevices() {
        const QMap<QString, QString> devices = videoDevices();
        QMap<QString, QString> present;
        for (const Camera &camera : enabledCameras(m_config)) {
            const QString device = devices.key(camera.label);
            if (!device.isEmpty())
                present.insert(camera.label, device);
        }
        return present;
    }

    void tick() {
        if (stopping) {
            stopProducer();
            // Stop Webcam leaves no dead cameras in app lists.
            const QString error = reconcileDevices(m_config, true);
            if (!error.isEmpty())
                log(error);
            QCoreApplication::quit();
            return;
        }
        if (QFileInfo(m_configFile).lastModified() != m_configModified)
            reloadConfig();
        reconcile();
        const QMap<QString, QString> present = presentDevices();
        const QStringList deviceList(present.constBegin(), present.constEnd());
        if (deviceList != m_switchDevices) {
            m_switchDevices = deviceList;
            const QString wasActive = m_switch.active();
            m_switch = Switch(deviceList);
            if (!wasActive.isEmpty() && !deviceList.contains(wasActive))
                stopProducer();
        }
        QString desired;
        if (alwaysOn(m_config)) {
            // The one enabled camera streams until the service
            // stops, so its format is already set when an app opens
            // it. No consumer scan either: nobody's pick matters.
            desired = present.value(enabledCameras(m_config).first().label);
        } else {
            QSet<qint64> exclude{QCoreApplication::applicationPid()};
            if (m_producer)
                exclude << m_producer->processId();
            const QSet<QString> held = consumerDevices(
                QStringLiteral("/proc"),
                QSet<QString>(deviceList.constBegin(), deviceList.constEnd()), exclude);
            if (held.isEmpty()) {
                m_attempts = 0;
                m_gaveUp = false;
            }
            desired = m_switch.update(held);
        }
        if (desired == m_producerDevice)
            return;
        stopProducer();
        if (!desired.isEmpty())
            startProducer(desired, present);
    }

    void startProducer(const QString &device, const QMap<QString, QString> &present) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (m_gaveUp || now < m_cooldownUntil) {
            if (!alwaysOn(m_config))
                m_switch.producerDied();
            return;
        }
        QString label = present.key(device);
        QString cameraId;
        for (const Camera &camera : m_config.cameras)
            if (camera.label == label)
                cameraId = camera.id;
        const QString scrcpy = QStandardPaths::findExecutable(QStringLiteral("scrcpy"));
        const QString adb = QStandardPaths::findExecutable(QStringLiteral("adb"));
        if (scrcpy.isEmpty() || adb.isEmpty()) {
            log(QStringLiteral("scrcpy/adb not installed; sudo pacman -S scrcpy"));
            m_gaveUp = true;
            m_switch.producerDied();
            return;
        }
        const QString serial = resolveSerial(adb, m_config.serial);
        if (serial.isEmpty()) {
            log(QStringLiteral("%1 not reachable over USB or WiFi").arg(m_config.name));
            m_cooldownUntil = now + 10000;
            m_switch.producerDied();
            return;
        }
        m_producer = new QProcess(this);
        m_producer->setProgram(scrcpy);
        m_producer->setArguments(scrcpyArguments(serial, cameraId, device));
        m_producer->setStandardInputFile(QProcess::nullDevice());
        m_producerDevice = device;
        m_producerStarted = now;
        auto *tail = new QString;
        connect(m_producer, &QProcess::readyReadStandardError, m_producer,
                [this, tail] {
                    *tail += QString::fromUtf8(m_producer->readAllStandardError());
                    if (tail->size() > 4096)
                        *tail = tail->right(4096);
                });
        connect(m_producer, &QProcess::finished, this,
                [this, tail](int exitCode, QProcess::ExitStatus status) {
                    *tail += QString::fromUtf8(m_producer->readAllStandardError());
                    const bool asked = m_producer->property("folioStopping").toBool();
                    if (!asked) {
                        QString reason;
                        for (const QString &line : tail->split(QLatin1Char('\n')))
                            if (line.contains(QStringLiteral("ERROR"), Qt::CaseInsensitive))
                                reason = line.trimmed();
                        log(QStringLiteral("scrcpy stopped (%1)%2")
                                .arg(status == QProcess::NormalExit
                                         ? QString::number(exitCode)
                                         : QStringLiteral("crashed"),
                                     reason.isEmpty() ? QString()
                                                      : QStringLiteral(": ") + reason));
                        // A stream that lived a while was fine; its
                        // death is a new incident, not a retry loop.
                        if (QDateTime::currentMSecsSinceEpoch() - m_producerStarted > 30000)
                            m_attempts = 0;
                        ++m_attempts;
                        if (alwaysOn(m_config)) {
                            // The one camera is the webcam until
                            // Stop Webcam: keep bringing it back,
                            // backing off so a phone that's gone
                            // isn't hammered.
                            m_cooldownUntil = QDateTime::currentMSecsSinceEpoch()
                                + qMin(30000, 3000 * m_attempts);
                        } else if (m_attempts >= 5) {
                            log(QStringLiteral("giving up until the camera is picked again"));
                            m_gaveUp = true;
                            m_switch.producerDied();
                        } else {
                            m_cooldownUntil = QDateTime::currentMSecsSinceEpoch() + 3000;
                            m_switch.producerDied();
                        }
                    }
                    delete tail;
                    m_producer->deleteLater();
                    m_producer = nullptr;
                    m_producerDevice.clear();
                });
        log(QStringLiteral("streaming %1 (%2) to %3").arg(label, serial, device));
        m_producer->start();
    }

    void stopProducer() {
        if (!m_producer)
            return;
        m_producer->setProperty("folioStopping", true);
        m_producer->terminate();
        if (!m_producer->waitForFinished(2000)) {
            m_producer->kill();
            m_producer->waitForFinished(1000);
        }
        // The finished handler clears m_producer/m_producerDevice.
    }

    QString m_configFile;
    QDateTime m_configModified;
    Config m_config;
    Switch m_switch{{}};
    QStringList m_switchDevices;
    QString m_reconcileError;
    QTimer m_timer;
    QProcess *m_producer = nullptr;
    QString m_producerDevice;
    qint64 m_producerStarted = 0;
    qint64 m_cooldownUntil = 0;
    int m_attempts = 0;
    bool m_gaveUp = false;
};

} // namespace

int runDaemon(const QStringList &args) {
    QString configFile = configPath();
    for (int i = 0; i < args.size(); ++i)
        if (args.at(i) == QStringLiteral("--config") && i + 1 < args.size())
            configFile = args.at(++i);
    std::signal(SIGTERM, onSignal);
    std::signal(SIGINT, onSignal);
    Daemon daemon(configFile);
    if (!daemon.start())
        return 1;
    return QCoreApplication::exec();
}

} // namespace PhoneWebcam
