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

QStringList labelsFor(const QString &phoneName, const QList<CameraInfo> &cameras) {
    QString base = phoneName.trimmed();
    base.remove(QStringLiteral(" (WiFi)"));
    // The MTP name ("SAMSUNG Android") names no phone in particular;
    // a model ("SM S928B") does.
    if (base.isEmpty() || base.contains(QStringLiteral("Android"), Qt::CaseInsensitive))
        base = QStringLiteral("Phone");
    QStringList labels;
    QHash<QString, int> seen;
    for (const CameraInfo &camera : cameras) {
        QString facing = camera.facing;
        if (!facing.isEmpty())
            facing[0] = facing.at(0).toUpper();
        if (facing.isEmpty())
            facing = QStringLiteral("Camera");
        const int nth = ++seen[facing];
        labels << (nth == 1 ? QStringLiteral("%1 %2").arg(base, facing)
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

QString setupCommands(const QStringList &labels) {
    // High video numbers, so a real webcam plugged in later keeps
    // the low ones apps default to.
    QStringList numbers;
    for (int i = 0; i < labels.size(); ++i)
        numbers << QString::number(10 + i);
    QStringList quoted;
    for (const QString &label : labels)
        quoted << QStringLiteral("\"%1\"").arg(label);
    const QString options = QStringLiteral("devices=%1 video_nr=%2 card_label=%3 exclusive_caps=0")
                                .arg(labels.size())
                                .arg(numbers.join(QLatin1Char(',')),
                                     quoted.join(QLatin1Char(',')));
    return QStringLiteral(
               "sudo pacman -S v4l2loopback-dkms\n"
               "echo 'options v4l2loopback %1' | sudo tee /etc/modprobe.d/folio-phone-webcam.conf\n"
               "echo v4l2loopback | sudo tee /etc/modules-load.d/folio-phone-webcam.conf\n"
               "sudo modprobe -r v4l2loopback; sudo modprobe v4l2loopback")
        .arg(options);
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
        cameras << QJsonObject{{"id", camera.id}, {"label", camera.label}};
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
            parsed.cameras << Camera{camera.value("id").toString(),
                                     camera.value("label").toString()};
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
    if (candidate != m_active && m_heldTicks.value(candidate) >= 2)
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
                           || config.cameras.at(i).label != m_config.cameras.at(i).label)
                           return true;
                   return false;
               }()) {
            stopProducer();
            m_config = config;
            m_switch = Switch({});
            m_missingReported.clear();
            log(QStringLiteral("offering %1's %2 cameras").arg(m_config.name)
                    .arg(m_config.cameras.size()));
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
        for (const Camera &camera : m_config.cameras) {
            labels << camera.label;
            if (byLabel.contains(camera.label))
                present.insert(camera.label, byLabel.value(camera.label));
        }
        const QStringList missing = missingLabels(labels, devices);
        if (missing != m_missingReported) {
            m_missingReported = missing;
            if (!missing.isEmpty())
                log(QStringLiteral("loopback devices missing (%1); set them up with:\n%2")
                        .arg(missing.join(QStringLiteral(", ")), setupCommands(labels)));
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
        const QString desired = m_switch.update(held);
        if (desired == m_producerDevice)
            return;
        stopProducer();
        if (!desired.isEmpty())
            startProducer(desired, present);
    }

    void startProducer(const QString &device, const QMap<QString, QString> &present) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (m_gaveUp || now < m_cooldownUntil) {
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
                        if (++m_attempts >= 5) {
                            log(QStringLiteral("giving up until the camera is picked again"));
                            m_gaveUp = true;
                        } else {
                            m_cooldownUntil = QDateTime::currentMSecsSinceEpoch() + 3000;
                        }
                        m_switch.producerDied();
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
