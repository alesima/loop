#include "backend.h"

#include <QColor>
#include <QDateTime>
#include <QCryptographicHash>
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
#include "package.h"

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

// Only a text or clock slide can leave the main sequence for the split
// layout's side strip; anything else named there stays main, so a playlist
// hand-edited into nonsense still renders its media full frame.
QString normalizedItemZone(const QString &kind, const QString &zone) {
    if (zone != "side")
        return QStringLiteral("main");
    return kind == "text" || kind == "clock" ? QStringLiteral("side") : QStringLiteral("main");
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
        if (watchFolderEnabled() && !watchFolder().isEmpty())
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
        connect(m_picker, &FilePicker::audioSelected, this, [this](const QString &path) {
            setBackgroundTrack(path);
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
                                              const QString &control, const QString &renderingControl) {
                if (ok && m_scanning) {
                    Tv tv;
                    tv.name = name;
                    tv.model = model;
                    tv.descriptionUrl = url.toString();
                    tv.controlUrl = control;
                    tv.renderingControlUrl = renderingControl;
                    tv.chosen = true;
                    applySavedVolume(tv);
                    m_scanResults.append(tv);
                    rebuildTvsCache();
                }
            });
        }
    });
    // Before any playlist is loaded the getters already read one Default
    // profile, so they never dereference a profile that is not there.
    Profile fallback;
    fallback.id = QStringLiteral("default");
    fallback.name = QStringLiteral("Default");
    m_profiles.append(fallback);
    rebuildProfilesCache();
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
        text = currentItems().isEmpty() ? tr("Add media, then render the loop.")
                                        : tr("Playlist ready. Render the loop.");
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
        else if (m_errorCode == -12)
            text = tr("Could not download a playlist item: %1").arg(m_errorArg);
        else if (m_errorCode == -13)
            text = tr("That URL is not a supported image or video.");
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
    // The preview shows the current profile's rendered loop itself, so it
    // only exists while that file is current: an edit to this profile (or
    // a render in flight) makes the file stale, and playing it back would
    // hide exactly the mistakes the preview is there to catch.
    const Profile *current = currentProfile();
    const bool now = !m_rendering && current && !current->dirty
                     && QFileInfo::exists(outputPath(current->id));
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
    // Resolution is a render-time choice for every profile, so every
    // rendered loop is stale at the old size until it is rendered again.
    for (Profile &profile : m_profiles)
        profile.dirty = true;
    emit resolutionChanged();
    refreshPreview();
}

double Backend::fadeSeconds() const {
    const Profile *current = currentProfile();
    return current ? current->fadeSeconds : 1.0;
}

void Backend::setFadeSeconds(double seconds) {
    Profile *current = currentProfile();
    if (!current)
        return;
    const double clamped = qBound(0.0, seconds, 5.0);
    if (qAbs(clamped - current->fadeSeconds) < 0.001)
        return;
    current->fadeSeconds = clamped;
    current->dirty = true;
    emit settingsChanged();
    savePlaylist();
    refreshPreview();
}

bool Backend::kenBurns() const {
    const Profile *current = currentProfile();
    return current ? current->kenBurns : true;
}

void Backend::setKenBurns(bool enabled) {
    Profile *current = currentProfile();
    if (!current || enabled == current->kenBurns)
        return;
    current->kenBurns = enabled;
    current->dirty = true;
    emit settingsChanged();
    savePlaylist();
    refreshPreview();
}

bool Backend::splitLayout() const {
    const Profile *current = currentProfile();
    return current ? current->splitLayout : false;
}

void Backend::setSplitLayout(bool enabled) {
    Profile *current = currentProfile();
    if (!current || enabled == current->splitLayout)
        return;
    current->splitLayout = enabled;
    current->dirty = true;
    emit settingsChanged();
    savePlaylist();
    refreshPreview();
}

QString Backend::watchFolder() const {
    const Profile *current = currentProfile();
    return current ? current->watchFolder : QString();
}

bool Backend::watchFolderEnabled() const {
    const Profile *current = currentProfile();
    return current ? current->watchFolderEnabled : false;
}

QString Backend::backgroundTrack() const {
    const Profile *current = currentProfile();
    return current ? current->backgroundTrack : QString();
}

void Backend::chooseBackgroundTrack() {
    if (!m_picker) {
        setState(State::Error, -9);
        return;
    }
    m_picker->openAudio();
}

void Backend::setBackgroundTrack(const QString &path) {
    Profile *current = currentProfile();
    if (!current)
        return;
    const QString cleaned = cleanWatchPath(path);
    // A non-audio path is never a track: the chooser only offers audio,
    // and a playlist hand-edited to name a photo keeps its silence.
    if (!cleaned.isEmpty() && !isAudioPath(cleaned))
        return;
    if (cleaned == current->backgroundTrack)
        return;
    current->backgroundTrack = cleaned;
    current->dirty = true;
    emit settingsChanged();
    savePlaylist();
    refreshPreview();
}

// --- playlist -----------------------------------------------------------------

QString Backend::appDir() const {
    if (!m_appDataDir.isEmpty())
        return m_appDataDir;
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
}

QString Backend::loopFileNameForProfile(const QString &profileId) {
    return profileId == QStringLiteral("default") || profileId.isEmpty()
               ? QStringLiteral("loop.mp4")
               : QStringLiteral("loop-%1.mp4").arg(profileId);
}

QString Backend::routeForProfile(const QString &profileId) {
    return '/' + loopFileNameForProfile(profileId);
}

QString Backend::nextProfileId(const QStringList &existingIds) {
    int highest = 1;
    for (const QString &id : existingIds) {
        const QString suffix = id.startsWith(QStringLiteral("profile-")) ? id.mid(8) : QString();
        bool numeric = false;
        const int number = suffix.toInt(&numeric);
        if (numeric)
            highest = qMax(highest, number);
    }
    QString candidate;
    do {
        candidate = QStringLiteral("profile-%1").arg(++highest);
    } while (existingIds.contains(candidate));
    return candidate;
}

QString Backend::outputPath() const {
    return outputPath(currentProfileId());
}

QString Backend::outputPath(const QString &profileId) const {
    return appDir() + '/' + loopFileNameForProfile(profileId);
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
    if (m_signage || m_startingSignage || m_rendering)
        return;
    // Nothing to show means no scan and no start: with chosen TVs known
    // that is every profile they point at being empty (startSignage would
    // fail -5 on any empty one, so the window opens only when all of
    // them have items); with none known yet, no profile having items.
    const QStringList needed = neededProfileIds();
    bool showable = false;
    if (!needed.isEmpty()) {
        showable = true;
        for (const QString &id : needed) {
            const Profile *profile = profileById(id);
            if (!profile || profile->items.isEmpty())
                showable = false;
        }
    } else {
        for (const Profile &profile : m_profiles) {
            if (!profile.items.isEmpty())
                showable = true;
        }
    }
    if (!showable)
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

Backend::Profile *Backend::currentProfile() {
    return profileById(m_currentProfileId);
}

const Backend::Profile *Backend::currentProfile() const {
    return profileById(m_currentProfileId);
}

Backend::Profile *Backend::profileById(const QString &profileId) {
    for (Profile &profile : m_profiles) {
        if (profile.id == profileId)
            return &profile;
    }
    return m_profiles.isEmpty() ? nullptr : &m_profiles.first();
}

const Backend::Profile *Backend::profileById(const QString &profileId) const {
    for (const Profile &profile : m_profiles) {
        if (profile.id == profileId)
            return &profile;
    }
    return m_profiles.isEmpty() ? nullptr : &m_profiles.first();
}

QVector<Backend::Item> &Backend::currentItems() {
    Profile *current = currentProfile();
    if (!current) {
        Profile fallback;
        fallback.id = QStringLiteral("default");
        fallback.name = QStringLiteral("Default");
        m_profiles.append(fallback);
        m_currentProfileId = fallback.id;
        current = &m_profiles.last();
    }
    return current->items;
}

void Backend::markDirty(const QString &profileId) {
    if (Profile *profile = profileById(profileId))
        profile->dirty = true;
}

void Backend::markCurrentDirty() {
    markDirty(m_currentProfileId);
}

QString Backend::uniqueProfileName(const QString &base, const QString &ignoreProfileId) const {
    QString taken;
    for (const Profile &profile : m_profiles) {
        if (profile.id != ignoreProfileId)
            taken += profile.name + '\n';
    }
    QStringList used = taken.split('\n');
    if (!used.contains(base))
        return base;
    for (int suffix = 2;; ++suffix) {
        const QString candidate = QStringLiteral("%1 (%2)").arg(base).arg(suffix);
        if (!used.contains(candidate))
            return candidate;
    }
}

QString Backend::resolvedProfileId(const Tv &tv) const {
    const QString assigned = m_tvProfiles.value(tv.descriptionUrl);
    if (!assigned.isEmpty() && profileById(assigned) && profileById(assigned)->id == assigned)
        return assigned;
    if (!tv.profileId.isEmpty() && profileById(tv.profileId) && profileById(tv.profileId)->id == tv.profileId)
        return tv.profileId;
    return currentProfileId();
}

void Backend::applyTvProfileAssignments() {
    for (Tv &tv : m_tvs)
        tv.profileId = resolvedProfileId(tv);
}

void Backend::applySavedVolume(Tv &tv) const {
    const auto saved = m_tvVolumes.constFind(tv.descriptionUrl);
    if (saved != m_tvVolumes.constEnd() && saved->has) {
        tv.volume = saved->volume;
        tv.muted = saved->muted;
    }
}

void Backend::applySavedTvVolumes() {
    for (Tv &tv : m_tvs)
        applySavedVolume(tv);
}

void Backend::applyTvVolume(const Tv &tv, const std::function<void()> &done) {
    // Best effort by design: every path ends in done(), so a TV with no
    // RenderingControl service (or one that errors) still gets its loop.
    auto send = [this, tv, done](const QString &renderingControlUrl) {
        if (renderingControlUrl.isEmpty() || tv.volume < 0) {
            done();
            return;
        }
        soapCall(renderingControlUrl, "SetVolume", setVolumeInner(tv.volume),
                 [this, tv, done, renderingControlUrl](bool, const QByteArray &, int) {
                     soapCall(renderingControlUrl, "SetMute", setMuteInner(tv.muted),
                              [done](bool, const QByteArray &, int) { done(); }, QStringLiteral("RenderingControl:1"));
                 },
                 QStringLiteral("RenderingControl:1"));
    };
    if (!tv.renderingControlUrl.isEmpty()) {
        send(tv.renderingControlUrl);
        return;
    }
    if (tv.descriptionUrl.isEmpty()) {
        done();
        return;
    }
    fetchDescription(QUrl(tv.descriptionUrl),
                     [this, tv, done, send](bool ok, const QString &, const QString &, const QString &control,
                                            const QString &renderingControl) {
                         if (ok) {
                             for (Tv &known : m_tvs) {
                                 if (known.descriptionUrl == tv.descriptionUrl) {
                                     if (!control.isEmpty())
                                         known.controlUrl = control;
                                     known.renderingControlUrl = renderingControl;
                                 }
                             }
                         }
                         send(ok ? renderingControl : QString());
                     });
}

QStringList Backend::neededProfileIds() const {
    QStringList ids;
    for (const Tv &tv : m_tvs) {
        if (!tv.chosen)
            continue;
        const QString id = resolvedProfileId(tv);
        if (!ids.contains(id))
            ids.append(id);
    }
    return ids;
}

QString Backend::renderedPath() const {
    return outputPath(currentProfileId());
}

QString Backend::profileServerUrl(const QString &profileId) const {
    return m_server ? m_server->urlForRoute(routeForProfile(profileId.isEmpty() ? currentProfileId() : profileId))
                    : QString();
}

void Backend::loadTvProfileAssignments() {
    QFile file(appDir() + "/playlist.json");
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    const QJsonArray savedProfiles = root.value("profiles").toArray();
    QVector<Profile> profiles;
    for (const QJsonValue &value : savedProfiles) {
        const QJsonObject object = value.toObject();
        Profile profile;
        profile.id = object.value("id").toString().trimmed();
        profile.name = object.value("name").toString().trimmed();
        if (!profile.id.isEmpty())
            profiles.append(profile);
    }
    if (!profiles.isEmpty() && currentItems().isEmpty()
        && m_profiles.size() == 1 && m_profiles.first().items.isEmpty())
        m_profiles = profiles;
    const QJsonObject assignments = root.value("tvProfiles").toObject();
    for (auto it = assignments.begin(); it != assignments.end(); ++it)
        m_tvProfiles.insert(it.key(), it.value().toString());
    const QJsonObject volumes = root.value("tvVolumes").toObject();
    for (auto it = volumes.begin(); it != volumes.end(); ++it) {
        const QJsonObject saved = it.value().toObject();
        if (!saved.contains("volume"))
            continue;
        m_tvVolumes.insert(it.key(),
                           SavedVolume{normalizedVolume(saved.value("volume").toInt()), saved.value("muted").toBool(),
                                       true});
    }
    const QString current = root.value("currentProfile").toString();
    if (profileById(current) && profileById(current)->id == current)
        m_currentProfileId = current;
    rebuildProfilesCache();
}

QString Backend::profileIdForTv(const QString &descriptionUrl) const {
    for (const Tv &tv : m_tvs) {
        if (tv.descriptionUrl == descriptionUrl)
            return resolvedProfileId(tv);
    }
    const QString assigned = m_tvProfiles.value(descriptionUrl);
    if (!assigned.isEmpty() && profileById(assigned) && profileById(assigned)->id == assigned)
        return assigned;
    return currentProfileId();
}

void Backend::loadPlaylist() {
    loadSettings();
    QDir().mkpath(appDir());
    m_profiles.clear();
    m_tvProfiles.clear();
    m_tvVolumes.clear();
    // The loops on disk say nothing about what their clock items showed,
    // so the next start formats them fresh instead of trusting stale files.
    m_clockSnapshots.clear();
    m_clockRenderedAts.clear();
    m_pendingClockRefresh = false;
    m_pendingClockProfileId.clear();
    m_clockRefreshFailedProfiles.clear();
    QJsonObject root;
    QFile file(appDir() + "/playlist.json");
    if (file.open(QIODevice::ReadOnly))
        root = QJsonDocument::fromJson(file.readAll()).object();

    const QJsonArray savedProfiles = root.value("profiles").toArray();
    QStringList usedIds;
    if (!savedProfiles.isEmpty()) {
        for (const QJsonValue &value : savedProfiles) {
            const QJsonObject object = value.toObject();
            Profile profile = profileFromJson(object);
            profile.id = object.value("id").toString().trimmed();
            profile.name = object.value("name").toString().trimmed();
            if (profile.id.isEmpty() || usedIds.contains(profile.id))
                profile.id = nextProfileId(usedIds);
            if (profile.name.isEmpty())
                profile.name = profile.id == QStringLiteral("default") ? QStringLiteral("Default") : profile.id;
            usedIds.append(profile.id);
            m_profiles.append(profile);
        }
        const QJsonObject savedAssignments = root.value("tvProfiles").toObject();
        for (auto it = savedAssignments.begin(); it != savedAssignments.end(); ++it)
            m_tvProfiles.insert(it.key(), it.value().toString());
    } else {
        // Migration: the single playlist saved before profiles existed —
        // its items, transition, photo motion, and watch folder — becomes
        // the Default profile, keeping its loop.mp4 file name, so an
        // upgraded install loses nothing and re-renders nothing.
        Profile migrated = profileFromJson(root);
        migrated.id = QStringLiteral("default");
        migrated.name = QStringLiteral("Default");
        m_profiles.append(migrated);
    }
    if (m_profiles.isEmpty()) {
        Profile fallback;
        fallback.id = QStringLiteral("default");
        fallback.name = QStringLiteral("Default");
        m_profiles.append(fallback);
    }
    m_currentProfileId = root.value("currentProfile").toString();
    if (!profileById(m_currentProfileId) || profileById(m_currentProfileId)->id != m_currentProfileId)
        m_currentProfileId = m_profiles.first().id;
    const QJsonObject volumes = root.value("tvVolumes").toObject();
    for (auto it = volumes.begin(); it != volumes.end(); ++it) {
        const QJsonObject saved = it.value().toObject();
        if (!saved.contains("volume"))
            continue;
        m_tvVolumes.insert(it.key(),
                           SavedVolume{normalizedVolume(saved.value("volume").toInt()), saved.value("muted").toBool(),
                                       true});
    }
    for (Profile &profile : m_profiles)
        profile.dirty = !QFileInfo::exists(outputPath(profile.id));

    // A fresh load re-baselines the folder: the first sync after it adopts
    // what is there without counting it as a change worth a re-render.
    m_watchSeen.clear();
    m_watchApplied.clear();
    m_watchSyncPending = false;
    m_watchState = watchFolderEnabled() ? WatchState::Watching : WatchState::Off;
    configureWatchWatcher();
    loadPositions();
    applyTvProfileAssignments();
    emit settingsChanged();
    rebuildProfilesCache();
    rebuildItemsCache();
    if (!m_tvs.isEmpty())
        rebuildTvsCache();
    refreshWatchStatus();
    if (watchFolderEnabled() && !watchFolder().isEmpty())
        m_watchTimer->start(1);
    if (m_state == State::Idle)
        refreshStatus();
}

QJsonObject Backend::profileToJson(const Profile &profile) const {
    QJsonArray array;
    for (const Item &item : profile.items) {
        array.append(QJsonObject{{"kind", item.kind},
                                 {"path", item.path},
                                 {"url", item.remoteUrl},
                                 {"title", item.title},
                                 {"text", item.text},
                                 {"timeFormat", item.timeFormat},
                                 {"dateFormat", item.dateFormat},
                                 {"refresh", item.refreshSec},
                                 {"duration", item.duration},
                                 {"kenBurns", item.kenBurns},
                                 {"kenBurnsDirection", item.kenBurnsDirection},
                                 {"zone", item.zone},
                                 {"watch", item.fromWatch},
                                 {"slideBackground", item.slideBackground},
                                 {"slideTextColor", item.slideTextColor},
                                 {"slideScale", item.slideScale},
                                 {"slideLayout", item.slideLayout}});
    }
    return QJsonObject{{"id", profile.id},
                       {"name", profile.name},
                       {"items", array},
                       {"fadeSeconds", profile.fadeSeconds},
                       {"kenBurns", profile.kenBurns},
                       {"layout", profile.splitLayout ? QStringLiteral("split") : QStringLiteral("full")},
                       {"watchFolder", profile.watchFolder},
                       {"watchFolderEnabled", profile.watchFolderEnabled},
                       {"backgroundTrack", profile.backgroundTrack},
                       {"slideBackground", profile.lastSlideBackground},
                       {"slideTextColor", profile.lastSlideTextColor},
                       {"slideScale", profile.lastSlideScale},
                       {"slideLayout", profile.lastSlideLayout}};
}

Backend::Profile Backend::profileFromJson(const QJsonObject &object) const {
    Profile profile;
    // Playlists saved before transitions existed have neither key, so the
    // one-second fade and photo motion simply become the defaults.
    profile.fadeSeconds = qBound(0.0, object.value("fadeSeconds").toDouble(1.0), 5.0);
    profile.kenBurns = object.value("kenBurns").toBool(true);
    // Playlists saved before layouts existed have no key and keep the
    // full-frame render they were saved with.
    profile.splitLayout = object.value("layout").toString() == QStringLiteral("split");
    for (const QJsonValue &value : object.value("items").toArray()) {
        const QJsonObject itemObject = value.toObject();
        Item item;
        item.kind = itemObject.value("kind").toString();
        item.path = itemObject.value("path").toString();
        // A remote item keeps its URL, not its cache path: the cache
        // file is re-derived from the URL, so a moved data directory or
        // a cleaned cache re-downloads instead of losing the item.
        item.remoteUrl = itemObject.value("url").toString().trimmed();
        if (!item.remoteUrl.isEmpty() && isRemoteUrl(item.remoteUrl))
            item.path = remoteCachePath(item.remoteUrl);
        else
            item.remoteUrl.clear();
        item.title = itemObject.value("title").toString();
        item.text = itemObject.value("text").toString();
        item.timeFormat = itemObject.value("timeFormat").toString();
        item.dateFormat = itemObject.value("dateFormat").toString();
        item.refreshSec = itemObject.value("refresh").toInt(0);
        item.duration = itemObject.value("duration").toInt(8);
        item.kenBurns = itemObject.value("kenBurns").toBool(true);
        item.kenBurnsDirection = normalizedKenBurnsDirection(itemObject.value("kenBurnsDirection").toString());
        item.zone = normalizedItemZone(item.kind, itemObject.value("zone").toString());
        item.fromWatch = itemObject.value("watch").toBool();
        // A slide saved before styles existed has none of these keys
        // and keeps the one look they all had.
        item.slideBackground =
            normalizedSlideColor(itemObject.value("slideBackground").toString(), "#14171d");
        item.slideTextColor =
            normalizedSlideColor(itemObject.value("slideTextColor").toString(), "#ffffff");
        item.slideScale = normalizedSlideScale(itemObject.value("slideScale").toInt(100));
        item.slideLayout = normalizedSlideLayout(itemObject.value("slideLayout").toString());
        if (item.kind == "image" || item.kind == "video" || item.kind == "text" || item.kind == "clock")
            profile.items.append(item);
    }
    // The last style used, saved beside the items. A playlist saved
    // before it existed recovers it from the last slide in the list,
    // which is the style its newest slide was styled with.
    if (object.contains("slideBackground") || object.contains("slideTextColor")
        || object.contains("slideScale") || object.contains("slideLayout")) {
        profile.lastSlideBackground =
            normalizedSlideColor(object.value("slideBackground").toString(), "#14171d");
        profile.lastSlideTextColor =
            normalizedSlideColor(object.value("slideTextColor").toString(), "#ffffff");
        profile.lastSlideScale = normalizedSlideScale(object.value("slideScale").toInt(100));
        profile.lastSlideLayout = normalizedSlideLayout(object.value("slideLayout").toString());
    } else {
        for (int i = profile.items.size() - 1; i >= 0; --i) {
            const Item &item = profile.items.at(i);
            if (item.kind == "text" || item.kind == "clock") {
                profile.lastSlideBackground = item.slideBackground;
                profile.lastSlideTextColor = item.slideTextColor;
                profile.lastSlideScale = item.slideScale;
                profile.lastSlideLayout = item.slideLayout;
                break;
            }
        }
    }
    profile.watchFolder = cleanWatchPath(object.value("watchFolder").toString());
    profile.watchFolderEnabled = object.value("watchFolderEnabled").toBool();
    if (profile.watchFolder.isEmpty())
        profile.watchFolderEnabled = false;
    // Playlists saved before background tracks existed have no key and
    // simply keep playing their videos' own sound.
    const QString track = cleanWatchPath(object.value("backgroundTrack").toString());
    profile.backgroundTrack = !track.isEmpty() && isAudioPath(track) ? track : QString();
    return profile;
}

bool Backend::exportPackage(const QString &zipPath) {
    m_packageMissing.clear();
    const Profile *current = currentProfile();
    if (!current || zipPath.isEmpty())
        return false;
    const QJsonObject root{{"profiles", QJsonArray{profileToJson(*current)}},
                           {"currentProfile", current->id}};
    return Package::exportPackage(root, zipPath, &m_packageMissing);
}

bool Backend::importPackage(const QString &zipPath, const QString &destDir, bool replace) {
    m_packageMissing.clear();
    Profile *current = currentProfile();
    if (!current || zipPath.isEmpty() || destDir.isEmpty() || m_rendering || m_signage)
        return false;
    QJsonObject root;
    if (!Package::importPackage(zipPath, destDir, &root, &m_packageMissing))
        return false;
    const QJsonArray profiles = root.value("profiles").toArray();
    if (profiles.isEmpty())
        return false;
    const Profile imported = profileFromJson(profiles.first().toObject());
    if (replace) {
        // The package carries no watch folder of this machine's, so the
        // replaced profile stops watching the old one too.
        current->watchFolder.clear();
        current->watchFolderEnabled = false;
        m_watchSeen.clear();
        m_watchApplied.clear();
        current->fadeSeconds = imported.fadeSeconds;
        current->kenBurns = imported.kenBurns;
        current->splitLayout = imported.splitLayout;
        current->backgroundTrack = imported.backgroundTrack;
        current->lastSlideBackground = imported.lastSlideBackground;
        current->lastSlideTextColor = imported.lastSlideTextColor;
        current->lastSlideScale = imported.lastSlideScale;
        current->lastSlideLayout = imported.lastSlideLayout;
        current->items = imported.items;
        configureWatchWatcher();
        refreshWatchStatus();
    }
    if (!replace) {
        current->items += imported.items;
        if (current->backgroundTrack.isEmpty())
            current->backgroundTrack = imported.backgroundTrack;
    }
    markCurrentDirty();
    emit settingsChanged();
    rebuildItemsCache();
    savePlaylist();
    if (m_state == State::Error || m_state == State::Idle)
        setState(State::Idle);
    return true;
}

void Backend::savePlaylist() {
    QDir().mkpath(appDir());
    QJsonArray profiles;
    QStringList knownIds;
    for (const Profile &profile : m_profiles) {
        knownIds.append(profile.id);
        profiles.append(profileToJson(profile));
    }
    // Assignments to profiles that no longer exist are dropped with them.
    QJsonObject assignments;
    QMap<QString, QString> kept;
    for (auto it = m_tvProfiles.begin(); it != m_tvProfiles.end(); ++it) {
        if (!knownIds.contains(it.value()))
            continue;
        assignments.insert(it.key(), it.value());
        kept.insert(it.key(), it.value());
    }
    m_tvProfiles = kept;
    // A saved volume belongs to a TV by its address, whatever profile it
    // shows, so none of them is pruned here: an unplugged TV that comes
    // back still gets the volume it was left at.
    QJsonObject savedVolumes;
    for (auto it = m_tvVolumes.begin(); it != m_tvVolumes.end(); ++it) {
        if (!it.value().has)
            continue;
        savedVolumes.insert(it.key(), QJsonObject{{"volume", it.value().volume}, {"muted", it.value().muted}});
    }
    QSaveFile file(appDir() + "/playlist.json");
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(QJsonObject{{"profiles", profiles},
                                          {"currentProfile", m_currentProfileId},
                                          {"tvProfiles", assignments},
                                          {"tvVolumes", savedVolumes}})
                   .toJson(QJsonDocument::Indented));
    file.commit();
}

void Backend::rebuildProfilesCache() {
    QVariantList cache;
    for (const Profile &profile : m_profiles) {
        cache.append(QVariantMap{{"id", profile.id}, {"name", profile.name}, {"items", profile.items.size()}});
    }
    m_profilesCache = cache;
    emit profilesChanged();
    // The last-styled values belong to whichever profile is current, so a
    // profile rebuild (a load, a switch, a rename) is when they can move.
    emit slideStyleChanged();
}

QStringList Backend::profileNames() const {
    QStringList names;
    for (const Profile &profile : m_profiles)
        names.append(profile.name);
    return names;
}

QString Backend::currentProfileName() const {
    const Profile *current = currentProfile();
    return current ? current->name : QString();
}

QString Backend::lastSlideBackground() const {
    const Profile *current = currentProfile();
    return current ? current->lastSlideBackground : QStringLiteral("#14171d");
}

QString Backend::lastSlideTextColor() const {
    const Profile *current = currentProfile();
    return current ? current->lastSlideTextColor : QStringLiteral("#ffffff");
}

int Backend::lastSlideScale() const {
    const Profile *current = currentProfile();
    return current ? current->lastSlideScale : 100;
}

QString Backend::lastSlideLayout() const {
    const Profile *current = currentProfile();
    return current ? current->lastSlideLayout : QStringLiteral("center");
}

void Backend::rememberSlideStyle(const QString &slideBackground, const QString &slideTextColor, int slideScale,
                                 const QString &slideLayout) {
    Profile *current = currentProfile();
    if (!current)
        return;
    current->lastSlideBackground = normalizedSlideColor(slideBackground, current->lastSlideBackground);
    current->lastSlideTextColor = normalizedSlideColor(slideTextColor, current->lastSlideTextColor);
    current->lastSlideScale = normalizedSlideScale(slideScale);
    current->lastSlideLayout = normalizedSlideLayout(slideLayout);
    emit slideStyleChanged();
}

int Backend::currentProfileIndex() const {
    for (int i = 0; i < m_profiles.size(); ++i) {
        if (m_profiles.at(i).id == m_currentProfileId)
            return i;
    }
    return 0;
}

QString Backend::addProfile(const QString &name) {
    if (m_rendering || m_signage || m_startingSignage)
        return {};
    QStringList ids;
    for (const Profile &profile : m_profiles)
        ids.append(profile.id);
    const QString trimmed = name.trimmed();
    const QString wanted = trimmed.isEmpty() ? tr("Profile %1").arg(ids.size() + 1) : trimmed;
    Profile profile;
    profile.id = nextProfileId(ids);
    profile.name = uniqueProfileName(wanted, {});
    m_profiles.append(profile);
    // A new profile is the one being edited: the window goes straight to
    // it, so the next media picked lands in the profile just created.
    m_currentProfileId = profile.id;
    m_watchSeen.clear();
    m_watchApplied.clear();
    m_watchSyncPending = false;
    m_watchState = WatchState::Off;
    configureWatchWatcher();
    rebuildProfilesCache();
    rebuildItemsCache();
    emit settingsChanged();
    refreshWatchStatus();
    emit watchFolderChanged();
    savePlaylist();
    if (m_state == State::Idle)
        refreshStatus();
    return profile.id;
}

void Backend::renameProfile(const QString &profileId, const QString &name) {
    Profile *profile = profileById(profileId);
    if (!profile || profile->id != profileId)
        return;
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty() || trimmed == profile->name)
        return;
    profile->name = uniqueProfileName(trimmed, profileId);
    rebuildProfilesCache();
    savePlaylist();
}

void Backend::removeProfile(const QString &profileId) {
    if (m_profiles.size() <= 1 || m_rendering || m_signage || m_startingSignage)
        return;
    int index = -1;
    for (int i = 0; i < m_profiles.size(); ++i) {
        if (m_profiles.at(i).id == profileId)
            index = i;
    }
    if (index < 0)
        return;
    // TVs on the deleted profile move to Default when it stays, otherwise
    // to the first remaining profile: a TV must always show something.
    QString fallbackId;
    for (const Profile &profile : m_profiles) {
        if (profile.id != profileId && profile.id == QStringLiteral("default"))
            fallbackId = profile.id;
    }
    if (fallbackId.isEmpty()) {
        for (const Profile &profile : m_profiles) {
            if (profile.id != profileId) {
                fallbackId = profile.id;
                break;
            }
        }
    }
    const bool wasCurrent = m_currentProfileId == profileId;
    m_profiles.remove(index);
    QFile::remove(outputPath(profileId));
    QFile::remove(cacheDir() + QStringLiteral("/rotated-%1.mp4").arg(profileId));
    m_positions.remove(profileId);
    savePositions();
    for (Tv &tv : m_tvs) {
        if (tv.profileId == profileId)
            tv.profileId = fallbackId;
    }
    for (auto it = m_tvProfiles.begin(); it != m_tvProfiles.end(); ++it) {
        if (it.value() == profileId)
            it.value() = fallbackId;
    }
    if (wasCurrent) {
        m_currentProfileId = fallbackId;
        m_watchSeen.clear();
        m_watchApplied.clear();
        m_watchSyncPending = false;
        m_watchState = watchFolderEnabled() ? WatchState::Watching : WatchState::Off;
        configureWatchWatcher();
    }
    rebuildProfilesCache();
    rebuildItemsCache();
    rebuildTvsCache();
    emit settingsChanged();
    refreshWatchStatus();
    emit watchFolderChanged();
    savePlaylist();
    if (m_state == State::Idle)
        refreshStatus();
    if (watchFolderEnabled() && !watchFolder().isEmpty() && wasCurrent)
        m_watchTimer->start(1);
}

void Backend::setCurrentProfile(const QString &profileId) {
    if (profileId == m_currentProfileId || m_rendering || m_signage || m_startingSignage)
        return;
    Profile *target = profileById(profileId);
    if (!target || target->id != profileId)
        return;
    m_currentProfileId = profileId;
    // The watch folder belongs to the profile being edited, so switching
    // re-baselines it the way a fresh load does.
    m_watchSeen.clear();
    m_watchApplied.clear();
    m_watchSyncPending = false;
    m_watchState = watchFolderEnabled() ? WatchState::Watching : WatchState::Off;
    configureWatchWatcher();
    rebuildProfilesCache();
    rebuildItemsCache();
    emit settingsChanged();
    refreshWatchStatus();
    emit watchFolderChanged();
    savePlaylist();
    if (m_state == State::Idle)
        refreshStatus();
    if (watchFolderEnabled() && !watchFolder().isEmpty())
        m_watchTimer->start(1);
}

void Backend::setCurrentProfileIndex(int index) {
    if (index >= 0 && index < m_profiles.size())
        setCurrentProfile(m_profiles.at(index).id);
}

void Backend::setTvProfile(int tvIndex, const QString &profileId) {
    if (tvIndex < 0 || tvIndex >= m_tvs.size())
        return;
    Profile *target = profileById(profileId);
    if (!target || target->id != profileId)
        return;
    m_tvs[tvIndex].profileId = profileId;
    if (!m_tvs.at(tvIndex).descriptionUrl.isEmpty())
        m_tvProfiles.insert(m_tvs.at(tvIndex).descriptionUrl, profileId);
    rebuildTvsCache();
    savePlaylist();
}

void Backend::rebuildItemsCache() {
    QVariantList cache;
    for (const Item &item : currentItems()) {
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
        } else if (title.isEmpty() && !item.remoteUrl.isEmpty()) {
            title = QFileInfo(QUrl(item.remoteUrl).path()).fileName();
        } else if (title.isEmpty()) {
            title = QFileInfo(item.path).fileName();
        }
        cache.append(QVariantMap{{"kind", item.kind},
                                 {"title", title},
                                 {"text", text},
                                 // The words as stored, for the edit dialogs:
                                 // "title"/"text" above are what the list
                                 // shows, which for a slide with no title is
                                 // its first line again.
                                 {"rawTitle", item.title},
                                 {"rawText", item.text},
                                 {"path", item.path},
                                 {"url", item.remoteUrl},
                                 {"remote", !item.remoteUrl.isEmpty()},
                                 {"timeFormat", item.timeFormat},
                                 {"dateFormat", item.dateFormat},
                                 {"refresh", item.refreshSec},
                                 {"duration", item.duration},
                                 {"kenBurns", item.kenBurns},
                                 {"kenBurnsDirection", item.kenBurnsDirection},
                                 {"zone", item.zone},
                                 {"watch", item.fromWatch},
                                 {"slideBackground", item.slideBackground},
                                 {"slideTextColor", item.slideTextColor},
                                 {"slideScale", item.slideScale},
                                 {"slideLayout", item.slideLayout},
                                 {"missing", item.kind != "text" && item.kind != "clock" && item.remoteUrl.isEmpty()
                                               && !QFileInfo::exists(item.path)}});
    }
    m_itemsCache = cache;
    emit itemsChanged();
    refreshPreview();
}

void Backend::rebuildTvsCache() {
    QVariantList cache;
    for (const Tv &tv : m_tvs) {
        const QString profileId = resolvedProfileId(tv);
        const Profile *profile = profileById(profileId);
        cache.append(QVariantMap{{"name", tv.name},
                                 {"model", tv.model},
                                 {"descriptionUrl", tv.descriptionUrl},
                                 {"chosen", tv.chosen},
                                 {"profileId", profileId},
                                 {"profileName", profile ? profile->name : profileId},
                                 {"volume", tv.volume},
                                 {"muted", tv.muted}});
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

QString Backend::kindForUrl(const QUrl &url) {
    // QUrl::path() drops the query, so a signed link still names its suffix.
    return kindForPath(url.path());
}

bool Backend::isRemoteUrl(const QString &urlText) {
    const QUrl url(urlText.trimmed());
    if (url.scheme() != "http" && url.scheme() != "https")
        return false;
    if (url.host().isEmpty())
        return false;
    return !kindForUrl(url).isEmpty();
}

QString Backend::remoteCacheKey(const QString &url) {
    return QString(QCryptographicHash::hash(url.toUtf8(), QCryptographicHash::Sha256).toHex());
}

bool Backend::remoteCacheFresh(const QString &cachedEtag, qint64 cachedSize, const QString &remoteEtag,
                               qint64 remoteSize) {
    if (cachedSize < 0)
        return false;
    if (!cachedEtag.isEmpty() && !remoteEtag.isEmpty() && cachedEtag != remoteEtag)
        return false;
    if (remoteSize >= 0)
        return remoteSize == cachedSize;
    return !remoteEtag.isEmpty() && remoteEtag == cachedEtag;
}

void Backend::setRemoteMaxBytes(qint64 maxBytes) {
    if (maxBytes <= 0)
        return;
    m_remoteMaxBytes = maxBytes;
}

void Backend::setRemoteTimeoutMs(int timeoutMs) {
    if (timeoutMs <= 0)
        return;
    m_remoteTimeoutMs = timeoutMs;
}

bool Backend::isAudioPath(const QString &path) {
    return suffixIn(path, {"mp3", "wav", "ogg", "oga", "m4a", "aac", "flac", "opus", "aif", "aiff", "wma"});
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
        // A picker can hand back web links as well as files; both are items.
        if (url.scheme() == "http" || url.scheme() == "https") {
            if (appendRemoteItem(url))
                ++added;
            continue;
        }
        const QString path = url.toLocalFile();
        const QString kind = kindForPath(path);
        if (kind.isEmpty() || !QFileInfo::exists(path))
            continue;
        Item item;
        item.kind = kind;
        item.path = path;
        item.duration = kind == "image" ? 8 : 0;
        currentItems().append(item);
        ++added;
    }
    if (added == 0) {
        if (!urls.isEmpty())
            setState(State::Error, -10);
        return;
    }
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
    if (m_state == State::Error || m_state == State::Idle)
        setState(State::Idle);
}

bool Backend::appendRemoteItem(const QUrl &url) {
    if (!isRemoteUrl(url.toString()))
        return false;
    Item item;
    item.kind = kindForUrl(url);
    item.remoteUrl = url.toString();
    // The path is the cache file the render will fill in; nothing is
    // downloaded until then.
    item.path = remoteCachePath(item.remoteUrl);
    item.duration = item.kind == "image" ? 8 : 0;
    currentItems().append(item);
    return true;
}

void Backend::addMediaUrl(const QString &urlText) {
    if (!appendRemoteItem(QUrl(urlText.trimmed()))) {
        setState(State::Error, -13);
        return;
    }
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
    if (m_state == State::Error || m_state == State::Idle)
        setState(State::Idle);
}

void Backend::addTextSlide(const QString &title, const QString &text, int duration) {
    addTextSlide(title, text, duration, lastSlideBackground(), lastSlideTextColor(), lastSlideScale(),
                 lastSlideLayout());
}

void Backend::addTextSlide(const QString &title, const QString &text, int duration,
                           const QString &slideBackground, const QString &slideTextColor, int slideScale,
                           const QString &slideLayout) {
    if (title.trimmed().isEmpty() && text.trimmed().isEmpty())
        return;
    Item item;
    item.kind = "text";
    item.title = title.trimmed();
    item.text = text.trimmed();
    item.duration = qBound(2, duration, 600);
    item.slideBackground = normalizedSlideColor(slideBackground, "#14171d");
    item.slideTextColor = normalizedSlideColor(slideTextColor, "#ffffff");
    item.slideScale = normalizedSlideScale(slideScale);
    item.slideLayout = normalizedSlideLayout(slideLayout);
    currentItems().append(item);
    rememberSlideStyle(item.slideBackground, item.slideTextColor, item.slideScale, item.slideLayout);
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
    if (m_state == State::Error || m_state == State::Idle)
        setState(State::Idle);
}

void Backend::addClockSlide(const QString &timeFormat, const QString &dateFormat, int duration, int refreshSec) {
    addClockSlide(timeFormat, dateFormat, duration, refreshSec, lastSlideBackground(), lastSlideTextColor(),
                  lastSlideScale(), lastSlideLayout());
}

void Backend::addClockSlide(const QString &timeFormat, const QString &dateFormat, int duration, int refreshSec,
                            const QString &slideBackground, const QString &slideTextColor, int slideScale,
                            const QString &slideLayout) {
    Item item;
    item.kind = "clock";
    item.timeFormat = timeFormat.trimmed();
    item.dateFormat = dateFormat.trimmed();
    if (item.timeFormat.isEmpty() && item.dateFormat.isEmpty())
        item.timeFormat = QStringLiteral("HH:mm");
    item.refreshSec = qBound(0, refreshSec, 86400);
    item.duration = qBound(2, duration, 600);
    item.slideBackground = normalizedSlideColor(slideBackground, "#14171d");
    item.slideTextColor = normalizedSlideColor(slideTextColor, "#ffffff");
    item.slideScale = normalizedSlideScale(slideScale);
    item.slideLayout = normalizedSlideLayout(slideLayout);
    currentItems().append(item);
    rememberSlideStyle(item.slideBackground, item.slideTextColor, item.slideScale, item.slideLayout);
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
    if (m_state == State::Error || m_state == State::Idle)
        setState(State::Idle);
}

void Backend::setTextSlide(int index, const QString &title, const QString &text, int duration,
                           const QString &slideBackground, const QString &slideTextColor, int slideScale,
                           const QString &slideLayout) {
    if (index < 0 || index >= currentItems().size() || currentItems().at(index).kind != "text")
        return;
    if (title.trimmed().isEmpty() && text.trimmed().isEmpty())
        return;
    Item &item = currentItems()[index];
    item.title = title.trimmed();
    item.text = text.trimmed();
    item.duration = qBound(2, duration, 600);
    item.slideBackground = normalizedSlideColor(slideBackground, "#14171d");
    item.slideTextColor = normalizedSlideColor(slideTextColor, "#ffffff");
    item.slideScale = normalizedSlideScale(slideScale);
    item.slideLayout = normalizedSlideLayout(slideLayout);
    rememberSlideStyle(item.slideBackground, item.slideTextColor, item.slideScale, item.slideLayout);
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
}

void Backend::setClockSlide(int index, const QString &timeFormat, const QString &dateFormat, int duration,
                            int refreshSec, const QString &slideBackground, const QString &slideTextColor,
                            int slideScale, const QString &slideLayout) {
    if (index < 0 || index >= currentItems().size() || currentItems().at(index).kind != "clock")
        return;
    Item &item = currentItems()[index];
    item.timeFormat = timeFormat.trimmed();
    item.dateFormat = dateFormat.trimmed();
    if (item.timeFormat.isEmpty() && item.dateFormat.isEmpty())
        item.timeFormat = QStringLiteral("HH:mm");
    item.refreshSec = qBound(0, refreshSec, 86400);
    item.duration = qBound(2, duration, 600);
    item.slideBackground = normalizedSlideColor(slideBackground, "#14171d");
    item.slideTextColor = normalizedSlideColor(slideTextColor, "#ffffff");
    item.slideScale = normalizedSlideScale(slideScale);
    item.slideLayout = normalizedSlideLayout(slideLayout);
    rememberSlideStyle(item.slideBackground, item.slideTextColor, item.slideScale, item.slideLayout);
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
}

void Backend::setItemSlideStyle(int index, const QString &slideBackground, const QString &slideTextColor,
                                int slideScale, const QString &slideLayout) {
    if (index < 0 || index >= currentItems().size())
        return;
    Item &item = currentItems()[index];
    if (item.kind != "text" && item.kind != "clock")
        return;
    const QString background = normalizedSlideColor(slideBackground, "#14171d");
    const QString textColor = normalizedSlideColor(slideTextColor, "#ffffff");
    const int scale = normalizedSlideScale(slideScale);
    const QString layout = normalizedSlideLayout(slideLayout);
    if (item.slideBackground == background && item.slideTextColor == textColor && item.slideScale == scale
        && item.slideLayout == layout)
        return;
    item.slideBackground = background;
    item.slideTextColor = textColor;
    item.slideScale = scale;
    item.slideLayout = layout;
    rememberSlideStyle(item.slideBackground, item.slideTextColor, item.slideScale, item.slideLayout);
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
}

void Backend::removeItem(int index) {
    if (index < 0 || index >= currentItems().size())
        return;
    currentItems().remove(index);
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
    if (m_state == State::Idle)
        refreshStatus();
}

void Backend::moveItem(int index, int delta) {
    const int target = index + delta;
    if (index < 0 || index >= currentItems().size() || target < 0 || target >= currentItems().size())
        return;
    currentItems().swapItemsAt(index, target);
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
}

void Backend::setItemDuration(int index, int seconds) {
    if (index < 0 || index >= currentItems().size())
        return;
    Item &item = currentItems()[index];
    item.duration = item.kind == "video" ? qMax(0, seconds) : qBound(2, seconds, 600);
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
}

void Backend::setItemKenBurns(int index, bool enabled) {
    if (index < 0 || index >= currentItems().size() || currentItems().at(index).kind != "image")
        return;
    Item &item = currentItems()[index];
    if (item.kenBurns == enabled)
        return;
    item.kenBurns = enabled;
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
}

void Backend::setItemSide(int index, bool side) {
    if (index < 0 || index >= currentItems().size())
        return;
    Item &item = currentItems()[index];
    const QString zone = normalizedItemZone(item.kind, side ? QStringLiteral("side") : QStringLiteral("main"));
    if (item.zone == zone)
        return;
    item.zone = zone;
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
}

void Backend::setItemKenBurnsDirection(int index, const QString &direction) {
    if (index < 0 || index >= currentItems().size() || currentItems().at(index).kind != "image")
        return;
    Item &item = currentItems()[index];
    const QString normalized = normalizedKenBurnsDirection(direction);
    if (item.kenBurnsDirection == normalized)
        return;
    item.kenBurnsDirection = normalized;
    markCurrentDirty();
    rebuildItemsCache();
    savePlaylist();
}

void Backend::cycleItemKenBurnsDirection(int index) {
    if (index < 0 || index >= currentItems().size() || currentItems().at(index).kind != "image")
        return;
    static const QStringList directions{"in", "out", "left", "right"};
    const int current = directions.indexOf(normalizedKenBurnsDirection(currentItems().at(index).kenBurnsDirection));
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
        for (Item &item : currentItems()) {
            if (item.fromWatch) {
                item.fromWatch = false;
                demoted = true;
            }
        }
    }
    const bool changed = cleaned != watchFolder();
    currentProfile()->watchFolder = cleaned;
    currentProfile()->watchFolderEnabled = !cleaned.isEmpty();
    if (changed) {
        m_watchSeen.clear();
        m_watchApplied.clear();
    }
    m_watchState = watchFolderEnabled() ? WatchState::Watching : WatchState::Off;
    configureWatchWatcher();
    if (demoted)
        rebuildItemsCache();
    savePlaylist();
    refreshWatchStatus();
    if (watchFolderEnabled())
        m_watchTimer->start(1);
}

void Backend::setWatchFolderEnabled(bool enabled) {
    const bool wanted = enabled && !watchFolder().isEmpty();
    if (wanted == watchFolderEnabled())
        return;
    currentProfile()->watchFolderEnabled = wanted;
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
    if (!watchFolder().isEmpty()) {
        if (!watchFolderEnabled()) {
            text = tr("Watch folder is off: %1").arg(watchFolder());
        } else if (m_watchState == WatchState::Empty) {
            text = tr("Watch folder is empty: %1").arg(watchFolder());
        } else if (m_watchState == WatchState::Unavailable) {
            text = tr("Watch folder is unavailable: %1").arg(watchFolder());
            problem = true;
        } else {
            text = tr("Watching %1").arg(watchFolder());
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
    if (watchFolderEnabled() && QFileInfo(watchFolder()).isDir())
        m_watchWatcher->addPath(watchFolder());
}

void Backend::schedulePendingWatchSync() {
    if (!m_watchSyncPending)
        return;
    m_watchSyncPending = false;
    if (watchFolderEnabled() && !watchFolder().isEmpty())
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
    if (!watchFolderEnabled() || watchFolder().isEmpty())
        return;
    if (m_rendering || m_startingSignage) {
        // Mutating the playlist mid-render would move the indices its jobs
        // point at; finishRender and the cast's end reschedule this instead.
        m_watchSyncPending = true;
        return;
    }
    const QFileInfo folderInfo(watchFolder());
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
    if (!m_watchWatcher->directories().contains(watchFolder()))
        m_watchWatcher->addPath(watchFolder());
    QStringList present;
    for (const QFileInfo &info :
         QDir(watchFolder()).entryInfoList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name))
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
    for (const Item &item : currentItems()) {
        if (item.kind != "text")
            current.append(WatchRef{item.path, item.fromWatch});
    }
    const WatchPlan plan = watchPlan(current, signatures.keys());
    bool contentChanged = false;
    for (const Item &item : currentItems()) {
        if (!item.fromWatch)
            continue;
        const QString cleaned = cleanWatchPath(item.path);
        if (signatures.contains(cleaned) && m_watchApplied.value(cleaned) != signatures.value(cleaned)
            && m_watchApplied.contains(cleaned))
            contentChanged = true;
    }
    bool structural = false;
    bool listChanged = false;
    for (int i = currentItems().size() - 1; i >= 0; --i) {
        if (currentItems().at(i).fromWatch && plan.removePaths.contains(cleanWatchPath(currentItems().at(i).path))) {
            currentItems().remove(i);
            structural = true;
            listChanged = true;
        }
    }
    for (Item &item : currentItems()) {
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
        currentItems().append(item);
        structural = true;
        listChanged = true;
    }
    m_watchApplied = signatures;
    if (structural) {
        rebuildItemsCache();
        savePlaylist();
    }
    if (listChanged || contentChanged)
        markCurrentDirty();
    maybeAutoRefresh(listChanged || contentChanged);
}

void Backend::loadPositions() {
    m_positions.clear();
    QFile file(appDir() + "/positions.json");
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    if (root.isEmpty())
        return;
    auto parsePosition = [](const QJsonObject &object) {
        SavedPosition position;
        position.sec = object.value("sec").toDouble();
        position.duration = object.value("duration").toDouble();
        position.size = object.value("size").toVariant().toLongLong();
        position.mtime = object.value("mtime").toVariant().toLongLong();
        position.has = position.sec > 0;
        return position;
    };
    const QJsonObject profiles = root.value("profiles").toObject();
    if (!profiles.isEmpty()) {
        for (auto it = profiles.begin(); it != profiles.end(); ++it)
            m_positions.insert(it.key(), parsePosition(it.value().toObject()));
        return;
    }
    // Migration: the one global position saved before profiles existed
    // belonged to the only loop there was, which is now Default's.
    if (root.contains("sec")) {
        const Profile *fallback = profileById(QStringLiteral("default"));
        const QString target =
            fallback && fallback->id == QStringLiteral("default") ? fallback->id : currentProfileId();
        m_positions.insert(target, parsePosition(root));
    }
}

void Backend::savePositions() {
    QDir().mkpath(appDir());
    QJsonObject profiles;
    for (auto it = m_positions.begin(); it != m_positions.end(); ++it) {
        if (!it.value().has)
            continue;
        profiles.insert(it.key(),
                        QJsonObject{{"sec", qRound(it.value().sec * 1000) / 1000.0},
                                    {"duration", qRound(it.value().duration * 1000) / 1000.0},
                                    {"size", it.value().size},
                                    {"mtime", it.value().mtime}});
    }
    const QJsonObject root{{"profiles", profiles}};
    QSaveFile file(appDir() + "/positions.json");
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    file.commit();
}

double Backend::resumePositionFor(const QString &profileId) const {
    const auto it = m_positions.constFind(profileId.isEmpty() ? currentProfileId() : profileId);
    return it != m_positions.constEnd() && it->has ? it->sec : 0;
}

double Backend::resumePosition() const {
    return resumePositionFor(currentProfileId());
}

double Backend::savedResumeSec(const QString &profileId) {
    const QString id = profileId.isEmpty() ? currentProfileId() : profileId;
    SavedPosition &position = m_positions[id];
    if (!position.has)
        return 0;
    // A re-rendered loop is a different video at the same URL; a position
    // saved against the old file would resume into the wrong content.
    // Invalidation is per profile: re-rendering one loop forgets only its
    // own position, never the other profiles'.
    const QFileInfo output(outputPath(id));
    if (position.size != output.size() || position.mtime != output.lastModified().toSecsSinceEpoch()) {
        position.has = false;
        position.sec = 0;
        savePositions();
        return 0;
    }
    return position.sec > 3 ? position.sec : 0;
}

void Backend::setTvChosen(int index, bool chosen) {
    if (index < 0 || index >= m_tvs.size())
        return;
    m_tvs[index].chosen = chosen;
    rebuildTvsCache();
}

void Backend::setTvVolume(int index, int volume) {
    if (index < 0 || index >= m_tvs.size())
        return;
    const int clamped = normalizedVolume(volume);
    Tv &tv = m_tvs[index];
    if (tv.volume == clamped && m_tvVolumes.value(tv.descriptionUrl).has
        && m_tvVolumes.value(tv.descriptionUrl).volume == clamped)
        return;
    tv.volume = clamped;
    SavedVolume &saved = m_tvVolumes[tv.descriptionUrl];
    saved.volume = clamped;
    saved.muted = tv.muted;
    saved.has = true;
    rebuildTvsCache();
    savePlaylist();
    // Heard at once: the TV the slider belongs to gets the new level now,
    // not only at the next connect.
    applyTvVolume(tv, [] {});
}

void Backend::setTvMuted(int index, bool muted) {
    if (index < 0 || index >= m_tvs.size())
        return;
    Tv &tv = m_tvs[index];
    // Muting before any volume was chosen keeps the last volume the TV
    // itself reported (or the slider's middle when it reported none), so
    // the saved state is always a complete volume-plus-mute pair.
    if (!m_tvVolumes.value(tv.descriptionUrl).has && tv.volume < 0)
        tv.volume = 50;
    if (tv.muted == muted && m_tvVolumes.value(tv.descriptionUrl).has
        && m_tvVolumes.value(tv.descriptionUrl).muted == muted)
        return;
    tv.muted = muted;
    SavedVolume &saved = m_tvVolumes[tv.descriptionUrl];
    saved.volume = tv.volume;
    saved.muted = muted;
    saved.has = true;
    rebuildTvsCache();
    savePlaylist();
    applyTvVolume(tv, [] {});
}

void Backend::refreshTvVolume(int index) {
    if (index < 0 || index >= m_tvs.size())
        return;
    const Tv tv = m_tvs.at(index);
    // A saved volume is the one this TV will be restored to; asking the TV
    // what it remembers must not overwrite the answer on the way in.
    if (m_tvVolumes.value(tv.descriptionUrl).has)
        return;
    const QString descriptionUrl = tv.descriptionUrl;
    auto ask = [this, index, descriptionUrl](const QString &renderingControlUrl) {
        if (renderingControlUrl.isEmpty())
            return;
        soapCall(renderingControlUrl, "GetVolume", "<InstanceID>0</InstanceID><Channel>Master</Channel>",
                 [this, index, descriptionUrl, renderingControlUrl](bool ok, const QByteArray &body, int) {
                     if (ok && index < m_tvs.size() && m_tvs.at(index).descriptionUrl == descriptionUrl
                         && !m_tvVolumes.value(descriptionUrl).has) {
                         const int volume = volumeFromXml(body);
                         if (volume >= 0 && volume != m_tvs.at(index).volume) {
                             m_tvs[index].volume = volume;
                             rebuildTvsCache();
                         }
                     }
                     if (index >= m_tvs.size() || m_tvs.at(index).descriptionUrl != descriptionUrl)
                         return;
                     soapCall(renderingControlUrl, "GetMute", "<InstanceID>0</InstanceID><Channel>Master</Channel>",
                              [this, index, descriptionUrl](bool muteOk, const QByteArray &muteBody, int) {
                                  if (muteOk && index < m_tvs.size()
                                      && m_tvs.at(index).descriptionUrl == descriptionUrl
                                      && !m_tvVolumes.value(descriptionUrl).has) {
                                      const bool mut = muteFromXml(muteBody);
                                      if (mut != m_tvs.at(index).muted) {
                                          m_tvs[index].muted = mut;
                                          rebuildTvsCache();
                                      }
                                  }
                              },
                              QStringLiteral("RenderingControl:1"));
                 },
                 QStringLiteral("RenderingControl:1"));
    };
    if (!tv.renderingControlUrl.isEmpty()) {
        ask(tv.renderingControlUrl);
        return;
    }
    if (tv.descriptionUrl.isEmpty())
        return;
    fetchDescription(QUrl(tv.descriptionUrl),
                     [this, ask, descriptionUrl](bool ok, const QString &, const QString &, const QString &control,
                                                 const QString &renderingControl) {
                         if (!ok)
                             return;
                         for (Tv &known : m_tvs) {
                             if (known.descriptionUrl == descriptionUrl) {
                                 if (!control.isEmpty())
                                     known.controlUrl = control;
                                 known.renderingControlUrl = renderingControl;
                             }
                         }
                         ask(renderingControl);
                     });
}

void Backend::setTvDescriptionUrl(const QString &url) {
    m_tvs.clear();
    addTvDescriptionUrl(url);
}

void Backend::addTvDescriptionUrl(const QString &url) {
    Tv tv;
    tv.descriptionUrl = url;
    tv.chosen = true;
    tv.profileId = resolvedProfileId(tv);
    applySavedVolume(tv);
    m_tvs.append(tv);
    rebuildTvsCache();
    refreshTvVolume(m_tvs.size() - 1);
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

QByteArray Backend::soapEnvelope(const QString &action, const QString &inner, const QString &serviceNamespace) {
    const QString body = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                         "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                         "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                         "<s:Body><u:" + action + " xmlns:u=\"" + serviceNamespace + "\">"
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

bool Backend::parseDescription(const QByteArray &xml, QString *name, QString *model, QString *control,
                               QString *renderingControl) {
    const QString type = tagText(xml, "deviceType");
    if (!type.contains("MediaRenderer"))
        return false;
    if (name)
        *name = tagText(xml, "friendlyName");
    if (model)
        *model = tagText(xml, "modelName");
    if (control || renderingControl) {
        static const QRegularExpression service(R"(<service>(.*?)</service>)",
                                                QRegularExpression::DotMatchesEverythingOption);
        static const QRegularExpression typeTag(R"(<serviceType>([^<]*)</serviceType>)");
        static const QRegularExpression controlTag(R"(<controlURL>([^<]*)</controlURL>)");
        if (control)
            control->clear();
        if (renderingControl)
            renderingControl->clear();
        const QString text = QString::fromUtf8(xml);
        auto it = service.globalMatch(text);
        while (it.hasNext()) {
            const QString block = it.next().captured(1);
            const QString serviceType = typeTag.match(block).captured(1);
            if (control && control->isEmpty() && serviceType.contains("AVTransport"))
                *control = controlTag.match(block).captured(1);
            else if (renderingControl && renderingControl->isEmpty() && serviceType.contains("RenderingControl"))
                *renderingControl = controlTag.match(block).captured(1);
        }
        // AVTransport is what makes a description usable at all; a TV
        // without RenderingControl simply has no volume to control.
        if (control && control->isEmpty())
            return false;
    }
    return true;
}

int Backend::normalizedVolume(int volume) {
    return qBound(0, volume, 100);
}

QString Backend::setVolumeInner(int volume) {
    return "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredVolume>"
           + QString::number(normalizedVolume(volume)) + "</DesiredVolume>";
}

QString Backend::setMuteInner(bool muted) {
    return QStringLiteral("<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredMute>%1</DesiredMute>")
        .arg(muted ? 1 : 0);
}

int Backend::volumeFromXml(const QByteArray &xml) {
    bool ok = false;
    const int volume = tagText(xml, "CurrentVolume").toInt(&ok);
    return ok ? normalizedVolume(volume) : -1;
}

bool Backend::muteFromXml(const QByteArray &xml) {
    const QString value = tagText(xml, "CurrentMute").trimmed().toLower();
    return value == QStringLiteral("1") || value == QStringLiteral("true");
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

QString Backend::normalizedSlideColor(const QString &color, const QString &fallback) {
    // "#rrggbb" is what a playlist keeps; a named color and the ffmpeg
    // spelling (0xrrggbb, as a hand-written playlist might carry) read the
    // same. Anything QColor cannot name falls back.
    const auto parse = [](const QString &value) {
        QString text = value.trimmed();
        if (text.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive))
            text = '#' + text.mid(2);
        const QColor parsed(text);
        return parsed.isValid() ? parsed.name(QColor::HexRgb) : QString();
    };
    const QString parsed = parse(color);
    if (!parsed.isEmpty())
        return parsed;
    const QString parsedFallback = parse(fallback);
    // Both unusable is a caller bug; the original ground is the last resort
    // so the render still gets a color it can draw.
    return parsedFallback.isEmpty() ? QStringLiteral("#14171d") : parsedFallback;
}

QString Backend::normalizedSlideLayout(const QString &layout) {
    const QString lowered = layout.trimmed().toLower();
    return lowered == "lower-third" || lowered == "lower_third" || lowered == "lowerthird"
                   || lowered == "lower third" || lowered == "bottom"
               ? QStringLiteral("lower-third")
               : QStringLiteral("center");
}

int Backend::normalizedSlideScale(int scalePercent) {
    return qBound(50, scalePercent, 200);
}

QStringList Backend::textSegmentArgs(const QString &out, const QString &titleFile, const QString &bodyFile,
                                     const QString &boldFont, const QString &regularFont, int duration, int w,
                                     int h) {
    return textSegmentArgs(out, titleFile, bodyFile, boldFont, regularFont, duration, w, h, "#14171d",
                           "#ffffff", 100, "center");
}

QStringList Backend::textSegmentArgs(const QString &out, const QString &titleFile, const QString &bodyFile,
                                     const QString &boldFont, const QString &regularFont, int duration, int w,
                                     int h, const QString &slideBackground, const QString &slideTextColor,
                                     int slideScale, const QString &slideLayout, int bodyLines) {
    const QString background = normalizedSlideColor(slideBackground, "#14171d");
    const QString textColor = normalizedSlideColor(slideTextColor, "#ffffff");
    const double factor = normalizedSlideScale(slideScale) / 100.0;
    const int titleSize = qMax(8, qRound(54 * factor));
    const int bodySize = qMax(8, qRound(34 * factor));
    // The centered offsets and the lower-third band scale with the words,
    // so a larger size keeps the same gaps instead of running into the
    // other line; at 100% the centered offsets are exactly the ones slides
    // always had. The band anchors each line by its own drawn height, so a
    // multi-line body ends inside the frame instead of running off the
    // bottom edge, and the title sits above the body's estimated height.
    QString titleY;
    QString bodyY;
    if (normalizedSlideLayout(slideLayout) == "lower-third") {
        const int lines = qMax(1, bodyLines);
        const int margin = qRound(48 * factor);
        const int bodyHeight = lines * bodySize + (lines - 1) * 10;
        titleY = "h-text_h-" + QString::number(margin + bodyHeight + qRound(24 * factor));
        bodyY = "h-text_h-" + QString::number(margin);
    } else {
        titleY = "(h/2)-" + QString::number(qRound(110 * factor));
        bodyY = "(h/2)+" + QString::number(qRound(16 * factor));
    }
    const QString ffmpegBackground = "0x" + background.mid(1);
    const QString ffmpegTextColor = "0x" + textColor.mid(1);
    const QString filter = "[0:v]drawtext=fontfile=" + filterEscape(boldFont)
                           + ":textfile=" + filterEscape(titleFile)
                           + ":fontsize=" + QString::number(titleSize)
                           + ":fontcolor=" + ffmpegTextColor
                           + ":x=(w-text_w)/2:y=" + titleY + ":line_spacing=8,"
                           + "drawtext=fontfile=" + filterEscape(regularFont)
                           + ":textfile=" + filterEscape(bodyFile)
                           + ":fontsize=" + QString::number(bodySize)
                           + ":fontcolor=" + ffmpegTextColor
                           + ":x=(w-text_w)/2:y=" + bodyY + ":line_spacing=10[v];"
                           + "[1:a]aresample=48000[a]";
    return {"-y", "-f", "lavfi", "-i",
            "color=c=" + ffmpegBackground + ":s=" + QString::number(w) + 'x' + QString::number(h) + ":r=30",
            "-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000",
            "-t", QString::number(duration), "-filter_complex", filter, "-map", "[v]", "-map", "[a]",
            "-c:v", "libx264", "-profile:v", "main", "-level", "4.1", "-preset", "veryfast", "-crf", "20",
            "-c:a", "aac", "-b:a", "128k", out};
}

int Backend::splitMainWidth(int w) {
    if (w < 2)
        return 0;
    const int main = (w * 2 / 3) & ~1;
    return main >= 2 ? main : 0;
}

int Backend::splitSideWidth(int w) {
    const int main = splitMainWidth(w);
    return main > 0 ? w - main : 0;
}

int Backend::splitSideItemIndex(int mainIndex, int sideCount) {
    if (mainIndex < 0 || sideCount <= 0)
        return -1;
    return qMin(mainIndex, sideCount - 1);
}

QStringList Backend::sideBlankSegmentArgs(const QString &out, int duration, int w, int h) {
    if (out.isEmpty() || duration <= 0 || w <= 0 || h <= 0)
        return {};
    // The text slides' dark background at strip size, same silent track as every segment.
    return {"-y", "-f", "lavfi", "-i",
            "color=c=0x14171d:s=" + QString::number(w) + 'x' + QString::number(h) + ":r=30",
            "-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000",
            "-t", QString::number(duration), "-filter_complex", "[0:v]format=yuv420p[v];[1:a]aresample=48000[a]",
            "-map", "[v]", "-map", "[a]", "-c:v", "libx264", "-profile:v", "main", "-level", "4.1", "-preset",
            "veryfast", "-crf", "20", "-c:a", "aac", "-b:a", "128k", out};
}

QStringList Backend::splitCompositeArgs(const QString &mainSegment, const QString &sideSegment, const QString &out,
                                        double duration, int mainWidth, int sideWidth, int h) {
    if (mainSegment.isEmpty() || sideSegment.isEmpty() || out.isEmpty() || duration <= 0 || mainWidth < 2
        || sideWidth < 2 || h <= 0)
        return {};
    // Both halves to 30 fps yuv420p for hstack, output trimmed to the main
    // item's duration (the side was generated a touch longer, in whole
    // seconds); the sound stays the main's.
    const QString filter = "[0:v]fps=30,format=yuv420p[left];[1:v]fps=30,format=yuv420p[right];"
                           "[left][right]hstack=inputs=2,format=yuv420p[v];"
                           "[0:a]aresample=48000,aformat=sample_fmts=fltp:channel_layouts=stereo[a]";
    return {"-y", "-i", mainSegment, "-i", sideSegment, "-filter_complex", filter, "-map", "[v]", "-map", "[a]",
            "-t",        secondsText(duration), "-c:v", "libx264", "-profile:v", "main", "-level", "4.1",
            "-preset",   "veryfast", "-crf", "20", "-c:a", "aac", "-b:a", "128k", "-ar", "48000", "-ac", "2", out};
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

double Backend::backgroundFadeSeconds(double loopDuration) {
    if (loopDuration <= 0)
        return 0;
    return qMin(1.0, loopDuration / 2);
}

QStringList Backend::backgroundMixArgs(const QString &loopPath, const QString &trackPath, double loopDuration,
                                       const QString &out) {
    if (loopPath.isEmpty() || trackPath.isEmpty() || loopDuration <= 0)
        return {};
    // The track is looped until it covers the whole loop, trimmed to the
    // loop's length, and faded in and out at the edges: the TV restarts
    // the file at the wrap, and without the fades that restart is a click
    // or a blast. The limiter keeps the sum of the loop's own sound and
    // the track from ever clipping.
    const double fade = backgroundFadeSeconds(loopDuration);
    const QString duration = secondsText(loopDuration);
    QString background = "[1:a]aresample=48000,aformat=sample_fmts=fltp:channel_layouts=stereo,atrim=0:" + duration
                         + ",asetpts=PTS-STARTPTS";
    if (fade > 0) {
        background += ",afade=t=in:st=0:d=" + secondsText(fade) + ",afade=t=out:st="
                      + secondsText(loopDuration - fade) + ":d=" + secondsText(fade);
    }
    background += "[bg]";
    const QString filter = "[0:a]aresample=48000,aformat=sample_fmts=fltp:channel_layouts=stereo[loop];"
                           + background + ";[loop][bg]amix=inputs=2:duration=first:normalize=0,alimiter=limit=0.95[a]";
    return {"-y", "-i", loopPath, "-stream_loop", "-1", "-i", trackPath, "-filter_complex",
            filter,                 "-map", "0:v", "-map", "[a]", "-c:v", "copy", "-c:a", "aac", "-b:a", "128k",
            "-ar",                  "48000", "-ac", "2", "-movflags", "+faststart", out};
}

QString Backend::concatListText(const QStringList &segments) {
    QString text;
    for (const QString &segment : segments)
        text += "file '" + QString(segment).replace('\'', "'\\''") + "'\n";
    return text;
}

// --- clock refresh ------------------------------------------------------------

bool Backend::isSideItem(const Item &item) const {
    return item.zone == "side" && (item.kind == "text" || item.kind == "clock");
}

QStringList Backend::segmentArgsForItem(const Profile *profile, const Item &item, const QString &out,
                                        int textDuration, int w, int h, const QString &textStem,
                                        const QDateTime &when, const QLocale &locale) {
    if (item.kind == "image")
        return imageSegmentArgs(item.path, out, item.duration, w, h, profile->kenBurns && item.kenBurns,
                                item.kenBurnsDirection);
    if (item.kind == "video")
        return videoSegmentArgs(item.path, out, item.duration, w, h, item.hasAudio);
    // Text and clock alike: the lines are formatted at `when` into the
    // stem's files, and textDuration is how long they are drawn — the
    // item's own seconds full frame, the paired main's in the side strip.
    const QString titleFile = cacheDir() + '/' + textStem + "-title.txt";
    const QString bodyFile = cacheDir() + '/' + textStem + "-body.txt";
    const QStringList lines = dynamicItemLines(item, when, locale);
    auto writeTextFile = [](const QString &path, const QString &content) {
        QFile handle(path);
        if (handle.open(QIODevice::WriteOnly))
            handle.write(content.toUtf8());
    };
    writeTextFile(titleFile, lines.value(0));
    writeTextFile(bodyFile, lines.value(1));
    return textSegmentArgs(out, titleFile, bodyFile, fontFile(true), fontFile(false), textDuration, w, h,
                           item.slideBackground, item.slideTextColor, item.slideScale, item.slideLayout,
                           lines.value(1).count('\n') + 1);
}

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

QStringList Backend::clockSnapshotLines(const QString &profileId, const QDateTime &when,
                                         const QLocale &locale) const {
    QStringList lines;
    const Profile *profile = profileById(profileId);
    if (!profile)
        return lines;
    for (const Item &item : profile->items) {
        if (isDynamicItem(item))
            lines.append(dynamicItemLines(item, when, locale).join('\n'));
    }
    return lines;
}

bool Backend::clockDueNow(const QString &profileId, const QDateTime &now) const {
    const Profile *profile = profileById(profileId);
    if (!profile)
        return false;
    QVector<Item> dynamic;
    for (const Item &item : profile->items) {
        if (isDynamicItem(item))
            dynamic.append(item);
    }
    if (dynamic.isEmpty())
        return false;
    const QStringList snapshot = m_clockSnapshots.value(profileId);
    const QDateTime renderedAt = m_clockRenderedAts.value(profileId);
    const QStringList current = clockSnapshotLines(profileId, now, QLocale());
    if (current == snapshot)
        return false;
    if (current.size() != snapshot.size())
        return true;
    for (int i = 0; i < dynamic.size(); ++i) {
        QStringList rendered{snapshot.value(i)};
        QStringList nowLines{current.value(i)};
        if (clockRefreshDue(rendered, nowLines, renderedAt, now, dynamic.at(i).refreshSec))
            return true;
    }
    return false;
}

void Backend::checkClockRefresh() {
    if (!m_signage || m_rendering || m_pendingClockRefresh)
        return;
    // One profile refreshes at a time: the first showing profile whose
    // dynamic lines are due (a failed profile is not retried this session).
    QStringList candidates = neededProfileIds();
    if (candidates.isEmpty()) {
        for (const ActiveTv &tv : m_active) {
            if (!candidates.contains(tv.profileId))
                candidates.append(tv.profileId);
        }
    }
    const QDateTime now = QDateTime::currentDateTime();
    for (const QString &id : candidates) {
        if (!m_clockRefreshFailedProfiles.contains(id) && clockDueNow(id, now)) {
            startClockRefresh(id);
            return;
        }
    }
    scheduleClockTimer();
}

void Backend::scheduleClockTimer() {
    m_clockTimer->stop();
    if (!m_signage || !m_monitoring || m_rendering || m_pendingClockRefresh)
        return;
    const QDateTime now = QDateTime::currentDateTime();
    qint64 delayMs = 0;
    bool hasCandidate = false;
    QStringList candidates = neededProfileIds();
    if (candidates.isEmpty()) {
        for (const ActiveTv &tv : m_active) {
            if (!candidates.contains(tv.profileId))
                candidates.append(tv.profileId);
        }
    }
    for (const QString &id : candidates) {
        if (m_clockRefreshFailedProfiles.contains(id))
            continue;
        const Profile *profile = profileById(id);
        if (!profile)
            continue;
        const QDateTime renderedAt = m_clockRenderedAts.value(id);
        for (const Item &item : profile->items) {
            if (!isDynamicItem(item))
                continue;
            // Due needs both: the text to have changed (at the next format
            // boundary) and the item's own spacing to have elapsed. Waiting
            // for just the spacing would re-ask forever when the text is
            // static for hours, as a weekday-only clock is.
            const int secs =
                secondsUntilClockChange(effectiveTimeFormat(item), effectiveDateFormat(item), now);
            if (secs < 0 && renderedAt.isValid())
                continue;
            qint64 candidate = secs < 0 ? 0 : secs * 1000LL;
            if (item.refreshSec > 0 && renderedAt.isValid())
                candidate = qMax(candidate, now.msecsTo(renderedAt.addSecs(item.refreshSec)));
            if (!hasCandidate || candidate < delayMs) {
                delayMs = candidate;
                hasCandidate = true;
            }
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

void Backend::startClockRefresh(const QString &profileId) {
    // Background only: the state stays Signage and the playing loop keeps
    // serving while ffmpeg rebuilds the dynamic segments into a staged
    // file. A refresh that cannot even start must not retry every poll.
    if ((fontFile(true).isEmpty() || fontFile(false).isEmpty())
        || QStandardPaths::findExecutable("ffmpeg").isEmpty()) {
        if (!m_clockRefreshFailedProfiles.contains(profileId))
            m_clockRefreshFailedProfiles.append(profileId);
        m_clockTimer->stop();
        return;
    }
    QDir().mkpath(cacheDir());
    m_renderProfileId = profileId;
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

bool Backend::promotePendingLoop(const QString &profileId) {
    const QString staged = cacheDir() + "/loop-next.mp4";
    if (!m_pendingClockRefresh || m_pendingClockProfileId != profileId || !QFileInfo::exists(staged))
        return false;
    // Replacing the served file is only safe between loop turns, which is
    // the one moment the callers use: a replay after the TV stopped, or a
    // start before anything plays.
    const QString destination = outputPath(profileId);
    QFile::remove(destination);
    if (!QFile::rename(staged, destination))
        return false;
    m_pendingClockRefresh = false;
    m_pendingClockProfileId.clear();
    if (Profile *profile = profileById(profileId))
        profile->dirty = false;
    m_signageOffsets[profileId] = 0;
    // The saved position pointed into the old file; the next polls save
    // against this one.
    SavedPosition &saved = m_positions[profileId];
    if (saved.has) {
        saved.has = false;
        saved.sec = 0;
        savePositions();
    }
    if (m_signage) {
        // Re-serve this profile's route from the promoted file and recast
        // its TVs under a versioned URL, so no player serves a cached copy
        // of the old loop at the plain route.
        m_server->serveFile(routeForProfile(profileId), destination, lanIpv4());
        ++m_loopRevision;
        const QUrl url(profileServerUrl(profileId) + QStringLiteral("?v=")
                       + QString::number(m_loopRevision));
        m_signageInners[profileId] = setUriInner(
            url, didlMetadata("Loop", url, m_signageMimes.value(profileId), m_signageFeatures.value(profileId)));
        QStringList urls;
        for (const QString &id : neededProfileIds())
            urls.append(id == profileId ? url.toString() : profileServerUrl(id));
        if (urls.isEmpty())
            urls.append(url.toString());
        m_serverUrl = urls.join(QStringLiteral(", "));
        emit serverChanged();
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

QString Backend::remoteCacheDir() const {
    // Beside the render cache, not in it: a render clears seg-*.mp4 there,
    // and a downloaded photo must survive the render that uses it.
    return appDir() + "/remote-cache";
}

QString Backend::remoteCachePath(const QString &url) const {
    const QString suffix = QFileInfo(QUrl(url).path()).suffix().toLower();
    return remoteCacheDir() + '/' + remoteCacheKey(url) + (suffix.isEmpty() ? QString() : '.' + suffix);
}

Backend::RemoteMeta Backend::readRemoteMeta(const QString &cachePath) {
    RemoteMeta meta;
    QFile file(cachePath + ".json");
    if (!file.open(QIODevice::ReadOnly))
        return meta;
    const QJsonObject object = QJsonDocument::fromJson(file.readAll()).object();
    meta.etag = object.value("etag").toString();
    return meta;
}

void Backend::writeRemoteMeta(const QString &cachePath, const RemoteMeta &meta) {
    QSaveFile file(cachePath + ".json");
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(QJsonObject{{"etag", meta.etag}}).toJson());
    file.commit();
}

void Backend::ensureRemoteCached(const QString &url, const std::function<void(bool)> &done) {
    if (!isRemoteUrl(url)) {
        done(false);
        return;
    }
    QDir().mkpath(remoteCacheDir());
    const QString path = remoteCachePath(url);
    if (!QFileInfo::exists(path)) {
        downloadRemote(url, path, {}, done);
        return;
    }
    const RemoteMeta meta = readRemoteMeta(path);
    const qint64 cachedSize = QFileInfo(path).size();
    if (cachedSize <= 0 || cachedSize > m_remoteMaxBytes) {
        downloadRemote(url, path, meta.etag, done);
        return;
    }
    // Revalidate before touching the body: a HEAD whose ETag and size still
    // match the cache means the file on disk is the file the URL serves.
    QNetworkRequest request{QUrl(url)};
    request.setHeader(QNetworkRequest::UserAgentHeader, "Loop/0.1.0");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(m_remoteTimeoutMs);
    if (!meta.etag.isEmpty())
        request.setRawHeader("If-None-Match", meta.etag.toUtf8());
    QNetworkReply *reply = m_net->head(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, url, path, meta, cachedSize, done] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QString etag = QString::fromUtf8(reply->rawHeader("ETag"));
        bool numeric = false;
        const qint64 remoteSize = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong(&numeric);
        const bool transportOk = reply->error() == QNetworkReply::NoError;
        reply->deleteLater();
        if (transportOk && status == 304) {
            done(true);
            return;
        }
        if (transportOk && status == 200
            && remoteCacheFresh(meta.etag, cachedSize, etag, numeric ? remoteSize : -1)) {
            done(true);
            return;
        }
        // Changed or unadvertised: download. A server refusing HEAD (405,
        // 501) gets the same conditional download instead of a failure; a
        // real error such as 404 or 500 fails the item.
        if ((transportOk && status == 200) || status == 405 || status == 501) {
            downloadRemote(url, path, meta.etag, done);
            return;
        }
        done(false);
    });
}

void Backend::downloadRemote(const QString &url, const QString &path, const QString &etag,
                             const std::function<void(bool)> &done) {
    QNetworkRequest request{QUrl(url)};
    request.setHeader(QNetworkRequest::UserAgentHeader, "Loop/0.1.0");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(m_remoteTimeoutMs);
    if (!etag.isEmpty())
        request.setRawHeader("If-None-Match", etag.toUtf8());
    const QString tmp = path + ".tmp";
    auto file = std::make_shared<QFile>(tmp);
    if (!file->open(QIODevice::WriteOnly)) {
        done(false);
        return;
    }
    auto total = std::make_shared<qint64>(0);
    QNetworkReply *reply = m_net->get(request);
    connect(reply, &QNetworkReply::readyRead, this, [this, reply, file, total] {
        while (reply->bytesAvailable() > 0) {
            const QByteArray chunk = reply->read(qMin<qint64>(reply->bytesAvailable(), 64 * 1024));
            *total += chunk.size();
            if (*total > m_remoteMaxBytes) {
                reply->abort();
                return;
            }
            file->write(chunk);
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, file, tmp, path, done] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QString newEtag = QString::fromUtf8(reply->rawHeader("ETag"));
        const bool ok = reply->error() == QNetworkReply::NoError && status == 200;
        const bool notModified = reply->error() == QNetworkReply::NoError && status == 304;
        reply->deleteLater();
        file->close();
        if (notModified && QFileInfo::exists(path)) {
            QFile::remove(tmp);
            done(true);
            return;
        }
        if (!ok || QFileInfo(tmp).size() > m_remoteMaxBytes) {
            // The old cache file, if any, is untouched: a failed download
            // never replaces a good copy with a partial one.
            QFile::remove(tmp);
            done(false);
            return;
        }
        QFile::remove(path);
        if (!QFile::rename(tmp, path)) {
            QFile::remove(tmp);
            done(false);
            return;
        }
        writeRemoteMeta(path, RemoteMeta{newEtag});
        done(true);
    });
}

void Backend::resolveRemoteItems() {
    if (m_remoteQueue.isEmpty()) {
        startNextProfileRender();
        return;
    }
    const QString url = m_remoteQueue.takeFirst();
    ensureRemoteCached(url, [this, url](bool ok) {
        if (!ok) {
            failRemoteRender(url);
            return;
        }
        resolveRemoteItems();
    });
}

void Backend::failRemoteRender(const QString &url) {
    // The item failed before ffmpeg started, so finishing the render as
    // failed is also what keeps the previous good loop in place.
    m_remoteQueue.clear();
    m_renderMode = RenderMode::Normal;
    finishRender(false, -12, url);
}

void Backend::soapCall(const QString &controlUrl, const QString &action, const QString &inner,
                       ReplyCallback callback, const QString &service) {
    if (controlUrl.isEmpty()) {
        callback(false, {}, 0);
        return;
    }
    QNetworkRequest request{QUrl(controlUrl)};
    request.setHeader(QNetworkRequest::ContentTypeHeader, "text/xml; charset=\"utf-8\"");
    request.setRawHeader("SOAPACTION",
                         ("\"urn:schemas-upnp-org:service:" + service + "#" + action + "\"").toUtf8());
    request.setTransferTimeout(30000);
    QNetworkReply *reply =
        m_net->post(request, soapEnvelope(action, inner, QStringLiteral("urn:schemas-upnp-org:service:") + service));
    connect(reply, &QNetworkReply::finished, this, [reply, callback] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        const bool ok = reply->error() == QNetworkReply::NoError && status == 200;
        reply->deleteLater();
        callback(ok, body, status);
    });
}

void Backend::fetchDescription(
    const QUrl &url,
    const std::function<void(bool, const QString &, const QString &, const QString &, const QString &)> &done) {
    httpGet(url, [url, done](bool ok, const QByteArray &body, int) {
        QString name, model, control, renderingControl;
        if (!ok || !parseDescription(body, &name, &model, &control, &renderingControl)) {
            done(false, {}, {}, {}, {});
            return;
        }
        done(true, name, model, url.resolved(QUrl(control)).toString(),
             renderingControl.isEmpty() ? QString() : url.resolved(QUrl(renderingControl)).toString());
    });
}

void Backend::rendererState(const QUrl &descriptionUrl, const std::function<void(const QString &)> &done) {
    fetchDescription(descriptionUrl,
                     [this, done](bool ok, const QString &, const QString &, const QString &control, const QString &) {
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
    fetchDescription(descriptionUrl,
                     [this, done](bool ok, const QString &, const QString &, const QString &control, const QString &) {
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
    applyTvProfileAssignments();
    applySavedTvVolumes();
    rebuildTvsCache();
    emit scanningChanged();
    // The sliders show what each TV is set to now; a scan that finds the
    // TV's saved volume already knows it, and refreshTvVolume leaves those
    // rows alone.
    for (int i = 0; i < m_tvs.size(); ++i)
        refreshTvVolume(i);
    if (!m_signage && !m_rendering)
        setState(State::Ready);
    emit scanFinished();
    // A scan that ends inside the window with signage wanted is the moment
    // the showing starts: the evaluator's next tick would also get there,
    // but the TV has just answered, so there is no reason to wait for it.
    // Every profile a chosen TV points at must have items, as in
    // evaluateSchedule(), so startSignage's per-profile -5 cannot fire here.
    bool everyNeededHasItems = chosenCount() > 0;
    for (const QString &id : neededProfileIds()) {
        const Profile *profile = profileById(id);
        if (!profile || profile->items.isEmpty())
            everyNeededHasItems = false;
    }
    if (m_wantSignage && !m_signage && !m_rendering && everyNeededHasItems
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
                QString name, model, control, renderingControl;
                if (parseDescription(body, &name, &model, &control, &renderingControl)) {
                    const QString descUrl = "http://" + host + ":9197/dmr";
                    bool known = false;
                    for (const Tv &tv : m_scanResults)
                        known = known || tv.descriptionUrl == descUrl;
                    if (!known) {
                        Tv tv;
                        tv.name = name;
                        tv.model = model;
                        tv.descriptionUrl = descUrl;
                        tv.controlUrl = QUrl(descUrl).resolved(QUrl(control)).toString();
                        tv.renderingControlUrl = renderingControl.isEmpty()
                                                      ? QString()
                                                      : QUrl(descUrl).resolved(QUrl(renderingControl)).toString();
                        tv.chosen = true;
                        applySavedVolume(tv);
                        m_scanResults.append(tv);
                    }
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
    queueRender({currentProfileId()});
}

void Backend::renderAll() {
    QStringList ids;
    for (const Profile &profile : m_profiles) {
        if (!profile.items.isEmpty())
            ids.append(profile.id);
    }
    queueRender(ids);
}

bool Backend::queueRender(const QStringList &profileIds) {
    // Deliberately no m_signage guard: the watch folder's autonomous refresh
    // re-renders while signage is playing and replays the new loop. The
    // clock refresh has its own entry point (startClockRefresh) and never
    // comes through here.
    if (m_rendering)
        return false;
    QStringList ids;
    for (const QString &id : profileIds) {
        Profile *profile = profileById(id);
        if (profile && profile->id == id && !ids.contains(id))
            ids.append(id);
    }
    if (ids.isEmpty()) {
        setState(State::Error, -5);
        emit renderFinished(false);
        return false;
    }
    for (const QString &id : ids) {
        const Profile *profile = profileById(id);
        if (profile->items.isEmpty()) {
            setState(State::Error, -5);
            emit renderFinished(false);
            return false;
        }
        // A split layout needs a main sequence to hang its strip on: a
        // playlist of only side slides has nothing to accompany.
        if (profile->splitLayout) {
            bool hasMain = false;
            for (const Item &item : profile->items)
                hasMain = hasMain || !isSideItem(item);
            if (!hasMain) {
                setState(State::Error, -5);
                emit renderFinished(false);
                return false;
            }
        }
        for (const Item &item : profile->items) {
            // A remote item's cache file exists only after its download at
            // render time, so only local files are checked here.
            if (item.kind != "text" && item.kind != "clock" && item.remoteUrl.isEmpty()
                && !QFileInfo::exists(item.path)) {
                setState(State::Error, -8, QFileInfo(item.path).fileName());
                emit renderFinished(false);
                return false;
            }
        }
        if (!profile->backgroundTrack.isEmpty() && !QFileInfo::exists(profile->backgroundTrack)) {
            setState(State::Error, -8, QFileInfo(profile->backgroundTrack).fileName());
            emit renderFinished(false);
            return false;
        }
    }
    bool hasText = false;
    for (const QString &id : ids) {
        for (const Item &item : profileById(id)->items)
            hasText = hasText || item.kind == "text" || item.kind == "clock";
    }
    if (hasText && (fontFile(true).isEmpty() || fontFile(false).isEmpty())) {
        setState(State::Error, -6);
        emit renderFinished(false);
        return false;
    }
    if (QStandardPaths::findExecutable("ffmpeg").isEmpty()
        || QStandardPaths::findExecutable("ffprobe").isEmpty()) {
        setState(State::Error, -4);
        emit renderFinished(false);
        return false;
    }
    m_renderQueue = ids;
    QStringList remoteUrls;
    for (const QString &id : ids) {
        for (const Item &item : profileById(id)->items) {
            if (!item.remoteUrl.isEmpty() && !remoteUrls.contains(item.remoteUrl))
                remoteUrls.append(item.remoteUrl);
        }
    }
    if (remoteUrls.isEmpty()) {
        startNextProfileRender();
        return true;
    }
    // Download first, render after: resolving here keeps m_rendering true
    // from this call on, so signage and watch-folder callers that check it
    // right after queueRender see the render as started.
    m_remoteQueue = remoteUrls;
    m_rendering = true;
    emit renderingChanged();
    setState(State::Rendering);
    resolveRemoteItems();
    return true;
}

void Backend::startNextProfileRender() {
    if (m_renderQueue.isEmpty())
        return;
    m_renderProfileId = m_renderQueue.takeFirst();
    Profile *profile = profileById(m_renderProfileId);
    QDir().mkpath(cacheDir());
    for (const QFileInfo &old : QDir(cacheDir()).entryInfoList({"seg-*.mp4", "split-*.mp4"}))
        QFile::remove(old.absoluteFilePath());
    m_renderMode = RenderMode::Normal;
    m_jobs.clear();
    m_segmentsBuilt = false;
    m_plannedTotal = 0;
    m_plannedDone = 0;
    m_renderProgress = 0;
    emit renderProgressChanged();
    m_ffmpegLog.clear();
    for (int i = 0; i < profile->items.size(); ++i) {
        if (profile->items.at(i).kind == "video")
            m_jobs.append(Job{probeArgs(profile->items.at(i).path), i, 0});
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
    Profile *profile = profileById(m_renderProfileId);
    if (!profile || profile->id != m_renderProfileId)
        return;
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
    for (const Item &item : profile->items) {
        if (isDynamicItem(item))
            m_pendingClockSnapshot.append(dynamicItemLines(item, buildNow, locale).join('\n'));
    }
    // Split layout: mains keep the timeline at two thirds of the width,
    // each composited with its paired side item into a full-frame segment,
    // so the join below is the full-frame one. Side items never enter the
    // timeline alone; with the layout off they are ordinary items, as before.
    const bool split = profile->splitLayout;
    const int mainW = split ? splitMainWidth(w) : w;
    const int sideW = split ? splitSideWidth(w) : 0;
    QList<int> sideIndexes;
    for (int i = 0; i < profile->items.size(); ++i) {
        if (split && isSideItem(profile->items.at(i)))
            sideIndexes.append(i);
    }
    bool reusedSegment = false;
    QStringList segments;
    QVector<double> durations;
    int mainIndex = 0;
    for (int i = 0; i < profile->items.size(); ++i) {
        const Item &item = profile->items.at(i);
        if (split && isSideItem(item))
            continue;
        const QString segment = cacheDir() + (split ? QStringLiteral("/split-main-%1.mp4").arg(mainIndex)
                                                    : QStringLiteral("/seg-%1.mp4").arg(i));
        const double effective = itemEffectiveDuration(item);
        m_plannedTotal += effective;
        const bool dynamic = isDynamicItem(item);
        // A clock refresh re-encodes only what time changed; the other
        // segments from the last full render still match this playlist
        // (a manual render is what rebuilds them after an edit). The
        // resolution must still be theirs: the concat copy cannot mix
        // sizes. Split pairs never reuse: a pair rebuilds whole.
        if (!split && m_renderMode == RenderMode::ClockRefresh && !dynamic && m_segmentsHeight == h
            && QFileInfo::exists(segment)) {
            segments.append(segment);
            m_plannedDone += effective;
            durations.append(effective);
            reusedSegment = true;
            continue;
        }
        const QString stem =
            split ? QStringLiteral("split-%1-main").arg(mainIndex) : QStringLiteral("slide-%1").arg(i);
        const QStringList args = segmentArgsForItem(profile, item, segment, item.duration, split ? mainW : w, h,
                                                    stem, buildNow, locale);
        durations.append(effective);
        m_jobs.append(Job{args, i, effective});
        if (!split) {
            segments.append(segment);
            continue;
        }
        // The strip for this pair, generated a touch longer than the main
        // and trimmed to it by the composite, so it lasts exactly as long.
        const int sidePos = splitSideItemIndex(mainIndex, sideIndexes.size());
        const QString sideSegment = cacheDir() + QStringLiteral("/split-side-%1.mp4").arg(mainIndex);
        const int sideDuration = qMax(1, static_cast<int>(std::ceil(effective)));
        const QStringList sideArgs =
            sidePos < 0
                ? sideBlankSegmentArgs(sideSegment, sideDuration, sideW, h)
                : segmentArgsForItem(profile, profile->items.at(sideIndexes.at(sidePos)), sideSegment, sideDuration,
                                     sideW, h, QStringLiteral("split-%1-side").arg(mainIndex), buildNow, locale);
        m_jobs.append(Job{sideArgs, -1, 0});
        const QString composite = cacheDir() + QStringLiteral("/split-%1.mp4").arg(mainIndex);
        segments.append(composite);
        m_jobs.append(Job{splitCompositeArgs(segment, sideSegment, composite, effective, mainW, sideW, h), -1, 0});
        ++mainIndex;
    }
    if (!reusedSegment)
        m_segmentsHeight = h;
    // A refresh joins straight into the staged file; a normal render
    // goes to the tmp file finishRender renames over the profile's loop.
    // With a background track the join lands in an intermediate file and
    // one more job mixes the track over it; without one the join is the
    // last job, exactly as before.
    const QString out = m_renderMode == RenderMode::ClockRefresh
                            ? cacheDir() + "/loop-next.mp4"
                            : outputPath(m_renderProfileId) + ".tmp.mp4";
    const double loopDuration = plannedLoopDuration(durations, profile->fadeSeconds);
    const bool hasTrack = !profile->backgroundTrack.isEmpty();
    const QString joined = hasTrack ? cacheDir() + (m_renderMode == RenderMode::ClockRefresh
                                                        ? "/joined-next.mp4"
                                                        : "/joined.mp4")
                                    : out;
    if (effectiveFadeSeconds(durations, profile->fadeSeconds) > 0) {
        // Fading re-encodes the joined loop instead of copying it, which is
        // the slow step; giving it the loop's own duration as its span keeps
        // the progress bar moving through it rather than sitting at 100%.
        m_plannedTotal += loopDuration;
        m_jobs.append(Job{xfadeJoinArgs(segments, durations, profile->fadeSeconds, joined, w, h), -1, loopDuration});
    } else {
        const QString listFile = cacheDir() + "/concat.txt";
        QFile listHandle(listFile);
        if (listHandle.open(QIODevice::WriteOnly))
            listHandle.write(concatListText(segments).toUtf8());
        m_jobs.append(Job{{"-y", "-f", "concat", "-safe", "0", "-i", listFile, "-c", "copy",
                           "-movflags", "+faststart", joined},
                          -1, 0});
    }
    if (hasTrack) {
        m_plannedTotal += loopDuration;
        m_jobs.append(
            Job{backgroundMixArgs(joined, profile->backgroundTrack, loopDuration, out), -1, loopDuration});
    }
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
        Profile *profile = profileById(m_renderProfileId);
        if (!profile || job.itemIndex >= profile->items.size()) {
            finishRender(false);
            return;
        }
        Item &item = profile->items[job.itemIndex];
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

void Backend::finishRender(bool ok, int errorCode, const QString &errorArg) {
    if (m_process->state() != QProcess::NotRunning)
        m_process->kill();
    const QString finishedProfileId = m_renderProfileId;
    if (m_renderMode == RenderMode::ClockRefresh) {
        // The staged loop waits beside the playing one; signage state and
        // status stay untouched, and a failed refresh never disturbs what
        // is on the TVs (and is not retried this session).
        m_rendering = false;
        emit renderingChanged();
        if (ok && QFileInfo::exists(cacheDir() + "/loop-next.mp4")) {
            m_pendingClockRefresh = true;
            m_pendingClockProfileId = finishedProfileId;
            m_clockSnapshots[finishedProfileId] = m_pendingClockSnapshot;
            m_clockRenderedAts[finishedProfileId] = m_pendingClockRenderedAt;
        } else if (!m_clockRefreshFailedProfiles.contains(finishedProfileId)) {
            m_clockRefreshFailedProfiles.append(finishedProfileId);
        }
        m_renderProfileId.clear();
        emit renderFinished(ok);
        scheduleClockTimer();
        return;
    }
    if (ok) {
        const QString destination = outputPath(finishedProfileId);
        const QString tmpOut = destination + ".tmp.mp4";
        QFile::remove(destination);
        QFile::rename(tmpOut, destination);
        if (Profile *profile = profileById(finishedProfileId))
            profile->dirty = false;
        // A fresh render is a different video at the same URL, so the
        // position saved against the old file no longer applies to it.
        SavedPosition &saved = m_positions[finishedProfileId];
        if (saved.has) {
            saved.has = false;
            saved.sec = 0;
            savePositions();
        }
        // This profile's loop on disk now shows these clock lines; a
        // failed refresh before it no longer blocks the next one.
        m_clockSnapshots[finishedProfileId] = m_pendingClockSnapshot;
        m_clockRenderedAts[finishedProfileId] = m_pendingClockRenderedAt;
        m_clockRefreshFailedProfiles.removeAll(finishedProfileId);
        m_renderProfileId.clear();
        if (!m_renderQueue.isEmpty()) {
            // The next profile renders on the same progress bar; nobody
            // waiting on renderFinished hears about this one yet.
            startNextProfileRender();
            return;
        }
        m_rendering = false;
        emit renderingChanged();
        m_renderProgress = 1;
        emit renderProgressChanged();
        setState(State::Rendered);
    } else {
        m_renderQueue.clear();
        m_renderProfileId.clear();
        m_rendering = false;
        emit renderingChanged();
        const bool signageWasPending = m_signageAfterRender;
        m_signageAfterRender = false;
        m_watchRefreshAfterRender = false;
        setState(State::Error, errorCode, errorArg);
        refreshPreview();
        emit renderFinished(false);
        if (signageWasPending)
            emit signageFinished(false);
        schedulePendingWatchSync();
        return;
    }
    refreshPreview();
    emit renderFinished(true);
    if (m_signageAfterRender) {
        m_signageAfterRender = false;
        beginSignage();
    } else if (m_watchRefreshAfterRender) {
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
    // No playlist-wide empty check here any more: every profile a chosen
    // TV points at must have items, which the per-profile check below
    // enforces with the same -5 error.
    if (chosenCount() == 0) {
        setState(State::Error, -7);
        emit signageFinished(false);
        return;
    }
    m_clockRefreshFailedProfiles.clear();
    if (m_pendingClockRefresh)
        promotePendingLoop(m_pendingClockProfileId);
    // Signage is per profile now: every profile a chosen TV points at
    // needs items, and every stale one renders first — in queue order,
    // so the TVs come up together with their own loops. A loop rendered
    // earlier shows an earlier time, so a profile whose clock lines are
    // due a refresh counts as stale too: render fresh rather than serve
    // the stale file.
    const QStringList needed = neededProfileIds();
    for (const QString &id : needed) {
        if (profileById(id)->items.isEmpty()) {
            setState(State::Error, -5);
            emit signageFinished(false);
            return;
        }
    }
    QStringList stale;
    const QDateTime now = QDateTime::currentDateTime();
    for (const QString &id : needed) {
        const Profile *profile = profileById(id);
        if (profile->dirty || !QFileInfo::exists(outputPath(id)) || clockDueNow(id, now))
            stale.append(id);
    }
    if (!stale.isEmpty()) {
        m_signageAfterRender = true;
        if (!queueRender(stale)) {
            m_signageAfterRender = false;
            emit signageFinished(false);
        }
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
    m_lastCastError = 0;
    const QStringList needed = neededProfileIds();
    if (needed.isEmpty()) {
        m_startingSignage = false;
        setState(State::Error, -7);
        emit signageFinished(false);
        return;
    }
    m_signageOffsets.clear();
    m_signageInners.clear();
    // Routes for profiles nobody needs anymore come off the server; the
    // needed ones are overwritten by serveFile() below. Sessions already
    // streaming keep their files, so a watch-folder refresh never cuts
    // a playing TV off before its recast.
    for (const Profile &profile : m_profiles) {
        if (!needed.contains(profile.id))
            m_server->removeRoute(routeForProfile(profile.id));
    }
    auto failServing = [this] {
        m_startingSignage = false;
        m_signage = false;
        emit signageChanged();
        setState(State::Error, 0);
        emit signageFinished(false);
        schedulePendingWatchSync();
    };
    // Samsung's player refuses Seek (error 701 in every state), so a
    // resume is served, not sought: each profile's loop file is rotated
    // to start at its own saved position and played from its top, which
    // is that position. Profiles without a resume serve their loop as
    // rendered. Rotation runs per profile in parallel; casting starts
    // only when every needed profile has a route on the server.
    auto pending = std::make_shared<int>(0);
    for (const QString &id : needed) {
        const double resume = savedResumeSec(id);
        m_signageOffsets.insert(id, resume > 3 ? resume : 0);
        const QString route = routeForProfile(id);
        const QString file = outputPath(id);
        if (resume <= 3) {
            if (!m_server->serveFile(route, file, lanIpv4())) {
                failServing();
                return;
            }
            continue;
        }
        ++*pending;
        QDir().mkpath(cacheDir());
        const QString rotated = cacheDir() + QStringLiteral("/rotated-%1.mp4").arg(id);
        auto *process = new QProcess(this);
        connect(process, &QProcess::finished, this,
                [this, process, rotated, id, route, file, pending, needed, failServing](int code,
                                                                                         QProcess::ExitStatus status) {
                    process->deleteLater();
                    if (!m_startingSignage)
                        return;
                    const QString served =
                        code == 0 && status == QProcess::NormalExit && QFileInfo::exists(rotated) ? rotated : file;
                    if (!m_server->serveFile(route, served, lanIpv4())) {
                        failServing();
                        return;
                    }
                    if (--*pending == 0)
                        startCasting(needed);
                });
        process->setProgram(QStandardPaths::findExecutable("ffmpeg"));
        process->setArguments(rotationArgs(file, rotated, resume));
        process->start();
        if (!process->waitForStarted(5000)) {
            process->disconnect();
            delete process;
            if (!m_server->serveFile(route, file, lanIpv4())) {
                failServing();
                return;
            }
            if (--*pending == 0)
                startCasting(needed);
        }
    }
    if (*pending == 0)
        startCasting(needed);
}

void Backend::startCasting(const QStringList &profileIds) {
    if (!m_startingSignage)
        return;
    QStringList urls;
    for (const QString &id : profileIds)
        urls.append(profileServerUrl(id));
    if (profileIds.isEmpty() || urls.contains(QString())) {
        m_startingSignage = false;
        m_signage = false;
        emit signageChanged();
        m_server->stop();
        m_serverUrl.clear();
        emit serverChanged();
        setState(State::Error, 0);
        emit signageFinished(false);
        schedulePendingWatchSync();
        return;
    }
    m_serverUrl = urls.join(QStringLiteral(", "));
    emit serverChanged();
    setState(State::Working);
    auto pending = std::make_shared<int>(profileIds.size());
    for (const QString &id : profileIds) {
        const QUrl url(m_server->urlForRoute(routeForProfile(id)));
        probeMime(url, [this, id, url, pending](const QString &mime, const QString &features) {
            if (!m_startingSignage)
                return;
            // Remembered per profile: a promoted clock refresh rebuilds
            // this profile's inner from its own probed MIME/features.
            m_signageMimes[id] = mime;
            m_signageFeatures[id] = features;
            m_signageInners.insert(id, setUriInner(url, didlMetadata("Loop", url, mime, features)));
            if (--*pending == 0) {
                m_startQueue.clear();
                for (int i = 0; i < m_tvs.size(); ++i) {
                    if (m_tvs.at(i).chosen)
                        m_startQueue.append(i);
                }
                m_startedCount = 0;
                startNextTv();
            }
        });
    }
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
                     [this, index](bool ok, const QString &name, const QString &model, const QString &control,
                                   const QString &renderingControl) {
                         if (ok && index < m_tvs.size()) {
                             m_tvs[index].name = name;
                             m_tvs[index].model = model;
                             m_tvs[index].controlUrl = control;
                             m_tvs[index].renderingControlUrl = renderingControl;
                             rebuildTvsCache();
                             castToTv(index);
                             return;
                         }
                         startNextTv();
                     });
}

void Backend::castToTv(int tvIndex) {
    const QString controlUrl = m_tvs.value(tvIndex).controlUrl;
    const QString profileId = resolvedProfileId(m_tvs.value(tvIndex));
    const QString inner = m_signageInners.value(profileId);
    if (inner.isEmpty()) {
        startNextTv();
        return;
    }
    auto play = [this, tvIndex, controlUrl, profileId, inner] {
        setAndPlay(controlUrl, inner, [this, tvIndex, controlUrl, profileId](bool ok, int errorCode) {
            if (ok) {
                m_active.append(ActiveTv{tvIndex, controlUrl, profileId, 0});
                ++m_startedCount;
            } else if (errorCode != 0) {
                m_lastCastError = errorCode;
            }
            startNextTv();
        });
    };
    // Connecting restores this TV's saved volume and mute before the loop
    // starts, so loudness is the one chosen for this TV and not whatever
    // the last person left it at. A TV with no saved volume keeps its own.
    const Tv tv = m_tvs.value(tvIndex);
    if (m_tvVolumes.value(tv.descriptionUrl).has)
        applyTvVolume(tv, play);
    else
        play();
}

void Backend::setAndPlay(const QString &controlUrl, const QString &signageInner,
                         const std::function<void(bool, int)> &done) {
    soapCall(controlUrl, "SetAVTransportURI", signageInner,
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
                                  [this, tv, finishOne](bool posOk, const QByteArray &posBody, int) {
                                      if (posOk) {
                                          // Positions are saved against each profile's own
                                          // rendered timeline, whatever file is being served
                                          // this session (a rotated resume starts at that
                                          // profile's offset).
                                          const double rotatedSec = relTimeToSeconds(tagText(posBody, "RelTime"));
                                          const double duration = relTimeToSeconds(tagText(posBody, "TrackDuration"));
                                          if (rotatedSec > 0 && duration > 0) {
                                              const double offset = m_signageOffsets.value(tv.profileId, 0);
                                              const double original = std::fmod(offset + rotatedSec, duration);
                                              SavedPosition &saved = m_positions[tv.profileId];
                                              if (!saved.has || qAbs(saved.sec - original) >= 4) {
                                                  const QFileInfo output(outputPath(tv.profileId));
                                                  saved.sec = original;
                                                  saved.duration = duration;
                                                  saved.size = output.size();
                                                  saved.mtime = output.lastModified().toSecsSinceEpoch();
                                                  saved.has = true;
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
                         // for this TV's profile takes over: the TV has
                         // stopped asking for the old file, so swapping it
                         // now costs no extra flicker. The promote rebuilds
                         // this profile's inner under a versioned URL.
                         promotePendingLoop(tv.profileId);
                         setAndPlay(tv.controlUrl, m_signageInners.value(tv.profileId),
                                  [this, tv, finishOne](bool played, int) {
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
    if (forgetPosition) {
        // A deliberate stop restarts from the top next time; only a
        // failure (this process dying, the TV dropping) keeps the saved
        // position. Every profile that was showing forgets its position
        // — the profiles on the active TVs plus any profile with a
        // session offset — so each restarts at its own top independently.
        QStringList stoppedProfiles;
        for (const ActiveTv &tv : active) {
            if (!stoppedProfiles.contains(tv.profileId))
                stoppedProfiles.append(tv.profileId);
        }
        for (const QString &id : m_signageOffsets.keys()) {
            if (!stoppedProfiles.contains(id))
                stoppedProfiles.append(id);
        }
        bool cleared = false;
        for (const QString &id : stoppedProfiles) {
            SavedPosition &saved = m_positions[id];
            if (saved.has) {
                saved.has = false;
                saved.sec = 0;
                cleared = true;
            }
        }
        if (cleared)
            savePositions();
    }
    // Rebuilt from the saved positions by the next beginSignage(), so
    // neither a deliberate stop nor a schedule end leaves stale inners
    // or offsets behind for a later replay to reuse.
    m_signageOffsets.clear();
    m_signageInners.clear();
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
