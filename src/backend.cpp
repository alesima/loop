#include "backend.h"

#include <QDateTime>
#include <algorithm>
#include <cmath>
#include <memory>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <QUdpSocket>
#include <QXmlStreamReader>

#include "filepicker.h"
#include "loopserver.h"

namespace {

QString xmlEscape(const QString &text) {
    QString escaped = text;
    escaped.replace('&', "&amp;").replace('<', "&lt;").replace('>', "&gt;")
        .replace('"', "&quot;").replace('\'', "&apos;");
    return escaped;
}

QString tagText(const QByteArray &xml, const QString &tag) {
    // The description documents Loop reads are small and flat enough that a
    // targeted search beats a full parse, and stays forgiving of the extra
    // elements each maker adds.
    static const QRegularExpression pattern(R"(<TAG>([^<]*)</TAG>)");
    const QString expression = QString(pattern.pattern()).replace("TAG", tag);
    const auto match = QRegularExpression(expression).match(QString::fromUtf8(xml));
    return match.hasMatch() ? match.captured(1) : QString();
}

QString filterEscape(const QString &path) {
    QString escaped = path;
    escaped.replace('\\', "/").replace(':', "\\:").replace('\'', "\\'");
    return escaped;
}

QString videoFilterChain(int w, int h) {
    return "scale=" + QString::number(w) + ':' + QString::number(h)
           + ":force_original_aspect_ratio=decrease,pad=" + QString::number(w) + ':' + QString::number(h)
           + ":(ow-iw)/2:(oh-ih)/2,fps=30,format=yuv420p";
}

bool suffixIn(const QString &path, const QStringList &suffixes) {
    return suffixes.contains(QFileInfo(path).suffix().toLower());
}

// Ken Burns directions the render knows; anything else is a zoom in, which is
// the direction a saved playlist gets when the key is missing or mistyped.
QString normalizedKenBurnsDirection(const QString &direction) {
    return direction == "out" || direction == "left" || direction == "right" ? direction : "in";
}

QString secondsText(double seconds) {
    return QString::number(seconds, 'f', 3);
}

// A watch-folder path as the playlist keeps it: absolute and cleaned, so the
// same file spelled two ways is still the same item. Pure string work.
QString cleanWatchPath(const QString &path) {
    return path.isEmpty() ? QString() : QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

} // namespace

Backend::Backend(FilePicker *picker, const QString &appDataDir, QObject *parent)
    : QObject(parent), m_picker(picker), m_appDataDir(appDataDir) {
    m_net = new QNetworkAccessManager(this);
    m_ssdp = new QUdpSocket(this);
    m_ssdpTimer = new QTimer(this);
    m_ssdpTimer->setSingleShot(true);
    m_poll = new QTimer(this);
    m_poll->setInterval(5000);
    connect(m_poll, &QTimer::timeout, this, [this] { pollSignage(); });
    // The showing window is checked against the clock, not an event anyone
    // sends: a few seconds of latency at a boundary is invisible on a TV.
    m_scheduleTimer = new QTimer(this);
    m_scheduleTimer->setInterval(5000);
    connect(m_scheduleTimer, &QTimer::timeout, this, [this] { evaluateSchedule(); });
    m_scheduleTimer->start();
    m_clockTimer = new QTimer(this);
    m_clockTimer->setSingleShot(true);
    connect(m_clockTimer, &QTimer::timeout, this, [this] { checkClockRefresh(); });
    m_server = new LoopServer(this);
    m_watchWatcher = new QFileSystemWatcher(this);
    m_watchTimer = new QTimer(this);
    m_watchTimer->setSingleShot(true);
    m_watchTimer->setInterval(1000);
    connect(m_watchWatcher, &QFileSystemWatcher::directoryChanged, this, [this] {
        // A burst of drops into the folder is one change, not many renders.
        if (m_watchFolderEnabled && !m_watchFolder.isEmpty())
            m_watchTimer->start(1000);
    });
    connect(m_watchTimer, &QTimer::timeout, this, [this] { syncWatchFolder(); });
    m_process = new QProcess(this);
    connect(m_process, &QProcess::finished, this,
            [this](int code, QProcess::ExitStatus status) { handleJobFinished(code, status); });
    connect(m_process, &QProcess::readyReadStandardError, this, [this] {
        m_ffmpegLog += QString::fromUtf8(m_process->readAllStandardError());
        if (m_ffmpegLog.size() > 65536)
            m_ffmpegLog = m_ffmpegLog.right(32768);
        if (m_jobIndex < m_jobs.size() && m_plannedTotal > 0) {
            static const QRegularExpression timePattern(R"(time=(\d+):(\d+):([\d.]+))");
            double elapsed = -1;
            auto it = timePattern.globalMatch(m_ffmpegLog);
            while (it.hasNext()) {
                const auto match = it.next();
                elapsed = match.captured(1).toDouble() * 3600 + match.captured(2).toDouble() * 60
                          + match.captured(3).toDouble();
            }
            if (elapsed >= 0) {
                const double span = m_jobs.at(m_jobIndex).span;
                const double value = (m_plannedDone + qMin(elapsed, span)) / m_plannedTotal;
                if (qAbs(value - m_renderProgress) > 0.001) {
                    m_renderProgress = value;
                    emit renderProgressChanged();
                }
            }
        }
    });
    if (m_picker) {
        connect(m_picker, &FilePicker::mediaSelected, this, [this](const QList<QUrl> &urls) {
            addMediaUrls(urls);
        });
        connect(m_picker, &FilePicker::folderSelected, this, [this](const QString &path) {
            setWatchFolder(path);
        });
        connect(m_picker, &FilePicker::failed, this,
                [this](const QString &) { setState(State::Error, 0); });
    }
    connect(m_ssdpTimer, &QTimer::timeout, this, [this] {
        m_scanIsSsdpPhase = false;
        const QString local = lanIpv4();
        if (!local.isEmpty()) {
            const QString base = local.left(local.lastIndexOf('.') + 1);
            QFile arp(QStringLiteral("/proc/net/arp"));
            if (arp.open(QIODevice::ReadOnly)) {
                const QStringList lines = QString::fromUtf8(arp.readAll()).split('\n');
                for (const QString &line : lines.mid(1)) {
                    const QString neighbour = line.simplified().split(' ').value(0);
                    if (neighbour.startsWith(base) && neighbour != local && !m_scanQueue.contains(neighbour))
                        m_scanQueue.append(neighbour);
                }
            }
            for (int i = 1; i < 255; ++i) {
                const QString host = base + QString::number(i);
                if (host != local && !m_scanQueue.contains(host))
                    m_scanQueue.append(host);
            }
        }
        probeHosts();
    });
    connect(m_ssdp, &QUdpSocket::readyRead, this, [this] {
        if (!m_scanIsSsdpPhase)
            return;
        while (m_ssdp->hasPendingDatagrams()) {
            const QString response = QString::fromUtf8(m_ssdp->receiveDatagram().data());
            static const QRegularExpression location(R"([Ll]ocation:\s*([^\r\n]+))");
            const auto match = location.match(response);
            if (!match.hasMatch())
                continue;
            const QUrl url(match.captured(1).trimmed());
            if (m_foundDescriptions.contains(url.toString()))
                continue;
            m_foundDescriptions.append(url.toString());
            fetchDescription(url, [this, url](bool ok, const QString &name, const QString &model,
                                              const QString &control) {
                if (ok && m_scanning) {
                    m_scanResults.append(Tv{name, model, url.toString(), control, true});
                    rebuildTvsCache();
                }
            });
        }
    });
    refreshStatus();
}

void Backend::start() {
    loadPlaylist();
    scan();
}

// --- state and status -------------------------------------------------------

void Backend::setState(State state, int errorCode, const QString &errorArg) {
    const State previous = m_state;
    m_state = state;
    m_errorCode = errorCode;
    m_errorArg = errorArg;
    refreshStatus();
    updatePollTimer();
    // waitingForSchedule reads the state, so crossing into or out of it is
    // a schedule change as far as QML is concerned.
    if ((previous == State::Waiting) != (state == State::Waiting))
        emit scheduleChanged();
}

void Backend::refreshStatus() {
    QString text;
    switch (m_state) {
    case State::Idle:
        text = m_items.isEmpty() ? tr("Add media, then render the loop.") : tr("Playlist ready. Render the loop.");
        break;
    case State::Scanning:
        text = tr("Scanning for TVs…");
        break;
    case State::Ready:
        text = m_tvs.isEmpty() ? tr("No TV found on this network.")
                               : tr("Found %1 TV(s).").arg(m_tvs.size());
        break;
    case State::Working:
        text = tr("Contacting the TV…");
        break;
    case State::Rendering:
        text = tr("Rendering the loop…");
        break;
    case State::Rendered:
        text = tr("Rendered. Press Start signage.");
        break;
    case State::Signage:
        text = tr("Signage playing.");
        break;
    case State::Waiting:
        text = tr("Waiting for the scheduled time.");
        break;
    case State::Stopped:
        text = tr("Stopped.");
        break;
    case State::Error:
        if (m_errorCode > 0)
            text = tr("The TV returned error %1.").arg(m_errorCode);
        else if (m_errorCode == -4)
            text = tr("ffmpeg was not found. Install it to render the loop.");
        else if (m_errorCode == -5)
            text = tr("Add at least one item first.");
        else if (m_errorCode == -6)
            text = tr("No font was found to draw text slides.");
        else if (m_errorCode == -7)
            text = tr("Choose at least one TV first.");
        else if (m_errorCode == -8)
            text = tr("A playlist file is missing: %1").arg(m_errorArg);
        else if (m_errorCode == -9)
            text = tr("The file picker is unavailable.");
        else if (m_errorCode == -10)
            text = tr("None of those files is a supported image or video.");
        else if (m_errorCode == -11)
            text = tr("Rendering failed. Check the files can be read by ffmpeg.");
        else
            text = tr("Something went wrong. Check that the TV is on and on the same network.");
        break;
    }
    if (text != m_statusText) {
        m_statusText = text;
        emit statusChanged();
    }
}

QUrl Backend::previewUrl() const {
    return m_previewAvailable ? QUrl::fromLocalFile(outputPath()) : QUrl();
}

void Backend::refreshPreview() {
    // The preview shows the rendered loop itself, so it only exists while
    // that file is current: a playlist edit (or a render in flight) makes
    // the file stale, and playing it back would hide exactly the mistakes
    // the preview is there to catch.
    const bool now = !m_rendering && !m_dirty && QFileInfo::exists(outputPath());
    if (now == m_previewAvailable)
        return;
    m_previewAvailable = now;
    emit previewChanged();
}

void Backend::updatePollTimer() {
    if (m_monitoring && m_signage && !m_startingSignage) {
        if (!m_poll->isActive())
            m_poll->start();
        scheduleClockTimer();
    } else {
        m_poll->stop();
        m_clockTimer->stop();
    }
}

void Backend::setMonitoring(bool active) {
    m_monitoring = active;
    updatePollTimer();
}

void Backend::setResolutionHeight(int height) {
    const int clamped = height > 720 ? 1080 : 720;
    if (clamped == m_resolutionHeight)
        return;
    m_resolutionHeight = clamped;
    m_dirty = true;
    emit resolutionChanged();
    refreshPreview();
}

void Backend::setFadeSeconds(double seconds) {
    const double clamped = qBound(0.0, seconds, 5.0);
    if (qAbs(clamped - m_fadeSeconds) < 0.001)
        return;
    m_fadeSeconds = clamped;
    m_dirty = true;
    emit settingsChanged();
    savePlaylist();
}

void Backend::setKenBurns(bool enabled) {
    if (enabled == m_kenBurns)
        return;
    m_kenBurns = enabled;
    m_dirty = true;
    emit settingsChanged();
    savePlaylist();
}

// --- playlist -----------------------------------------------------------------

QString Backend::appDir() const {
    if (!m_appDataDir.isEmpty())
        return m_appDataDir;
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
}

QString Backend::outputPath() const {
    return appDir() + "/loop.mp4";
}

QString Backend::cacheDir() const {
    return appDir() + "/render";
}

QString Backend::settingsPath() const {
    return appDir() + "/settings.json";
}

// The schedule and the wanted-signage flag live beside the playlist, in
// their own file: `loop play` under systemd, the window, and `loop stop`
// are separate processes that must agree on the intent, and each of them
// saves atomically what the others then read.
void Backend::loadSettings() {
    m_schedule = Schedule{};
    m_wantSignage = false;
    m_settingsMtime = 0;
    QFile file(settingsPath());
    if (file.open(QIODevice::ReadOnly)) {
        m_settingsMtime = QFileInfo(file).lastModified().toMSecsSinceEpoch();
        const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
        const QJsonObject schedule = root.value("schedule").toObject();
        m_schedule.enabled = schedule.value("enabled").toBool();
        m_schedule.startMin = qBound(0, schedule.value("startMin").toInt(m_schedule.startMin), 1439);
        m_schedule.endMin = qBound(0, schedule.value("endMin").toInt(m_schedule.endMin), 1439);
        const QJsonArray days = schedule.value("days").toArray();
        for (int i = 0; i < 7 && i < days.size(); ++i)
            m_schedule.days[i] = days.at(i).toBool();
        m_wantSignage = root.value("wantSignage").toBool();
    }
    m_scheduleActiveNow = isWithinSchedule(m_schedule, QDateTime::currentDateTime());
    emit scheduleChanged();
}

void Backend::saveSettings() {
    QDir().mkpath(appDir());
    QJsonArray days;
    for (bool day : m_schedule.days)
        days.append(day);
    const QJsonObject root{{"schedule",
                            QJsonObject{{"enabled", m_schedule.enabled},
                                        {"startMin", m_schedule.startMin},
                                        {"endMin", m_schedule.endMin},
                                        {"days", days}}},
                           {"wantSignage", m_wantSignage}};
    const QString path = settingsPath();
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (file.commit())
        m_settingsMtime = QFileInfo(path).lastModified().toMSecsSinceEpoch();
}

bool Backend::reloadSettingsIfChanged() {
    const QFileInfo info(settingsPath());
    const qint64 mtime = info.exists() ? info.lastModified().toMSecsSinceEpoch() : 0;
    if (mtime == m_settingsMtime)
        return false;
    loadSettings();
    return true;
}

void Backend::setSignageWanted(bool wanted) {
    if (wanted == m_wantSignage)
        return;
    m_wantSignage = wanted;
    saveSettings();
    emit scheduleChanged();
}

void Backend::setScheduleEnabled(bool enabled) {
    if (enabled == m_schedule.enabled)
        return;
    m_schedule.enabled = enabled;
    saveSettings();
    emit scheduleChanged();
    evaluateSchedule();
}

void Backend::setScheduleStartHour(int hour) {
    const int minutes = qBound(0, hour, 23) * 60 + (m_schedule.startMin % 60);
    if (minutes == m_schedule.startMin)
        return;
    m_schedule.startMin = minutes;
    saveSettings();
    emit scheduleChanged();
    evaluateSchedule();
}

void Backend::setScheduleStartMinute(int minute) {
    const int minutes = (m_schedule.startMin / 60) * 60 + qBound(0, minute, 59);
    if (minutes == m_schedule.startMin)
        return;
    m_schedule.startMin = minutes;
    saveSettings();
    emit scheduleChanged();
    evaluateSchedule();
}

void Backend::setScheduleEndHour(int hour) {
    const int minutes = qBound(0, hour, 23) * 60 + (m_schedule.endMin % 60);
    if (minutes == m_schedule.endMin)
        return;
    m_schedule.endMin = minutes;
    saveSettings();
    emit scheduleChanged();
    evaluateSchedule();
}

void Backend::setScheduleEndMinute(int minute) {
    const int minutes = (m_schedule.endMin / 60) * 60 + qBound(0, minute, 59);
    if (minutes == m_schedule.endMin)
        return;
    m_schedule.endMin = minutes;
    saveSettings();
    emit scheduleChanged();
    evaluateSchedule();
}

QVariantList Backend::scheduleDays() const {
    QVariantList days;
    for (bool day : m_schedule.days)
        days.append(day);
    return days;
}

void Backend::setScheduleDay(int index, bool enabled) {
    if (index < 0 || index > 6 || m_schedule.days[index] == enabled)
        return;
    m_schedule.days[index] = enabled;
    saveSettings();
    emit scheduleChanged();
    evaluateSchedule();
}

bool Backend::isWithinSchedule(const Schedule &schedule, const QDateTime &when) {
    if (!schedule.enabled)
        return true;
    const int minutes = when.time().hour() * 60 + when.time().minute();
    const int today = when.date().dayOfWeek() - 1; // Monday = 0
    if (schedule.startMin == schedule.endMin)
        return schedule.days[today];
    if (schedule.startMin < schedule.endMin)
        return schedule.days[today] && minutes >= schedule.startMin && minutes < schedule.endMin;
    // Overnight: past midnight belongs to the day the window opened on,
    // which is yesterday — and on a Monday that is last week's Sunday.
    return (schedule.days[today] && minutes >= schedule.startMin)
           || (schedule.days[(today + 6) % 7] && minutes < schedule.endMin);
}

void Backend::evaluateSchedule() {
    // Another Loop process (the service, the window, `loop stop`) owns the
    // same intent file: take its word over ours before deciding anything.
    reloadSettingsIfChanged();
    const bool active = isWithinSchedule(m_schedule, QDateTime::currentDateTime());
    if (active != m_scheduleActiveNow) {
        m_scheduleActiveNow = active;
        emit scheduleChanged();
    }
    if (!m_wantSignage) {
        // The intent was withdrawn elsewhere (a deliberate stop): end any
        // playback we are hosting, forgetting the position like a stop
        // pressed here would, and leave Waiting behind.
        if (m_signage) {
            stopPlayback(true);
            setState(State::Stopped);
        } else if (m_state == State::Waiting) {
            setState(State::Stopped);
        }
        return;
    }
    if (!active) {
        if (m_signage) {
            stopPlayback();
            setState(State::Waiting);
        } else if (!m_rendering && !m_startingSignage && m_state != State::Waiting) {
            setState(State::Waiting);
        }
        return;
    }
    if (m_signage || m_startingSignage || m_rendering || m_items.isEmpty())
        return;
    if (chosenCount() == 0) {
        // The TV was off when the window opened: keep looking, so it
        // joins the showing on its own when it powers up.
        if (!m_scanning)
            scan();
        return;
    }
    startSignage();
}

QString Backend::serviceUnitPath(const QString &configHome) {
    return configHome + "/systemd/user/loop.service";
}

QString Backend::serviceUnitContents(const QString &executablePath) {
    // The same unit the repository ships in share/loop.service, with the
    // binary that is running right now as the thing to run: a build under
    // ~/.local and a packaged /usr/bin/loop both start the loop they came
    // with. Restart=on-failure brings `loop play` back after a crash —
    // including kill -9, where the saved position resumes the showing.
    return "[Unit]\n"
           "Description=Loop digital signage\n"
           "After=network-online.target\n"
           "Wants=network-online.target\n"
           "\n"
           "[Service]\n"
           "Type=simple\n"
           "ExecStart=" + executablePath + " play\n"
           "Restart=on-failure\n"
           "RestartSec=5\n"
           "\n"
           "[Install]\n"
           "WantedBy=default.target\n";
}

namespace {

bool runSystemctl(const QString &systemctl, const QStringList &args, QString *output) {
    if (systemctl.isEmpty())
        return false;
    QProcess process;
    process.setProgram(systemctl);
    process.setArguments(args);
    process.start();
    if (!process.waitForFinished(60000))
        return false;
    if (output)
        *output = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}

} // namespace

bool Backend::installServiceUnit(const QString &configHome, const QString &executablePath,
                                 const QString &systemctl, QString *error) {
    const QString unitPath = serviceUnitPath(configHome);
    const QString directory = QFileInfo(unitPath).absolutePath();
    QFile unit(unitPath);
    if (!QDir().mkpath(directory) || !unit.open(QIODevice::WriteOnly)
        || unit.write(serviceUnitContents(executablePath).toUtf8()) < 0) {
        if (error)
            *error = directory;
        return false;
    }
    unit.close();
    return runSystemctl(systemctl, {"--user", "daemon-reload"}, nullptr)
           && runSystemctl(systemctl, {"--user", "enable", "--now", "loop.service"}, nullptr);
}

bool Backend::uninstallServiceUnit(const QString &configHome, const QString &systemctl, QString *error) {
    // Disabling a service that was never installed is not an error worth
    // reporting: the file going away is the uninstall.
    runSystemctl(systemctl, {"--user", "disable", "--now", "loop.service"}, nullptr);
    const QString unitPath = serviceUnitPath(configHome);
    if (QFileInfo::exists(unitPath) && !QFile::remove(unitPath)) {
        if (error)
            *error = unitPath;
        return false;
    }
    return runSystemctl(systemctl, {"--user", "daemon-reload"}, nullptr);
}

Backend::ServiceInfo Backend::serviceStatus(const QString &configHome, const QString &systemctl) {
    ServiceInfo info;
    info.unitPath = serviceUnitPath(configHome);
    info.installed = QFileInfo::exists(info.unitPath);
    QString output;
    info.enabled = runSystemctl(systemctl, {"--user", "is-enabled", "loop.service"}, &output)
                   && output == "enabled";
    output.clear();
    info.active = runSystemctl(systemctl, {"--user", "is-active", "loop.service"}, &output)
                  && output == "active";
    return info;
}

void Backend::loadPlaylist() {
    loadSettings();
    QDir().mkpath(appDir());
    m_items.clear();
    // The loop on disk says nothing about what its clock items showed, so
    // the next start formats them fresh instead of trusting a stale file.
    m_clockSnapshot.clear();
    m_clockRenderedAt = {};
    m_pendingClockRefresh = false;
    QFile file(appDir() + "/playlist.json");
    if (file.open(QIODevice::ReadOnly)) {
        const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
        // Playlists saved before transitions existed have neither key, so the
        // one-second fade and photo motion simply become the defaults.
        m_fadeSeconds = qBound(0.0, root.value("fadeSeconds").toDouble(1.0), 5.0);
        m_kenBurns = root.value("kenBurns").toBool(true);
        for (const QJsonValue &value : root.value("items").toArray()) {
            const QJsonObject object = value.toObject();
            Item item;
            item.kind = object.value("kind").toString();
            item.path = object.value("path").toString();
            item.title = object.value("title").toString();
            item.text = object.value("text").toString();
            item.timeFormat = object.value("timeFormat").toString();
            item.dateFormat = object.value("dateFormat").toString();
            item.refreshSec = object.value("refresh").toInt(0);
            item.duration = object.value("duration").toInt(8);
            item.kenBurns = object.value("kenBurns").toBool(true);
            item.kenBurnsDirection = normalizedKenBurnsDirection(object.value("kenBurnsDirection").toString());
            item.fromWatch = object.value("watch").toBool();
            if (item.kind == "image" || item.kind == "video" || item.kind == "text" || item.kind == "clock")
                m_items.append(item);
        }
        m_watchFolder = cleanWatchPath(root.value("watchFolder").toString());
        m_watchFolderEnabled = root.value("watchFolderEnabled").toBool();
    }
    if (m_watchFolder.isEmpty())
        m_watchFolderEnabled = false;
    // A fresh load re-baselines the folder: the first sync after it adopts
    // what is there without counting it as a change worth a re-render.
    m_watchSeen.clear();
    m_watchApplied.clear();
    m_watchSyncPending = false;
    m_watchState = m_watchFolderEnabled ? WatchState::Watching : WatchState::Off;
    configureWatchWatcher();
    loadPositions();
    emit settingsChanged();
    m_dirty = !QFileInfo::exists(outputPath());
    rebuildItemsCache();
    refreshWatchStatus();
    if (m_watchFolderEnabled && !m_watchFolder.isEmpty())
        m_watchTimer->start(1);
    if (m_state == State::Idle)
        refreshStatus();
}

void Backend::savePlaylist() {
    QDir().mkpath(appDir());
    QJsonArray array;
    for (const Item &item : m_items) {
        array.append(QJsonObject{{"kind", item.kind},
                                 {"path", item.path},
                                 {"title", item.title},
                                 {"text", item.text},
                                 {"timeFormat", item.timeFormat},
                                 {"dateFormat", item.dateFormat},
                                 {"refresh", item.refreshSec},
                                 {"duration", item.duration},
                                 {"kenBurns", item.kenBurns},
                                 {"kenBurnsDirection", item.kenBurnsDirection},
                                 {"watch", item.fromWatch}});
    }
    QSaveFile file(appDir() + "/playlist.json");
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(QJsonObject{{"items", array},
                                          {"fadeSeconds", m_fadeSeconds},
                                          {"kenBurns", m_kenBurns},
                                          {"watchFolder", m_watchFolder},
                                          {"watchFolderEnabled", m_watchFolderEnabled}})
                   .toJson(QJsonDocument::Indented));
    file.commit();
}

void Backend::rebuildItemsCache() {
    QVariantList cache;
    for (const Item &item : m_items) {
        QString title = item.title;
        QString text = item.text;
        if (item.kind == "clock") {
            // The list shows what the clock slide would draw right now; the
            // baked-in lines refresh with the loop itself.
            const QStringList lines =
                clockSlideLines(effectiveTimeFormat(item), effectiveDateFormat(item), QDateTime::currentDateTime(),
                                QLocale());
            title = lines.value(0);
            text = lines.value(1);
        } else if (item.kind == "text") {
            if (title.isEmpty())
                title = item.text.split('\n').value(0);
        } else if (title.isEmpty()) {
            title = QFileInfo(item.path).fileName();
        }
        cache.append(QVariantMap{{"kind", item.kind},
                                 {"title", title},
                                 {"text", text},
                                 {"path", item.path},
                                 {"timeFormat", item.timeFormat},
                                 {"dateFormat", item.dateFormat},
                                 {"refresh", item.refreshSec},
                                 {"duration", item.duration},
                                 {"kenBurns", item.kenBurns},
                                 {"kenBurnsDirection", item.kenBurnsDirection},
                                 {"watch", item.fromWatch},
                                 {"missing", item.kind != "text" && item.kind != "clock"
                                               && !QFileInfo::exists(item.path)}});
    }
    m_itemsCache = cache;
    emit itemsChanged();
    refreshPreview();
}

void Backend::rebuildTvsCache() {
    QVariantList cache;
    for (const Tv &tv : m_tvs) {
        cache.append(QVariantMap{{"name", tv.name},
                                 {"model", tv.model},
                                 {"descriptionUrl", tv.descriptionUrl},
                                 {"chosen", tv.chosen}});
    }
    m_tvsCache = cache;
    emit tvsChanged();
}

int Backend::chosenCount() const {
    int count = 0;
    for (const Tv &tv : m_tvs)
        count += tv.chosen ? 1 : 0;
    return count;
}

QString Backend::kindForPath(const QString &path) {
    if (suffixIn(path, {"jpg", "jpeg", "png", "gif", "webp", "bmp", "avif"}))
        return "image";
    if (suffixIn(path, {"mp4", "mkv", "mov", "avi", "webm", "m4v", "mpg", "mpeg"}))
        return "video";
    return {};
}

QStringList Backend::supportedWatchPaths(const QStringList &paths) {
    QStringList supported;
    for (const QString &path : paths) {
        const QString cleaned = cleanWatchPath(path);
        // A dot-file is a browser's or a copy tool's scratch file, never a sign.
        if (cleaned.isEmpty() || QFileInfo(cleaned).fileName().startsWith('.')
            || kindForPath(cleaned).isEmpty() || supported.contains(cleaned))
            continue;
        supported.append(cleaned);
    }
    std::sort(supported.begin(), supported.end(), [](const QString &a, const QString &b) {
        const QString nameA = QFileInfo(a).fileName().toLower();
        const QString nameB = QFileInfo(b).fileName().toLower();
        return nameA != nameB ? nameA < nameB : a < b;
    });
    return supported;
}

Backend::WatchPlan Backend::watchPlan(const QVector<WatchRef> &current, const QStringList &presentPaths) {
    const QStringList present = supportedWatchPaths(presentPaths);
    WatchPlan plan;
    QStringList known;
    for (const WatchRef &ref : current) {
        const QString cleaned = cleanWatchPath(ref.path);
        if (!cleaned.isEmpty() && !known.contains(cleaned))
            known.append(cleaned);
        if (ref.fromWatch && !cleaned.isEmpty() && !present.contains(cleaned)
            && !plan.removePaths.contains(cleaned))
            plan.removePaths.append(cleaned);
    }
    for (const QString &path : present) {
        if (known.contains(path))
            plan.adoptPaths.append(path);
        else
            plan.addPaths.append(path);
    }
    return plan;
}

void Backend::addMedia() {
    if (!m_picker) {
        setState(State::Error, -9);
        return;
    }
    m_picker->openMedia();
}

void Backend::addMediaUrls(const QList<QUrl> &urls) {
    int added = 0;
    for (const QUrl &url : urls) {
        const QString path = url.toLocalFile();
        const QString kind = kindForPath(path);
        if (kind.isEmpty() || !QFileInfo::exists(path))
            continue;
        Item item;
        item.kind = kind;
        item.path = path;
        item.duration = kind == "image" ? 8 : 0;
        m_items.append(item);
        ++added;
    }
    if (added == 0) {
        if (!urls.isEmpty())
            setState(State::Error, -10);
        return;
    }
    m_dirty = true;
    rebuildItemsCache();
    savePlaylist();
    if (m_state == State::Error || m_state == State::Idle)
        setState(State::Idle);
}

void Backend::addTextSlide(const QString &title, const QString &text, int duration) {
    if (title.trimmed().isEmpty() && text.trimmed().isEmpty())
        return;
    Item item;
    item.kind = "text";
    item.title = title.trimmed();
    item.text = text.trimmed();
    item.duration = qBound(2, duration, 600);
    m_items.append(item);
    m_dirty = true;
    rebuildItemsCache();
    savePlaylist();
    if (m_state == State::Error || m_state == State::Idle)
        setState(State::Idle);
}

void Backend::addClockSlide(const QString &timeFormat, const QString &dateFormat, int duration, int refreshSec) {
    Item item;
    item.kind = "clock";
    item.timeFormat = timeFormat.trimmed();
    item.dateFormat = dateFormat.trimmed();
    if (item.timeFormat.isEmpty() && item.dateFormat.isEmpty())
        item.timeFormat = QStringLiteral("HH:mm");
    item.refreshSec = qBound(0, refreshSec, 86400);
    item.duration = qBound(2, duration, 600);
    m_items.append(item);
    m_dirty = true;
    rebuildItemsCache();
    savePlaylist();
    if (m_state == State::Error || m_state == State::Idle)
        setState(State::Idle);
}

void Backend::removeItem(int index) {
    if (index < 0 || index >= m_items.size())
        return;
    m_items.remove(index);
    m_dirty = true;
    rebuildItemsCache();
    savePlaylist();
    if (m_state == State::Idle)
        refreshStatus();
}

void Backend::moveItem(int index, int delta) {
    const int target = index + delta;
    if (index < 0 || index >= m_items.size() || target < 0 || target >= m_items.size())
        return;
    m_items.swapItemsAt(index, target);
    m_dirty = true;
    rebuildItemsCache();
    savePlaylist();
}

void Backend::setItemDuration(int index, int seconds) {
    if (index < 0 || index >= m_items.size())
        return;
    Item &item = m_items[index];
    item.duration = item.kind == "video" ? qMax(0, seconds) : qBound(2, seconds, 600);
    m_dirty = true;
    rebuildItemsCache();
    savePlaylist();
}

void Backend::setItemKenBurns(int index, bool enabled) {
    if (index < 0 || index >= m_items.size() || m_items.at(index).kind != "image")
        return;
    Item &item = m_items[index];
    if (item.kenBurns == enabled)
        return;
    item.kenBurns = enabled;
    m_dirty = true;
    rebuildItemsCache();
    savePlaylist();
}

void Backend::setItemKenBurnsDirection(int index, const QString &direction) {
    if (index < 0 || index >= m_items.size() || m_items.at(index).kind != "image")
        return;
    Item &item = m_items[index];
    const QString normalized = normalizedKenBurnsDirection(direction);
    if (item.kenBurnsDirection == normalized)
        return;
    item.kenBurnsDirection = normalized;
    m_dirty = true;
    rebuildItemsCache();
    savePlaylist();
}

void Backend::cycleItemKenBurnsDirection(int index) {
    if (index < 0 || index >= m_items.size() || m_items.at(index).kind != "image")
        return;
    static const QStringList directions{"in", "out", "left", "right"};
    const int current = directions.indexOf(normalizedKenBurnsDirection(m_items.at(index).kenBurnsDirection));
    setItemKenBurnsDirection(index, directions.value((current + 1) % directions.size()));
}
// --- watch folder -----------------------------------------------------------------

void Backend::chooseWatchFolder() {
    if (!m_picker) {
        setState(State::Error, -9);
        return;
    }
    m_picker->openFolder();
}

void Backend::setWatchFolder(const QString &path) {
    const QString cleaned = cleanWatchPath(path);
    bool demoted = false;
    if (cleaned.isEmpty()) {
        // Clearing the folder adopts its items as a plain manual playlist.
        for (Item &item : m_items) {
            if (item.fromWatch) {
                item.fromWatch = false;
                demoted = true;
            }
        }
    }
    const bool changed = cleaned != m_watchFolder;
    m_watchFolder = cleaned;
    m_watchFolderEnabled = !cleaned.isEmpty();
    if (changed) {
        m_watchSeen.clear();
        m_watchApplied.clear();
    }
    m_watchState = m_watchFolderEnabled ? WatchState::Watching : WatchState::Off;
    configureWatchWatcher();
    if (demoted)
        rebuildItemsCache();
    savePlaylist();
    refreshWatchStatus();
    if (m_watchFolderEnabled)
        m_watchTimer->start(1);
}

void Backend::setWatchFolderEnabled(bool enabled) {
    const bool wanted = enabled && !m_watchFolder.isEmpty();
    if (wanted == m_watchFolderEnabled)
        return;
    m_watchFolderEnabled = wanted;
    m_watchState = wanted ? WatchState::Watching : WatchState::Off;
    if (wanted) {
        configureWatchWatcher();
    } else {
        m_watchTimer->stop();
        m_watchSyncPending = false;
        if (!m_watchWatcher->directories().isEmpty())
            m_watchWatcher->removePaths(m_watchWatcher->directories());
    }
    savePlaylist();
    refreshWatchStatus();
    if (wanted)
        m_watchTimer->start(1);
}

void Backend::refreshWatchStatus() {
    QString text;
    bool problem = false;
    if (!m_watchFolder.isEmpty()) {
        if (!m_watchFolderEnabled) {
            text = tr("Watch folder is off: %1").arg(m_watchFolder);
        } else if (m_watchState == WatchState::Empty) {
            text = tr("Watch folder is empty: %1").arg(m_watchFolder);
        } else if (m_watchState == WatchState::Unavailable) {
            text = tr("Watch folder is unavailable: %1").arg(m_watchFolder);
            problem = true;
        } else {
            text = tr("Watching %1").arg(m_watchFolder);
        }
    }
    // One signal for the folder, its switch, and this line: QML binds all.
    if (text != m_watchStatusText || problem != m_watchProblem) {
        m_watchStatusText = text;
        m_watchProblem = problem;
        emit watchFolderChanged();
    }
}

void Backend::configureWatchWatcher() {
    if (!m_watchWatcher->directories().isEmpty())
        m_watchWatcher->removePaths(m_watchWatcher->directories());
    if (m_watchFolderEnabled && QFileInfo(m_watchFolder).isDir())
        m_watchWatcher->addPath(m_watchFolder);
}

void Backend::schedulePendingWatchSync() {
    if (!m_watchSyncPending)
        return;
    m_watchSyncPending = false;
    if (m_watchFolderEnabled && !m_watchFolder.isEmpty())
        m_watchTimer->start(1);
}

void Backend::maybeAutoRefresh(bool changed) {
    if (!changed || !m_signage || m_startingSignage || m_rendering)
        return;
    // Autonomous mode: the folder changed the playlist while the signs are
    // up, so render the new loop and replay it without anybody touching a
    // button. A failed render keeps the old loop on the TVs.
    m_watchRefreshAfterRender = true;
    render();
    if (!m_rendering)
        m_watchRefreshAfterRender = false;
}

void Backend::syncWatchFolder() {
    if (!m_watchFolderEnabled || m_watchFolder.isEmpty())
        return;
    if (m_rendering || m_startingSignage) {
        // Mutating the playlist mid-render would move the indices its jobs
        // point at; finishRender and the cast's end reschedule this instead.
        m_watchSyncPending = true;
        return;
    }
    const QFileInfo folderInfo(m_watchFolder);
    if (!folderInfo.exists() || !folderInfo.isDir() || !folderInfo.isReadable()) {
        // Reported, and nothing else happens: the playlist and whatever is
        // on the TVs stay exactly as they are. The watcher has lost a
        // deleted folder, so retry until it comes back.
        m_watchState = WatchState::Unavailable;
        m_watchSeen.clear();
        refreshWatchStatus();
        m_watchTimer->start(5000);
        return;
    }
    if (!m_watchWatcher->directories().contains(m_watchFolder))
        m_watchWatcher->addPath(m_watchFolder);
    QStringList present;
    for (const QFileInfo &info :
         QDir(m_watchFolder).entryInfoList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name))
        present.append(info.absoluteFilePath());
    QMap<QString, QString> signatures;
    for (const QString &path : supportedWatchPaths(present)) {
        const QFileInfo info(path);
        signatures.insert(path, QString::number(info.size()) + '@'
                                    + QString::number(info.lastModified().toMSecsSinceEpoch()));
    }
    m_watchState = signatures.isEmpty() ? WatchState::Empty : WatchState::Watching;
    refreshWatchStatus();
    if (signatures != m_watchSeen) {
        // Something appeared, went, or is still being written: wait one
        // beat and scan again, so a half-copied video is never rendered.
        m_watchSeen = signatures;
        m_watchTimer->start(1000);
        return;
    }

    QVector<WatchRef> current;
    for (const Item &item : m_items) {
        if (item.kind != "text")
            current.append(WatchRef{item.path, item.fromWatch});
    }
    const WatchPlan plan = watchPlan(current, signatures.keys());
    bool contentChanged = false;
    for (const Item &item : m_items) {
        if (!item.fromWatch)
            continue;
        const QString cleaned = cleanWatchPath(item.path);
        if (signatures.contains(cleaned) && m_watchApplied.value(cleaned) != signatures.value(cleaned)
            && m_watchApplied.contains(cleaned))
            contentChanged = true;
    }
    bool structural = false;
    bool listChanged = false;
    for (int i = m_items.size() - 1; i >= 0; --i) {
        if (m_items.at(i).fromWatch && plan.removePaths.contains(cleanWatchPath(m_items.at(i).path))) {
            m_items.remove(i);
            structural = true;
            listChanged = true;
        }
    }
    for (Item &item : m_items) {
        if (item.kind != "text" && !item.fromWatch && plan.adoptPaths.contains(cleanWatchPath(item.path))) {
            // Adopting a file already in the playlist changes who owns it,
            // not what is on it: save that, but no re-render for it alone.
            item.fromWatch = true;
            structural = true;
        }
    }
    for (const QString &path : plan.addPaths) {
        Item item;
        item.kind = kindForPath(path);
        item.path = path;
        item.duration = item.kind == "image" ? 8 : 0;
        item.fromWatch = true;
        m_items.append(item);
        structural = true;
        listChanged = true;
    }
    m_watchApplied = signatures;
    if (structural) {
        rebuildItemsCache();
        savePlaylist();
    }
    if (listChanged || contentChanged)
        m_dirty = true;
    maybeAutoRefresh(listChanged || contentChanged);
}

void Backend::loadPositions() {
    m_hasSaved = false;
    m_savedSec = 0;
    m_savedDuration = 0;
    m_savedSize = 0;
    m_savedMtime = 0;
    QFile file(appDir() + "/positions.json");
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    if (root.isEmpty())
        return;
    m_savedSec = root.value("sec").toDouble();
    m_savedDuration = root.value("duration").toDouble();
    m_savedSize = root.value("size").toVariant().toLongLong();
    m_savedMtime = root.value("mtime").toVariant().toLongLong();
    m_hasSaved = m_savedSec > 0;
}

void Backend::savePositions() {
    QDir().mkpath(appDir());
    const QJsonObject root{{"sec", qRound(m_savedSec * 1000) / 1000.0},
                           {"duration", qRound(m_savedDuration * 1000) / 1000.0},
                           {"size", m_savedSize},
                           {"mtime", m_savedMtime}};
    QSaveFile file(appDir() + "/positions.json");
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    file.commit();
}

double Backend::savedResumeSec() {
    if (!m_hasSaved)
        return 0;
    // A re-rendered loop is a different video at the same URL; a position
    // saved against the old file would resume into the wrong content.
    const QFileInfo output(outputPath());
    if (m_savedSize != output.size() || m_savedMtime != output.lastModified().toSecsSinceEpoch()) {
        m_hasSaved = false;
        m_savedSec = 0;
        savePositions();
        return 0;
    }
    return m_savedSec > 3 ? m_savedSec : 0;
}

void Backend::setTvChosen(int index, bool chosen) {
    if (index < 0 || index >= m_tvs.size())
        return;
    m_tvs[index].chosen = chosen;
    rebuildTvsCache();
}

void Backend::setTvDescriptionUrl(const QString &url) {
    m_tvs = {Tv{{}, {}, url, {}, true}};
    rebuildTvsCache();
}

// --- pure helpers ---------------------------------------------------------------

QString Backend::mimeForUrl(const QUrl &url) {
    const QString suffix = QFileInfo(url.path()).suffix().toLower();
    if (suffix == "mp4")
        return "video/mp4";
    if (suffix == "mkv")
        return "video/x-matroska";
    if (suffix == "avi")
        return "video/x-msvideo";
    if (suffix == "ts")
        return "video/vnd.dlna.mpeg-tts";
    if (suffix == "webm")
        return "video/webm";
    if (suffix == "mov")
        return "video/quicktime";
    if (suffix == "mpg" || suffix == "mpeg")
        return "video/mpeg";
    return {};
}

QString Backend::protocolInfoFor(const QUrl &url, const QString &mimeOverride, const QString &features) {
    QString mime = mimeOverride.split(';').value(0).trimmed().toLower();
    if (mime.isEmpty())
        mime = mimeForUrl(url);
    if (mime.isEmpty())
        mime = "application/octet-stream";
    if (mime == "video/mp4")
        return "http-get:*:video/mp4:DLNA.ORG_PN=AVC_MP4_HD_720p_AAC;DLNA.ORG_CI=0";
    return "http-get:*:" + mime + ":" + (features.isEmpty() ? "*" : features);
}

QString Backend::didlMetadata(const QString &title, const QUrl &url, const QString &mimeOverride,
                              const QString &features) {
    QString shown = title.trimmed();
    if (shown.isEmpty()) {
        shown = QFileInfo(url.path()).fileName();
        if (shown.isEmpty() || !shown.contains('.'))
            shown = QStringLiteral("Loop");
    }
    QString mime = mimeOverride.split(';').value(0).trimmed().toLower();
    if (mime.isEmpty())
        mime = mimeForUrl(url);
    const QString upnpClass = mime.startsWith("video/") || mime.isEmpty() ? "object.item.videoItem" : "object.item";
    return "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" "
           "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
           "xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\">"
           "<item id=\"0\" parentID=\"-1\" restricted=\"false\">"
           "<dc:title>" + xmlEscape(shown) + "</dc:title>"
           "<upnp:class>" + upnpClass + "</upnp:class>"
           "<res protocolInfo=\"" + protocolInfoFor(url, mimeOverride, features) + "\">"
           + xmlEscape(url.toString()) + "</res>"
           "</item></DIDL-Lite>";
}

QByteArray Backend::soapEnvelope(const QString &action, const QString &inner) {
    const QString body = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                         "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                         "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                         "<s:Body><u:" + action + " xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
                         + inner + "</u:" + action + "></s:Body></s:Envelope>";
    return body.toUtf8();
}

QString Backend::setUriInner(const QUrl &url, const QString &metadata) {
    // CurrentURIMetaData is a string holding XML. Samsung's parser does not
    // read it back out of a CDATA section — it answers error 714, Illegal
    // MIME type — so it goes out as escaped text, the way DLNA expects.
    return "<InstanceID>0</InstanceID><CurrentURI>" + xmlEscape(url.toString())
           + "</CurrentURI><CurrentURIMetaData>" + xmlEscape(metadata) + "</CurrentURIMetaData>";
}

bool Backend::parseDescription(const QByteArray &xml, QString *name, QString *model, QString *control) {
    const QString type = tagText(xml, "deviceType");
    if (!type.contains("MediaRenderer"))
        return false;
    if (name)
        *name = tagText(xml, "friendlyName");
    if (model)
        *model = tagText(xml, "modelName");
    if (control) {
        static const QRegularExpression service(R"(<service>(.*?)</service>)",
                                                QRegularExpression::DotMatchesEverythingOption);
        static const QRegularExpression typeTag(R"(<serviceType>([^<]*)</serviceType>)");
        static const QRegularExpression controlTag(R"(<controlURL>([^<]*)</controlURL>)");
        control->clear();
        const QString text = QString::fromUtf8(xml);
        auto it = service.globalMatch(text);
        while (it.hasNext()) {
            const QString block = it.next().captured(1);
            if (typeTag.match(block).captured(1).contains("AVTransport")) {
                *control = controlTag.match(block).captured(1);
                break;
            }
        }
        if (control->isEmpty())
            return false;
    }
    return true;
}

QString Backend::transportStateFromXml(const QByteArray &xml) {
    return tagText(xml, "CurrentTransportState");
}

double Backend::relTimeToSeconds(const QString &relTime) {
    const QStringList parts = relTime.trimmed().split(':');
    if (parts.size() == 3)
        return parts.value(0).toDouble() * 3600 + parts.value(1).toDouble() * 60 + parts.value(2).toDouble();
    if (parts.size() == 2)
        return parts.value(0).toDouble() * 60 + parts.value(1).toDouble();
    return 0;
}

QString Backend::secondsToRelTime(double seconds) {
    const long long total = qRound64(qMax(0.0, seconds));
    return QString("%1:%2:%3").arg(total / 3600).arg((total % 3600) / 60, 2, 10, QChar('0'))
        .arg(total % 60, 2, 10, QChar('0'));
}

int Backend::upnpErrorCode(const QByteArray &xml) {
    const QString code = tagText(xml, "errorCode");
    return code.isEmpty() ? 0 : code.toInt();
}

QString Backend::lanIpv4() {
    QString ifaceName;
    QFile route(QStringLiteral("/proc/net/route"));
    if (route.open(QIODevice::ReadOnly)) {
        const QStringList lines = QString::fromUtf8(route.readAll()).split('\n');
        for (const QString &line : lines.mid(1)) {
            const QStringList fields = line.simplified().split(' ');
            if (fields.size() > 2 && fields.value(1) == "00000000") {
                ifaceName = fields.value(0);
                break;
            }
        }
    }
    auto ipv4Of = [](const QNetworkInterface &iface) {
        for (const QNetworkAddressEntry &entry : iface.addressEntries()) {
            const QHostAddress address = entry.ip();
            if (address.protocol() == QAbstractSocket::IPv4Protocol && !address.isLoopback())
                return address.toString();
        }
        return QString();
    };
    if (!ifaceName.isEmpty()) {
        const QString found = ipv4Of(QNetworkInterface::interfaceFromName(ifaceName));
        if (!found.isEmpty())
            return found;
    }
    for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
        if (iface.flags().testFlag(QNetworkInterface::IsUp) && !iface.flags().testFlag(QNetworkInterface::IsLoopBack)) {
            const QString found = ipv4Of(iface);
            if (!found.isEmpty())
                return found;
        }
    }
    return {};
}

// --- clock formatting -----------------------------------------------------------

QString Backend::formatClockLine(const QString &format, const QDateTime &when, const QLocale &locale) {
    return format.isEmpty() ? QString() : locale.toString(when, format);
}

QStringList Backend::clockSlideLines(const QString &timeFormat, const QString &dateFormat, const QDateTime &when,
                                     const QLocale &locale) {
    if (timeFormat.trimmed().isEmpty() && dateFormat.trimmed().isEmpty())
        return {formatClockLine(QStringLiteral("HH:mm"), when, locale), {}};
    const QString timeLine = formatClockLine(timeFormat, when, locale);
    const QString dateLine = formatClockLine(dateFormat, when, locale);
    // The big bold line is the time when there is one, else the date.
    return timeFormat.trimmed().isEmpty() ? QStringList{dateLine, {}} : QStringList{timeLine, dateLine};
}

QString Backend::expandClockPlaceholders(const QString &text, const QDateTime &when, const QLocale &locale) {
    QString expanded = text;
    expanded.replace(QStringLiteral("{time}"), formatClockLine(QStringLiteral("HH:mm"), when, locale));
    expanded.replace(QStringLiteral("{date}"),
                     formatClockLine(QStringLiteral("dddd, d MMMM yyyy"), when, locale));
    expanded.replace(QStringLiteral("{weekday}"), formatClockLine(QStringLiteral("dddd"), when, locale));
    return expanded;
}

bool Backend::containsClockPlaceholder(const QString &text) {
    return text.contains(QStringLiteral("{time}")) || text.contains(QStringLiteral("{date}"))
           || text.contains(QStringLiteral("{weekday}"));
}

bool Backend::clockRefreshDue(const QStringList &rendered, const QStringList &current, const QDateTime &renderedAt,
                              const QDateTime &now, int intervalSec) {
    if (rendered == current)
        return false;
    if (intervalSec <= 0 || !renderedAt.isValid())
        return true;
    return now >= renderedAt.addSecs(intervalSec);
}

int Backend::secondsUntilClockChange(const QString &timeFormat, const QString &dateFormat, const QDateTime &now) {
    enum class Granularity { Never, Day, Hour, Minute, Second };
    auto finest = [](const QString &format) {
        Granularity found = Granularity::Never;
        bool quoted = false;
        for (int i = 0; i < format.size(); ++i) {
            const QChar c = format.at(i);
            if (c == QLatin1Char('\'')) {
                // A doubled quote is a literal quote, not a quoted section.
                if (quoted && i + 1 < format.size() && format.at(i + 1) == QLatin1Char('\''))
                    ++i;
                else
                    quoted = !quoted;
                continue;
            }
            if (quoted)
                continue;
            if (c == QLatin1Char('s'))
                return Granularity::Second;
            if (c == QLatin1Char('m'))
                found = Granularity::Minute;
            else if ((c == QLatin1Char('h') || c == QLatin1Char('H') || c == QLatin1Char('a')
                      || c == QLatin1Char('A')) && found != Granularity::Minute)
                found = Granularity::Hour;
            else if ((c == QLatin1Char('d') || c == QLatin1Char('M') || c == QLatin1Char('y'))
                     && found == Granularity::Never)
                found = Granularity::Day;
        }
        return found;
    };
    const Granularity timeG = finest(timeFormat);
    const Granularity dateG = finest(dateFormat);
    const Granularity g = timeG == Granularity::Never ? dateG
                            : dateG == Granularity::Never ? timeG
                                                           : qMax(timeG, dateG);
    switch (g) {
    case Granularity::Second:
        return 1;
    case Granularity::Minute: {
        const int sec = now.time().second();
        return sec == 0 ? 60 : 60 - sec;
    }
    case Granularity::Hour: {
        const int rem = 3600 - (now.time().minute() * 60 + now.time().second());
        return rem <= 0 ? 3600 : rem;
    }
    case Granularity::Day: {
        // Component arithmetic, not secsTo across midnight: the answer must
        // not depend on the host timezone's DST rules for that night.
        const int sinceMidnight = now.time().hour() * 3600 + now.time().minute() * 60 + now.time().second();
        const int rem = 86400 - sinceMidnight;
        return rem <= 0 ? 86400 : rem;
    }
    case Granularity::Never:
        return -1;
    }
    return -1;
}

QString Backend::fontFile(bool bold) {
    const QStringList candidates = bold
                                       ? QStringList{"/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
                                                     "/usr/share/fonts/noto/NotoSans-Bold.ttf",
                                                     "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
                                                     "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf"}
                                       : QStringList{"/usr/share/fonts/TTF/DejaVuSans.ttf",
                                                     "/usr/share/fonts/noto/NotoSans-Regular.ttf",
                                                     "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
                                                     "/usr/share/fonts/dejavu/DejaVuSans.ttf"};
    for (const QString &candidate : candidates) {
        if (QFileInfo::exists(candidate))
            return candidate;
    }
    const QString wanted = bold ? "Sans-Bold" : "Sans-Regular";
    QDirIterator it("/usr/share/fonts", QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        if (QFileInfo(path).fileName().contains(wanted) && path.endsWith(".ttf"))
            return path;
    }
    return {};
}

QStringList Backend::probeArgs(const QString &path) {
    return {"-v", "error", "-show_entries", "stream=codec_type", "-show_entries", "format=duration", "-of",
            "default=noprint_wrappers=1", path};
}

QString Backend::kenBurnsFilter(int w, int h, int durationSeconds, const QString &direction) {
    // The photo is scaled to twice the output size before zoompan crops it:
    // zooming straight from a small original makes the crop window jump in
    // whole pixels, and the drift looks like jitter. The 12% drift over the
    // whole item is slow enough to read as stillness with life in it.
    const int frames = qMax(1, durationSeconds) * 30;
    const QString progress = QStringLiteral("on/") + QString::number(qMax(1, frames - 1));
    const QString zoomed = QStringLiteral("1.12");
    const QString centeredX = QStringLiteral("(iw-iw/zoom)/2");
    QString zoom;
    QString x = centeredX;
    const QString normalized = normalizedKenBurnsDirection(direction);
    if (normalized == "out") {
        zoom = zoomed + "-" + QStringLiteral("0.12*") + progress;
    } else if (normalized == "left") {
        zoom = zoomed;
        x = QStringLiteral("(iw-iw/zoom)*(1-") + progress + ")";
    } else if (normalized == "right") {
        zoom = zoomed;
        x = QStringLiteral("(iw-iw/zoom)*") + progress;
    } else {
        zoom = QStringLiteral("1+0.12*") + progress;
    }
    const int wide = w * 2;
    const int tall = h * 2;
    return "[0:v]scale=" + QString::number(wide) + ':' + QString::number(tall)
           + ":force_original_aspect_ratio=decrease,pad=" + QString::number(wide) + ':' + QString::number(tall)
           + ":(ow-iw)/2:(oh-ih)/2,zoompan=z='" + zoom + "':x='" + x
           + "':y='(ih-ih/zoom)/2':d=" + QString::number(frames) + ":fps=30:s=" + QString::number(w) + 'x'
           + QString::number(h) + ",format=yuv420p[v]";
}

QStringList Backend::imageSegmentArgs(const QString &path, const QString &out, int duration, int w, int h) {
    return imageSegmentArgs(path, out, duration, w, h, false, "in");
}

QStringList Backend::imageSegmentArgs(const QString &path, const QString &out, int duration, int w, int h,
                                      bool kenBurns, const QString &kenBurnsDirection) {
    // Every segment carries a silent AAC track: the concat demuxer keeps only
    // the streams all segments share, so a silent segment would strip the
    // audio from the whole loop.
    if (!kenBurns) {
        return {"-y", "-loop", "1", "-framerate", "30", "-t", QString::number(duration), "-i", path,
                "-f",            "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000",
                "-filter_complex", "[0:v]" + videoFilterChain(w, h) + "[v];[1:a]aresample=48000[a]",
                "-map",          "[v]", "-map", "[a]", "-c:v", "libx264", "-profile:v", "main",
                "-level",        "4.1", "-preset", "veryfast", "-crf", "20",
                "-c:a",          "aac", "-b:a", "128k", "-shortest", out};
    }
    // One still in, exactly duration*30 zoompan frames out; -shortest then
    // stops the silent track at the same place the looped input did.
    return {"-y", "-i", path, "-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000",
            "-filter_complex", kenBurnsFilter(w, h, duration, kenBurnsDirection) + ";[1:a]aresample=48000[a]",
            "-map",            "[v]", "-map", "[a]", "-c:v", "libx264", "-profile:v", "main",
            "-level",          "4.1", "-preset", "veryfast", "-crf", "20",
            "-c:a",            "aac", "-b:a", "128k", "-shortest", out};
}

QStringList Backend::videoSegmentArgs(const QString &path, const QString &out, int durationCap, int w, int h,
                                      bool hasAudio) {
    QStringList args = {"-y", "-i", path};
    if (durationCap > 0)
        args += {"-t", QString::number(durationCap)};
    if (hasAudio) {
        args += {"-vf", videoFilterChain(w, h), "-c:v", "libx264", "-profile:v", "main",
                 "-level", "4.1", "-preset", "veryfast", "-crf", "20",
                 "-c:a", "aac", "-b:a", "128k", "-ar", "48000", "-ac", "2"};
    } else {
        args += {"-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000",
                 "-filter_complex", "[0:v]" + videoFilterChain(w, h) + "[v];[1:a]aresample=48000[a]",
                 "-map", "[v]", "-map", "[a]", "-c:v", "libx264", "-profile:v", "main",
                 "-level", "4.1", "-preset", "veryfast", "-crf", "20", "-c:a", "aac", "-b:a", "128k"};
    }
    args += {"-shortest", out};
    return args;
}

QStringList Backend::textSegmentArgs(const QString &out, const QString &titleFile, const QString &bodyFile,
                                     const QString &boldFont, const QString &regularFont, int duration, int w,
                                     int h) {
    const QString filter = "[0:v]drawtext=fontfile=" + filterEscape(boldFont)
                           + ":textfile=" + filterEscape(titleFile)
                           + ":fontsize=54:fontcolor=white:x=(w-text_w)/2:y=(h/2)-110:line_spacing=8,"
                             "drawtext=fontfile=" + filterEscape(regularFont)
                           + ":textfile=" + filterEscape(bodyFile)
                           + ":fontsize=34:fontcolor=white:x=(w-text_w)/2:y=(h/2)+16:line_spacing=10[v];"
                             "[1:a]aresample=48000[a]";
    return {"-y", "-f", "lavfi", "-i",
            "color=c=0x14171d:s=" + QString::number(w) + 'x' + QString::number(h) + ":r=30",
            "-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000",
            "-t", QString::number(duration), "-filter_complex", filter, "-map", "[v]", "-map", "[a]",
            "-c:v", "libx264", "-profile:v", "main", "-level", "4.1", "-preset", "veryfast", "-crf", "20",
            "-c:a", "aac", "-b:a", "128k", out};
}

QStringList Backend::rotationArgs(const QString &loopPath, const QString &outPath, double offsetSec) {
    // The rotated loop starts where the last session stopped: everything
    // from the offset to the end, then the head of the loop again. TVs that
    // refuse Seek still play it from the top, exactly where they should be.
    const QString offset = QString::number(offsetSec, 'f', 3);
    return {"-y", "-ss", offset, "-i", loopPath, "-ss", "0", "-t", offset, "-i", loopPath,
            "-filter_complex", "[0:v][0:a][1:v][1:a]concat=n=2:v=1:a=1[v][a]",
            "-map", "[v]", "-map", "[a]", "-c:v", "libx264", "-profile:v", "main",
            "-level", "4.1", "-preset", "veryfast", "-crf", "20",
            "-c:a", "aac", "-b:a", "128k", "-movflags", "+faststart", outPath};
}

QString Backend::concatListText(const QStringList &segments) {
    QString text;
    for (const QString &segment : segments)
        text += "file '" + QString(segment).replace('\'', "'\\''") + "'\n";
    return text;
}

// --- clock refresh ------------------------------------------------------------

bool Backend::isDynamicItem(const Item &item) const {
    return item.kind == "clock"
           || (item.kind == "text" && (containsClockPlaceholder(item.title) || containsClockPlaceholder(item.text)));
}

QString Backend::effectiveTimeFormat(const Item &item) const {
    if (item.kind != "clock")
        return QStringLiteral("HH:mm");
    return item.timeFormat.trimmed().isEmpty() && item.dateFormat.trimmed().isEmpty()
               ? QStringLiteral("HH:mm")
               : item.timeFormat;
}

QString Backend::effectiveDateFormat(const Item &item) const {
    return item.kind == "clock" ? item.dateFormat : QStringLiteral("dddd, d MMMM yyyy");
}

QStringList Backend::dynamicItemLines(const Item &item, const QDateTime &when, const QLocale &locale) const {
    if (item.kind == "clock")
        return clockSlideLines(effectiveTimeFormat(item), effectiveDateFormat(item), when, locale);
    if (item.kind != "text")
        return {};
    const QString expanded = expandClockPlaceholders(item.text, when, locale);
    if (!item.title.isEmpty())
        return {expandClockPlaceholders(item.title, when, locale), expanded};
    return {expanded.split('\n').value(0), expanded.split('\n').mid(1).join('\n')};
}

QStringList Backend::clockSnapshotLines(const QDateTime &when, const QLocale &locale) const {
    QStringList lines;
    for (const Item &item : m_items) {
        if (isDynamicItem(item))
            lines.append(dynamicItemLines(item, when, locale).join('\n'));
    }
    return lines;
}

bool Backend::clockDueNow(const QDateTime &now) const {
    QVector<Item> dynamic;
    for (const Item &item : m_items) {
        if (isDynamicItem(item))
            dynamic.append(item);
    }
    if (dynamic.isEmpty())
        return false;
    const QStringList current = clockSnapshotLines(now, QLocale());
    if (current == m_clockSnapshot)
        return false;
    if (current.size() != m_clockSnapshot.size())
        return true;
    for (int i = 0; i < dynamic.size(); ++i) {
        QStringList rendered{m_clockSnapshot.value(i)};
        QStringList nowLines{current.value(i)};
        if (clockRefreshDue(rendered, nowLines, m_clockRenderedAt, now, dynamic.at(i).refreshSec))
            return true;
    }
    return false;
}

void Backend::checkClockRefresh() {
    if (!m_signage || m_rendering || m_pendingClockRefresh || m_clockRefreshFailed)
        return;
    if (!clockDueNow(QDateTime::currentDateTime())) {
        scheduleClockTimer();
        return;
    }
    startClockRefresh();
}

void Backend::scheduleClockTimer() {
    m_clockTimer->stop();
    if (!m_signage || !m_monitoring || m_rendering || m_pendingClockRefresh || m_clockRefreshFailed)
        return;
    const QDateTime now = QDateTime::currentDateTime();
    qint64 delayMs = 0;
    bool hasCandidate = false;
    for (const Item &item : m_items) {
        if (!isDynamicItem(item))
            continue;
        // Due needs both: the text to have changed (at the next format
        // boundary) and the item's own spacing to have elapsed. Waiting
        // for just the spacing would re-ask forever when the text is
        // static for hours, as a weekday-only clock is.
        const int secs = secondsUntilClockChange(effectiveTimeFormat(item), effectiveDateFormat(item), now);
        if (secs < 0 && m_clockRenderedAt.isValid())
            continue;
        qint64 candidate = secs < 0 ? 0 : secs * 1000LL;
        if (item.refreshSec > 0 && m_clockRenderedAt.isValid())
            candidate = qMax(candidate, now.msecsTo(m_clockRenderedAt.addSecs(item.refreshSec)));
        if (!hasCandidate || candidate < delayMs) {
            delayMs = candidate;
            hasCandidate = true;
        }
    }
    if (!hasCandidate)
        return;
    if (delayMs <= 0) {
        checkClockRefresh();
        return;
    }
    // A timer that fires late is harmless here: checkClockRefresh compares
    // the formatted lines, and the 5 s poll asks again as a backstop.
    m_clockTimer->start(static_cast<int>(qMin<qint64>(delayMs, 3600000)));
}

void Backend::startClockRefresh() {
    // Background only: the state stays Signage and the playing loop keeps
    // serving while ffmpeg rebuilds the dynamic segments into a staged
    // file. A refresh that cannot even start must not retry every poll.
    if ((fontFile(true).isEmpty() || fontFile(false).isEmpty())
        || QStandardPaths::findExecutable("ffmpeg").isEmpty()) {
        m_clockRefreshFailed = true;
        m_clockTimer->stop();
        return;
    }
    QDir().mkpath(cacheDir());
    m_renderMode = RenderMode::ClockRefresh;
    m_signageAfterRender = false;
    m_jobs.clear();
    m_segmentsBuilt = false;
    m_plannedTotal = 0;
    m_plannedDone = 0;
    m_renderProgress = 0;
    emit renderProgressChanged();
    m_ffmpegLog.clear();
    m_rendering = true;
    emit renderingChanged();
    buildSegments();
    m_jobIndex = 0;
    runNextJob();
}

bool Backend::promotePendingLoop() {
    const QString staged = cacheDir() + "/loop-next.mp4";
    if (!m_pendingClockRefresh || !QFileInfo::exists(staged))
        return false;
    // Replacing the served file is only safe between loop turns, which is
    // the one moment the callers use: a replay after the TV stopped, or a
    // start before anything plays.
    QFile::remove(outputPath());
    if (!QFile::rename(staged, outputPath()))
        return false;
    m_pendingClockRefresh = false;
    m_dirty = false;
    m_signageOffset = 0;
    // The saved position pointed into the old file; the next polls save
    // against this one.
    m_hasSaved = false;
    m_savedSec = 0;
    savePositions();
    if (m_signage) {
        m_server->start(outputPath(), lanIpv4());
        ++m_loopRevision;
        m_serverUrl = m_server->url() + QStringLiteral("?v=") + QString::number(m_loopRevision);
        emit serverChanged();
        const QUrl url(m_serverUrl);
        m_signageInner = setUriInner(url, didlMetadata("Loop", url, m_signageMime, m_signageFeatures));
    }
    return true;
}

double Backend::itemEffectiveDuration(const Item &item) const {
    if (item.kind == "video") {
        const double cap = item.duration;
        return item.duration > 0 ? qMin(cap, item.probed > 0 ? item.probed : cap)
                                 : (item.probed > 0 ? item.probed : 10);
    }
    return item.duration;
}

double Backend::effectiveFadeSeconds(const QVector<double> &durations, double fadeSeconds) {
    if (durations.size() < 2 || fadeSeconds <= 0)
        return 0;
    // One fade length for every boundary keeps the xfade offsets honest: the
    // first item must contain its fade-out, the last its fade-in, and a
    // middle item both, so its half is the cap. A short item therefore
    // shortens every fade in the loop rather than breaking the chain.
    double fade = qBound(0.0, fadeSeconds, 5.0);
    fade = qMin(fade, qMax(0.0, durations.first()));
    fade = qMin(fade, qMax(0.0, durations.last()));
    for (int i = 1; i + 1 < durations.size(); ++i)
        fade = qMin(fade, qMax(0.0, durations.at(i)) / 2);
    return fade;
}

double Backend::plannedLoopDuration(const QVector<double> &durations, double fadeSeconds) {
    double total = 0;
    for (const double duration : durations)
        total += qMax(0.0, duration);
    // Each boundary overlaps once, so the loop is the sum less one fade per
    // boundary — the duration the rendered file actually has.
    const int boundaries = qMax(0, durations.size() - 1);
    return total - boundaries * effectiveFadeSeconds(durations, fadeSeconds);
}

QStringList Backend::xfadeJoinArgs(const QStringList &segments, const QVector<double> &durations,
                                   double fadeSeconds, const QString &out, int w, int h) {
    if (segments.size() != durations.size() || segments.size() < 2)
        return {};
    const double fade = effectiveFadeSeconds(durations, fadeSeconds);
    if (fade <= 0)
        return {};
    QStringList args = {"-y"};
    for (const QString &segment : segments)
        args += {"-i", segment};
    QStringList filter;
    for (int i = 0; i < segments.size(); ++i) {
        // Every input is brought to the same size, frame rate, timebase, and
        // pixel format first, which is what xfade needs to blend them.
        filter << '[' + QString::number(i)
                      + ":v]scale=" + QString::number(w) + ':' + QString::number(h)
                      + ":flags=bicubic,fps=30,settb=AVTB,format=yuv420p[v" + QString::number(i) + ']';
        filter << '[' + QString::number(i)
                      + ":a]aresample=48000,aformat=sample_fmts=fltp:channel_layouts=stereo[a" + QString::number(i)
                      + ']';
    }
    QString video = QStringLiteral("v0");
    QString audio = QStringLiteral("a0");
    double elapsed = qMax(0.0, durations.first());
    for (int i = 1; i < segments.size(); ++i) {
        const QString videoNext = QStringLiteral("xv") + QString::number(i);
        const QString audioNext = QStringLiteral("xa") + QString::number(i);
        filter << '[' + video + "][v" + QString::number(i) + "]xfade=transition=fade:duration="
                      + secondsText(fade) + ":offset=" + secondsText(elapsed - fade) + '[' + videoNext + ']';
        // Audio crosses at the same boundaries and lands on the same
        // normalised 48 kHz stereo the segments were rendered with, so a
        // boundary never clicks, drifts, or changes loudness format.
        filter << '[' + audio + "][a" + QString::number(i) + "]acrossfade=d=" + secondsText(fade) + '['
                      + audioNext + ']';
        video = videoNext;
        audio = audioNext;
        elapsed += qMax(0.0, durations.at(i)) - fade;
    }
    // xfade's own format negotiation hands the encoder a 4:4:4 frame, which
    // H.264 Main refuses, so the pixel format is forced again after the chain.
    filter << '[' + video + "]format=yuv420p[v]";
    args += {"-filter_complex", filter.join(';'), "-map", "[v]", "-map", '[' + audio + ']', "-c:v", "libx264",
             "-profile:v", "main", "-level", "4.1", "-preset", "veryfast", "-crf", "20", "-c:a", "aac", "-b:a",
             "128k", "-ar", "48000", "-ac", "2", "-movflags", "+faststart", out};
    return args;
}

// --- network primitives ---------------------------------------------------------

void Backend::httpGet(const QUrl &url, ReplyCallback callback) {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, "Loop/0.1.0");
    request.setTransferTimeout(5000);
    QNetworkReply *reply = m_net->get(request);
    connect(reply, &QNetworkReply::finished, this, [reply, callback] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        const bool ok = reply->error() == QNetworkReply::NoError && status == 200;
        reply->deleteLater();
        callback(ok, body, status);
    });
}

void Backend::soapCall(const QString &controlUrl, const QString &action, const QString &inner,
                       ReplyCallback callback) {
    if (controlUrl.isEmpty()) {
        callback(false, {}, 0);
        return;
    }
    QNetworkRequest request{QUrl(controlUrl)};
    request.setHeader(QNetworkRequest::ContentTypeHeader, "text/xml; charset=\"utf-8\"");
    request.setRawHeader("SOAPACTION", ("\"urn:schemas-upnp-org:service:AVTransport:1#" + action + "\"").toUtf8());
    request.setTransferTimeout(30000);
    QNetworkReply *reply = m_net->post(request, soapEnvelope(action, inner));
    connect(reply, &QNetworkReply::finished, this, [reply, callback] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        const bool ok = reply->error() == QNetworkReply::NoError && status == 200;
        reply->deleteLater();
        callback(ok, body, status);
    });
}

void Backend::fetchDescription(const QUrl &url,
                               const std::function<void(bool, const QString &, const QString &, const QString &)> &done) {
    httpGet(url, [url, done](bool ok, const QByteArray &body, int) {
        QString name, model, control;
        if (!ok || !parseDescription(body, &name, &model, &control)) {
            done(false, {}, {}, {});
            return;
        }
        done(true, name, model, url.resolved(QUrl(control)).toString());
    });
}

void Backend::rendererState(const QUrl &descriptionUrl, const std::function<void(const QString &)> &done) {
    fetchDescription(descriptionUrl, [this, done](bool ok, const QString &, const QString &, const QString &control) {
        if (!ok) {
            done({});
            return;
        }
        soapCall(control, "GetTransportInfo", "<InstanceID>0</InstanceID>",
                 [done](bool played, const QByteArray &body, int) {
                     done(played ? transportStateFromXml(body) : QString());
                 });
    });
}

void Backend::stopRenderer(const QUrl &descriptionUrl, const std::function<void(bool)> &done) {
    fetchDescription(descriptionUrl, [this, done](bool ok, const QString &, const QString &, const QString &control) {
        if (!ok) {
            done(false);
            return;
        }
        soapCall(control, "Stop", "<InstanceID>0</InstanceID>", [this, control, done](bool, const QByteArray &, int) {
            // As in stopSignage: a playing Samsung answers the first Stop
            // with a pause, so confirm and ask once more when paused.
            soapCall(control, "GetTransportInfo", "<InstanceID>0</InstanceID>",
                     [this, control, done](bool okAgain, const QByteArray &body, int) {
                         if (okAgain && transportStateFromXml(body).startsWith("PAUSED")) {
                             soapCall(control, "Stop", "<InstanceID>0</InstanceID>",
                                      [done](bool, const QByteArray &, int) { done(true); });
                             return;
                         }
                         done(true);
                     });
        });
    });
}

void Backend::probeMime(const QUrl &url, const std::function<void(const QString &, const QString &)> &done) {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, "Loop/0.1.0");
    request.setRawHeader("GetContentFeatures.dlna.org", "1");
    request.setTransferTimeout(5000);
    QNetworkReply *reply = m_net->head(request);
    connect(reply, &QNetworkReply::finished, this, [reply, done] {
        QString mime = reply->header(QNetworkRequest::ContentTypeHeader).toString()
                           .split(';').value(0).trimmed().toLower();
        QString features = QString::fromUtf8(reply->rawHeader("contentFeatures.dlna.org")).trimmed();
        if (features.isEmpty())
            features = "*";
        reply->deleteLater();
        done(mime, features);
    });
}

// --- scanning ---------------------------------------------------------------------

void Backend::scan() {
    if (m_scanning)
        return;
    m_scanning = true;
    emit scanningChanged();
    m_scanResults.clear();
    m_foundDescriptions.clear();
    setState(State::Scanning);
    m_scanIsSsdpPhase = true;
    m_scanQueue.clear();
    const QString message = "M-SEARCH * HTTP/1.1\r\n"
                            "HOST: 239.255.255.250:1900\r\n"
                            "MAN: \"ssdp:discover\"\r\n"
                            "MX: 3\r\n"
                            "ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n";
    m_ssdp->writeDatagram(message.toUtf8(), QHostAddress("239.255.255.250"), 1900);
    m_ssdpTimer->start(2500);
}

void Backend::finishScan() {
    if (!m_scanning)
        return;
    m_scanning = false;
    m_scanIsSsdpPhase = false;
    for (QNetworkReply *reply : m_scanReplies)
        reply->abort();
    m_scanReplies.clear();
    m_scanInFlight = 0;
    m_scanQueue.clear();
    m_tvs = m_scanResults;
    rebuildTvsCache();
    emit scanningChanged();
    if (!m_signage && !m_rendering)
        setState(State::Ready);
    emit scanFinished();
    // A scan that ends inside the window with signage wanted is the moment
    // the showing starts: the evaluator's next tick would also get there,
    // but the TV has just answered, so there is no reason to wait for it.
    if (m_wantSignage && !m_signage && !m_rendering && !m_items.isEmpty() && chosenCount() > 0
        && isWithinSchedule(m_schedule, QDateTime::currentDateTime()))
        startSignage();
    else if (m_wantSignage && !m_signage && !m_rendering
             && !isWithinSchedule(m_schedule, QDateTime::currentDateTime()))
        setState(State::Waiting);
}

void Backend::probeHosts() {
    if (!m_scanning)
        return;
    while (m_scanInFlight < 40 && !m_scanQueue.isEmpty()) {
        const QString host = m_scanQueue.takeFirst();
        ++m_scanInFlight;
        QNetworkRequest request(QUrl("http://" + host + ":9197/dmr"));
        request.setHeader(QNetworkRequest::UserAgentHeader, "Loop/0.1.0");
        request.setTransferTimeout(700);
        QNetworkReply *reply = m_net->get(request);
        m_scanReplies.append(reply);
        connect(reply, &QNetworkReply::finished, this, [this, reply, host] {
            m_scanReplies.removeAll(reply);
            --m_scanInFlight;
            const QByteArray body = reply->readAll();
            const bool ok = reply->error() == QNetworkReply::NoError
                            && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
            reply->deleteLater();
            if (m_scanning && ok) {
                QString name, model, control;
                if (parseDescription(body, &name, &model, &control)) {
                    const QString descUrl = "http://" + host + ":9197/dmr";
                    bool known = false;
                    for (const Tv &tv : m_scanResults)
                        known = known || tv.descriptionUrl == descUrl;
                    if (!known)
                        m_scanResults.append(Tv{name, model, descUrl,
                                                QUrl(descUrl).resolved(QUrl(control)).toString(), true});
                }
            }
            if (m_scanning) {
                if (m_scanQueue.isEmpty() && m_scanInFlight == 0)
                    finishScan();
                else
                    probeHosts();
            }
        });
    }
    if (m_scanning && m_scanQueue.isEmpty() && m_scanInFlight == 0)
        finishScan();
}

// --- rendering ----------------------------------------------------------------------

void Backend::render() {
    // Deliberately no m_signage guard: the watch folder's autonomous refresh
    // re-renders while signage is playing and replays the new loop. The
    // clock refresh has its own entry point (startClockRefresh) and never
    // comes through here.
    if (m_rendering)
        return;
    if (m_items.isEmpty()) {
        setState(State::Error, -5);
        emit renderFinished(false);
        return;
    }
    for (const Item &item : m_items) {
        if (item.kind != "text" && item.kind != "clock" && !QFileInfo::exists(item.path)) {
            setState(State::Error, -8, QFileInfo(item.path).fileName());
            emit renderFinished(false);
            return;
        }
    }
    const bool hasText = std::any_of(m_items.begin(), m_items.end(),
                                     [](const Item &item) { return item.kind == "text" || item.kind == "clock"; });
    if (hasText && (fontFile(true).isEmpty() || fontFile(false).isEmpty())) {
        setState(State::Error, -6);
        emit renderFinished(false);
        return;
    }
    if (QStandardPaths::findExecutable("ffmpeg").isEmpty()
        || QStandardPaths::findExecutable("ffprobe").isEmpty()) {
        setState(State::Error, -4);
        emit renderFinished(false);
        return;
    }
    QDir().mkpath(cacheDir());
    for (const QFileInfo &old : QDir(cacheDir()).entryInfoList({"seg-*.mp4"}))
        QFile::remove(old.absoluteFilePath());
    m_renderMode = RenderMode::Normal;
    m_jobs.clear();
    m_segmentsBuilt = false;
    m_plannedTotal = 0;
    m_plannedDone = 0;
    m_renderProgress = 0;
    emit renderProgressChanged();
    m_ffmpegLog.clear();
    for (int i = 0; i < m_items.size(); ++i) {
        if (m_items.at(i).kind == "video")
            m_jobs.append(Job{probeArgs(m_items.at(i).path), i, 0});
    }
    m_rendering = true;
    emit renderingChanged();
    refreshPreview();
    setState(State::Rendering);
    m_jobIndex = 0;
    if (m_jobs.isEmpty())
        buildSegments();
    runNextJob();
}

void Backend::buildSegments() {
    m_segmentsBuilt = true;
    m_jobs.clear();
    m_jobIndex = 0;
    const int w = m_resolutionHeight >= 1080 ? 1920 : 1280;
    const int h = m_resolutionHeight >= 1080 ? 1080 : 720;
    // Every dynamic line in this build is formatted from this one moment,
    // and the snapshot taken from it is what later comparisons measure
    // against — a render that straddles a minute boundary still shows one
    // coherent time.
    const QDateTime buildNow = QDateTime::currentDateTime();
    const QLocale locale;
    m_pendingClockSnapshot.clear();
    m_pendingClockRenderedAt = buildNow;
    bool reusedSegment = false;
    QStringList segments;
    QVector<double> durations;
    for (int i = 0; i < m_items.size(); ++i) {
        const Item &item = m_items.at(i);
        const QString segment = cacheDir() + QStringLiteral("/seg-%1.mp4").arg(i);
        segments.append(segment);
        const double effective = itemEffectiveDuration(item);
        m_plannedTotal += effective;
        const bool dynamic = isDynamicItem(item);
        if (dynamic)
            m_pendingClockSnapshot.append(dynamicItemLines(item, buildNow, locale).join('\n'));
        // A clock refresh re-encodes only what time changed; the other
        // segments from the last full render still match this playlist
        // (a manual render is what rebuilds them after an edit). The
        // resolution must still be theirs: the concat copy cannot mix
        // sizes.
        if (m_renderMode == RenderMode::ClockRefresh && !dynamic && m_segmentsHeight == h
            && QFileInfo::exists(segment)) {
            m_plannedDone += effective;
            durations.append(effective);
            reusedSegment = true;
            continue;
        }
        QStringList args;
        if (item.kind == "image") {
            args = imageSegmentArgs(item.path, segment, item.duration, w, h,
                                    m_kenBurns && item.kenBurns, item.kenBurnsDirection);
        } else if (item.kind == "video") {
            args = videoSegmentArgs(item.path, segment, item.duration, w, h, item.hasAudio);
        } else {
            const QString titleFile = cacheDir() + QStringLiteral("/slide-%1-title.txt").arg(i);
            const QString bodyFile = cacheDir() + QStringLiteral("/slide-%1-body.txt").arg(i);
            const QStringList lines = dynamicItemLines(item, buildNow, locale);
            auto writeTextFile = [](const QString &path, const QString &content) {
                QFile handle(path);
                if (handle.open(QIODevice::WriteOnly))
                    handle.write(content.toUtf8());
            };
            writeTextFile(titleFile, lines.value(0));
            writeTextFile(bodyFile, lines.value(1));
            args = textSegmentArgs(segment, titleFile, bodyFile, fontFile(true), fontFile(false),
                                   item.duration, w, h);
        }
        durations.append(effective);
        m_jobs.append(Job{args, i, effective});
    }
    if (!reusedSegment)
        m_segmentsHeight = h;
    // A refresh joins straight into the staged file; a normal render
    // goes to the tmp file finishRender renames over the served loop.
    const QString out = m_renderMode == RenderMode::ClockRefresh ? cacheDir() + "/loop-next.mp4"
                                                                 : outputPath() + ".tmp.mp4";
    if (effectiveFadeSeconds(durations, m_fadeSeconds) > 0) {
        // Fading re-encodes the joined loop instead of copying it, which is
        // the slow step; giving it the loop's own duration as its span keeps
        // the progress bar moving through it rather than sitting at 100%.
        const double loopDuration = plannedLoopDuration(durations, m_fadeSeconds);
        m_plannedTotal += loopDuration;
        m_jobs.append(Job{xfadeJoinArgs(segments, durations, m_fadeSeconds, out, w, h), -1, loopDuration});
        return;
    }
    const QString listFile = cacheDir() + "/concat.txt";
    QFile listHandle(listFile);
    if (listHandle.open(QIODevice::WriteOnly))
        listHandle.write(concatListText(segments).toUtf8());
    m_jobs.append(Job{{"-y", "-f", "concat", "-safe", "0", "-i", listFile, "-c", "copy",
                       "-movflags", "+faststart", out},
                      -1, 0});
}

void Backend::runNextJob() {
    if (!m_rendering)
        return;
    if (m_jobIndex >= m_jobs.size()) {
        finishRender(true);
        return;
    }
    const Job &job = m_jobs.at(m_jobIndex);
    // probeArgs and the segment builders return flags only, no program name;
    // the program itself is chosen here (ffprobe while probing, ffmpeg after).
    const QString program = job.itemIndex >= 0 && !m_segmentsBuilt ? "ffprobe" : "ffmpeg";
    m_process->setProgram(QStandardPaths::findExecutable(program));
    m_process->setArguments(job.args);
    m_process->start();
    if (!m_process->waitForStarted(5000))
        finishRender(false);
}

void Backend::handleJobFinished(int exitCode, QProcess::ExitStatus exitStatus) {
    if (!m_rendering)
        return;
    const Job job = m_jobs.value(m_jobIndex);
    if (!m_segmentsBuilt && job.itemIndex >= 0) {
        const QString output = QString::fromUtf8(m_process->readAllStandardOutput());
        Item &item = m_items[job.itemIndex];
        item.hasAudio = output.contains("codec_type=audio");
        static const QRegularExpression durationPattern(R"(duration=([\d.]+))");
        const auto match = durationPattern.match(output);
        if (match.hasMatch())
            item.probed = match.captured(1).toDouble();
    }
    if (exitCode != 0 || exitStatus != QProcess::NormalExit) {
        finishRender(false);
        return;
    }
    m_plannedDone += job.span;
    if (m_plannedTotal > 0) {
        m_renderProgress = m_plannedDone / m_plannedTotal;
        emit renderProgressChanged();
    }
    ++m_jobIndex;
    if (m_jobIndex >= m_jobs.size() && !m_segmentsBuilt) {
        buildSegments();
        m_jobIndex = 0;
    }
    runNextJob();
}

void Backend::finishRender(bool ok) {
    if (m_process->state() != QProcess::NotRunning)
        m_process->kill();
    m_rendering = false;
    emit renderingChanged();
    if (m_renderMode == RenderMode::ClockRefresh) {
        // The staged loop waits beside the playing one; signage state and
        // status stay untouched, and a failed refresh never disturbs what
        // is on the TVs (and is not retried this session).
        if (ok && QFileInfo::exists(cacheDir() + "/loop-next.mp4")) {
            m_pendingClockRefresh = true;
            m_clockSnapshot = m_pendingClockSnapshot;
            m_clockRenderedAt = m_pendingClockRenderedAt;
        } else {
            m_clockRefreshFailed = true;
        }
        emit renderFinished(ok);
        scheduleClockTimer();
        return;
    }
    if (ok) {
        m_clockSnapshot = m_pendingClockSnapshot;
        m_clockRenderedAt = m_pendingClockRenderedAt;
        m_clockRefreshFailed = false;
        const QString tmpOut = outputPath() + ".tmp.mp4";
        QFile::remove(outputPath());
        QFile::rename(tmpOut, outputPath());
        m_dirty = false;
        m_renderProgress = 1;
        emit renderProgressChanged();
        setState(State::Rendered);
    } else {
        m_signageAfterRender = false;
        m_watchRefreshAfterRender = false;
        setState(State::Error, -11);
    }
    refreshPreview();
    emit renderFinished(ok);
    if (ok && m_signageAfterRender) {
        m_signageAfterRender = false;
        beginSignage();
    } else if (ok && m_watchRefreshAfterRender) {
        // The autonomous refresh: the new loop goes to the TVs that are
        // already showing the old one, with no Stop in between to stare at.
        m_watchRefreshAfterRender = false;
        m_active.clear();
        beginSignage();
    }
    schedulePendingWatchSync();
}

// --- signage playback -------------------------------------------------------------------

void Backend::startSignage() {
    if (m_signage || m_startingSignage || m_rendering)
        return;
    // Starting is the intent, and it is persisted: a service that restarts
    // this process, or a window opened later, resumes the same showing.
    // Only a deliberate stop withdraws it (stopSignage).
    setSignageWanted(true);
    m_scheduleActiveNow = isWithinSchedule(m_schedule, QDateTime::currentDateTime());
    if (m_schedule.enabled && !m_scheduleActiveNow) {
        emit scheduleChanged();
        setState(State::Waiting);
        emit signageFinished(false);
        return;
    }
    if (m_items.isEmpty()) {
        setState(State::Error, -5);
        emit signageFinished(false);
        return;
    }
    if (chosenCount() == 0) {
        setState(State::Error, -7);
        emit signageFinished(false);
        return;
    }
    m_clockRefreshFailed = false;
    if (m_pendingClockRefresh)
        promotePendingLoop();
    // A loop rendered earlier shows an earlier time: when the clock lines
    // are due a refresh, render fresh rather than serve the stale file.
    if (m_dirty || !QFileInfo::exists(outputPath())
        || clockDueNow(QDateTime::currentDateTime())) {
        m_signageAfterRender = true;
        render();
        return;
    }
    beginSignage();
}

void Backend::beginSignage() {
    // A render that finishes after the window closed must not put the
    // loop back on the TVs: the evaluator starts it again at the next
    // window, from the file this render just produced.
    if (m_schedule.enabled && !isWithinSchedule(m_schedule, QDateTime::currentDateTime())) {
        m_startingSignage = false;
        m_scheduleActiveNow = false;
        emit scheduleChanged();
        if (m_wantSignage) {
            setState(State::Waiting);
            emit signageFinished(false);
        }
        return;
    }
    m_startingSignage = true;
    // Samsung's player refuses Seek (error 701 in every state), so a resume
    // is served, not sought: the loop file is rotated to start at the saved
    // position and played from its top, which is that position.
    const double resume = savedResumeSec();
    if (resume <= 3) {
        startServing(outputPath(), 0);
        return;
    }
    QDir().mkpath(cacheDir());
    const QString rotated = cacheDir() + "/rotated.mp4";
    auto *process = new QProcess(this);
    connect(process, &QProcess::finished, this, [this, process, rotated, resume](int code, QProcess::ExitStatus status) {
        process->deleteLater();
        if (code == 0 && status == QProcess::NormalExit && QFileInfo::exists(rotated))
            startServing(rotated, resume);
        else
            startServing(outputPath(), 0);
    });
    process->setProgram(QStandardPaths::findExecutable("ffmpeg"));
    process->setArguments(rotationArgs(outputPath(), rotated, resume));
    process->start();
    if (!process->waitForStarted(5000)) {
        process->disconnect();
        delete process;
        startServing(outputPath(), 0);
    }
}

void Backend::startServing(const QString &filePath, double offsetSec) {
    if (!m_server->start(filePath, lanIpv4())) {
        m_startingSignage = false;
        m_signage = false;
        emit signageChanged();
        setState(State::Error, 0);
        emit signageFinished(false);
        schedulePendingWatchSync();
        return;
    }
    m_signageOffset = offsetSec;
    m_serverUrl = m_server->url();
    emit serverChanged();
    setState(State::Working);
    probeMime(QUrl(m_serverUrl), [this](const QString &mime, const QString &features) {
        m_signageMime = mime;
        m_signageFeatures = features;
        const QUrl url(m_serverUrl);
        m_signageInner = setUriInner(url, didlMetadata("Loop", url, mime, features));
        m_startQueue.clear();
        for (int i = 0; i < m_tvs.size(); ++i) {
            if (m_tvs.at(i).chosen)
                m_startQueue.append(i);
        }
        m_startedCount = 0;
        startNextTv();
    });
}

void Backend::startNextTv() {
    if (m_startQueue.isEmpty()) {
        m_startingSignage = false;
        if (m_startedCount > 0) {
            m_signage = true;
            emit signageChanged();
            setState(State::Signage);
            updatePollTimer();
            emit signageFinished(true);
        } else {
            m_signage = false;
            emit signageChanged();
            m_server->stop();
            m_serverUrl.clear();
            emit serverChanged();
            setState(State::Error, m_lastCastError);
            emit signageFinished(false);
        }
        schedulePendingWatchSync();
        return;
    }
    const int index = m_startQueue.takeFirst();
    const Tv tv = m_tvs.value(index);
    if (!tv.controlUrl.isEmpty()) {
        castToTv(index);
        return;
    }
    fetchDescription(QUrl(tv.descriptionUrl),
                     [this, index](bool ok, const QString &name, const QString &model, const QString &control) {
                         if (ok && index < m_tvs.size()) {
                             m_tvs[index].name = name;
                             m_tvs[index].model = model;
                             m_tvs[index].controlUrl = control;
                             rebuildTvsCache();
                             castToTv(index);
                             return;
                         }
                         startNextTv();
                     });
}

void Backend::castToTv(int tvIndex) {
    const QString controlUrl = m_tvs.value(tvIndex).controlUrl;
    setAndPlay(controlUrl, [this, tvIndex, controlUrl](bool ok, int errorCode) {
        if (ok) {
            m_active.append(ActiveTv{tvIndex, controlUrl, 0});
            ++m_startedCount;
        } else if (errorCode != 0) {
            m_lastCastError = errorCode;
        }
        startNextTv();
    });
}

void Backend::setAndPlay(const QString &controlUrl, const std::function<void(bool, int)> &done) {
    soapCall(controlUrl, "SetAVTransportURI", m_signageInner,
             [this, controlUrl, done](bool ok, const QByteArray &body, int) {
                 if (!ok) {
                     done(false, upnpErrorCode(body));
                     return;
                 }
                 soapCall(controlUrl, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>",
                          [done](bool played, const QByteArray &body, int) {
                              // 701 is how Samsung answers Play while it transitions.
                              const int code = upnpErrorCode(body);
                              done(played || code == 701, played ? 0 : code);
                          });
             });
}

void Backend::pollSignage() {
    checkClockRefresh();
    if (!m_signage || m_startingSignage || m_polling)
        return;
    // A deliberate stop in another process (`loop stop`, the window while
    // the service hosts) withdraws the intent on disk. Hearing it here,
    // before the watchdog can replay a TV the stop just silenced, is what
    // makes that stop stick.
    if (reloadSettingsIfChanged() && !m_wantSignage) {
        stopPlayback(true);
        setState(State::Stopped);
        return;
    }
    m_polling = true;
    auto pending = std::make_shared<int>(0);
    const QVector<ActiveTv> snapshot = m_active;
    for (const ActiveTv &tv : snapshot) {
        ++*pending;
        soapCall(tv.controlUrl, "GetTransportInfo", "<InstanceID>0</InstanceID>",
                 [this, tv, pending](bool ok, const QByteArray &body, int) {
                     auto finishOne = [this, pending] {
                         if (--*pending == 0)
                             m_polling = false;
                     };
                     if (!ok) {
                         finishOne();
                         return;
                     }
                     const QString state = transportStateFromXml(body);
                     if (state == "PLAYING" || state.startsWith("PAUSED")) {
                         // Remember where this TV got to, so a failure, a
                         // reboot, or a restart resumes here instead of at
                         // the top of the loop.
                         soapCall(tv.controlUrl, "GetPositionInfo", "<InstanceID>0</InstanceID>",
                                  [this, finishOne](bool posOk, const QByteArray &posBody, int) {
                                      if (posOk) {
                                          // Positions are saved against the rendered loop's
                                          // timeline, whatever file is being served this
                                          // session (a rotated resume starts at the offset).
                                          const double rotatedSec = relTimeToSeconds(tagText(posBody, "RelTime"));
                                          const double duration = relTimeToSeconds(tagText(posBody, "TrackDuration"));
                                          if (rotatedSec > 0 && duration > 0) {
                                              const double original = std::fmod(m_signageOffset + rotatedSec, duration);
                                              if (!m_hasSaved || qAbs(m_savedSec - original) >= 4) {
                                                  const QFileInfo output(outputPath());
                                                  m_savedSec = original;
                                                  m_savedDuration = duration;
                                                  m_savedSize = output.size();
                                                  m_savedMtime = output.lastModified().toSecsSinceEpoch();
                                                  m_hasSaved = true;
                                                  savePositions();
                                              }
                                          }
                                      }
                                      finishOne();
                                  });
                         return;
                     }
                     if (state == "STOPPED" || state == "NO_MEDIA_PRESENT" || state == "ERROR_OCCURRED") {
                         // Within this session the served file already starts at
                         // the resume offset, so a plain replay continues the loop.
                         // This replay is also where a staged clock refresh
                         // takes over: the TV has stopped asking for the old
                         // file, so swapping it now costs no extra flicker.
                         promotePendingLoop();
                         setAndPlay(tv.controlUrl, [this, tv, finishOne](bool played, int) {
                             if (!played) {
                                 for (int i = 0; i < m_active.size(); ++i) {
                                     if (m_active.at(i).controlUrl == tv.controlUrl
                                         && ++m_active[i].failures >= 3)
                                         m_active.remove(i);
                                 }
                                 if (m_active.isEmpty()) {
                                     m_signage = false;
                                     emit signageChanged();
                                     setState(State::Error, 0);
                                 }
                             }
                             finishOne();
                         });
                         return;
                     }
                     finishOne();
                 });
    }
    if (*pending == 0)
        m_polling = false;
}

void Backend::sendStopToActive(const QVector<ActiveTv> &active) {
    for (const ActiveTv &tv : active) {
        soapCall(tv.controlUrl, "Stop", "<InstanceID>0</InstanceID>",
                 [this, tv](bool, const QByteArray &, int) {
                     // A Samsung that was playing answers the first Stop with
                     // a pause; a second one lands on STOPPED.
                     soapCall(tv.controlUrl, "GetTransportInfo", "<InstanceID>0</InstanceID>",
                              [this, tv](bool ok, const QByteArray &body, int) {
                                  if (ok && transportStateFromXml(body).startsWith("PAUSED"))
                                      soapCall(tv.controlUrl, "Stop", "<InstanceID>0</InstanceID>",
                                               [](bool, const QByteArray &, int) {});
                              });
                 });
    }
}

void Backend::stopPlayback(bool forgetPosition) {
    m_startingSignage = false;
    const QVector<ActiveTv> active = m_active;
    if (forgetPosition && m_hasSaved) {
        m_hasSaved = false;
        m_savedSec = 0;
        savePositions();
    }
    m_active.clear();
    m_signage = false;
    emit signageChanged();
    m_poll->stop();
    // Master's stopSignage stopped the clock timer here too; stopPlayback
    // is that stop's shared preamble now (schedule end and deliberate stop
    // both land here), so the clock check must not outlive either.
    m_clockTimer->stop();
    sendStopToActive(active);
    m_server->stop();
    m_serverUrl.clear();
    emit serverChanged();
}

void Backend::stopSignage() {
    // A deliberate stop withdraws the intent until the next Start, in this
    // process and on disk for any other Loop process hosting the showing.
    setSignageWanted(false);
    m_signageAfterRender = false;
    m_watchRefreshAfterRender = false;
    // A deliberate stop restarts from the top next time; only a failure
    // (this process dying, the TV dropping) keeps the saved position.
    const bool wasSignage = m_signage;
    const bool wasWaiting = m_state == State::Waiting;
    stopPlayback(true);
    if (wasSignage || wasWaiting)
        setState(State::Stopped);
    emit signageFinished(true);
}
