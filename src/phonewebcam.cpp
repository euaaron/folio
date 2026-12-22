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

#include <csignal>
#include <cstdio>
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

bool setupNeeded(const QStringList &labels, const QMap<QString, QString> &devices) {
    return labels.isEmpty() || labels.size() > maxCameras
        || !missingLabels(labels, devices).isEmpty();
}

bool modprobeConfigMatches(const QStringList &labels, const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QString expected = QStringLiteral("options v4l2loopback %1")
                                 .arg(modprobeOptions(labels));
    return QString::fromUtf8(file.readAll()).trimmed() == expected;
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

QString modprobeOptions(const QStringList &labels) {
    // High video numbers, so a real webcam plugged in later keeps
    // the low ones apps default to.
    QStringList numbers;
    for (int i = 0; i < labels.size(); ++i)
        numbers << QString::number(10 + i);
    // In a modprobe.d file, quotes may only wrap the whole value:
    // card_label="A","B" leaves literal quote characters in the
    // middle labels (verified on hardware), while one quoted
    // comma-separated list is how upstream documents it.
    return QStringLiteral("devices=%1 video_nr=%2 card_label=\"%3\" exclusive_caps=0")
        .arg(labels.size())
        .arg(numbers.join(QLatin1Char(',')), labels.join(QLatin1Char(',')));
}

QString setupCommands(const QStringList &labels) {
    return QStringLiteral(
               "sudo pacman -S v4l2loopback-dkms\n"
               "echo 'options v4l2loopback %1' | sudo tee /etc/modprobe.d/folio-phone-webcam.conf\n"
               "echo v4l2loopback | sudo tee /etc/modules-load.d/folio-phone-webcam.conf\n"
               "sudo modprobe -r v4l2loopback; sudo modprobe v4l2loopback")
        .arg(modprobeOptions(labels));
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
                           .arg(modprobeOptions(labels))
                           .toUtf8())
        || !writeRootFile(QStringLiteral("/etc/modules-load.d/folio-phone-webcam.conf"),
                          "v4l2loopback\n"))
        return fail(QStringLiteral("couldn't write the module config in /etc"));
    // The devices already carry exactly these labels: the config
    // above repairs what a reboot would create, and reloading a
    // working module only risks the "in use" refusal below.
    if (missingLabels(labels, videoDevices()).isEmpty())
        return 0;
    // Reload so the new labels/count take effect now, not at boot.
    // A busy module (something holding a camera) refuses to
    // unload: the config is saved, so name the holder instead of
    // forcing it — it can be a leftover process, not an app the
    // person remembers opening.
    if (runChecked(modprobe, {QStringLiteral("-r"), QStringLiteral("v4l2loopback")},
                   &output)
        != 0) {
        const QMap<QString, QString> existing = videoDevices();
        const QSet<QString> ours(existing.keyBegin(), existing.keyEnd());
        const QStringList holders = deviceHolders(ours);
        return fail(QStringLiteral("config saved, but v4l2loopback is in use and "
                                   "couldn't reload (%1)%2. Close it and turn "
                                   "Use as Webcam on again.")
                        .arg(output,
                             holders.isEmpty()
                                 ? QString()
                                 : QStringLiteral(": ")
                                       + holders.join(QStringLiteral(", "))));
    }
    if (runChecked(modprobe, {QStringLiteral("v4l2loopback")}, &output) != 0)
        return fail(QStringLiteral("couldn't load v4l2loopback: %1").arg(output));
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (missingLabels(labels, videoDevices()).isEmpty())
            return 0;
        usleep(100000);
    }
    const QMap<QString, QString> present = videoDevices();
    QStringList found;
    for (auto device = present.constBegin(); device != present.constEnd(); ++device)
        found << QStringLiteral("%1 (%2)").arg(device.key(), device.value());
    return fail(QStringLiteral("the virtual webcam devices didn't appear with the "
                               "expected names; found: %1")
                    .arg(found.isEmpty() ? QStringLiteral("no video devices")
                                         : found.join(QStringLiteral(", "))));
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
            m_missingReported.clear();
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

    // Label -> device for the cameras whose loopback exists.
    QMap<QString, QString> presentDevices() {
        const QMap<QString, QString> devices = videoDevices();
        QMap<QString, QString> byLabel;
        for (auto device = devices.constBegin(); device != devices.constEnd(); ++device)
            byLabel.insert(device.value(), device.key());
        QMap<QString, QString> present;
        QStringList labels;
        for (const Camera &camera : enabledCameras(m_config)) {
            labels << camera.label;
            if (byLabel.contains(camera.label))
                present.insert(camera.label, byLabel.value(camera.label));
        }
        const QStringList missing = missingLabels(labels, devices);
        if (missing != m_missingReported) {
            m_missingReported = missing;
            if (!missing.isEmpty())
                log(QStringLiteral("loopback devices don't match %1's cameras "
                                   "(missing %2); turn Use as Webcam on in Folio "
                                   "to set them up for this phone")
                        .arg(m_config.name, missing.join(QStringLiteral(", "))));
        }
        return present;
    }

    void tick() {
        if (stopping) {
            stopProducer();
            QCoreApplication::quit();
            return;
        }
        if (QFileInfo(m_configFile).lastModified() != m_configModified)
            reloadConfig();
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
    QStringList m_missingReported;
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
