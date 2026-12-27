#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QLocale>
#include <QMap>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantList>
#include <QVector>
#include <functional>

class FilePicker;
class LoopServer;
class QFileSystemWatcher;
class QNetworkAccessManager;
class QNetworkReply;
class QProcess;
class QUdpSocket;
class QTimer;

// Loop's one job: turn a playlist of photos, videos, and text slides into a
// single looping MP4 (rendered with ffmpeg) and play it, on loop, on the
// DLNA TVs on this network — the Beam cast, pointed at signage.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList items READ items NOTIFY itemsChanged)
    Q_PROPERTY(QVariantList tvs READ tvs NOTIFY tvsChanged)
    Q_PROPERTY(int chosenCount READ chosenCount NOTIFY tvsChanged)
    Q_PROPERTY(bool scanning READ scanning NOTIFY scanningChanged)
    Q_PROPERTY(bool rendering READ rendering NOTIFY renderingChanged)
    Q_PROPERTY(double renderProgress READ renderProgress NOTIFY renderProgressChanged)
    Q_PROPERTY(bool signageActive READ signageActive NOTIFY signageChanged)
    Q_PROPERTY(QString serverUrl READ serverUrl NOTIFY serverChanged)
    Q_PROPERTY(bool previewAvailable READ previewAvailable NOTIFY previewChanged)
    Q_PROPERTY(QUrl previewUrl READ previewUrl NOTIFY previewChanged)
    Q_PROPERTY(int resolutionHeight READ resolutionHeight WRITE setResolutionHeight NOTIFY resolutionChanged)
    Q_PROPERTY(double fadeSeconds READ fadeSeconds WRITE setFadeSeconds NOTIFY settingsChanged)
    Q_PROPERTY(bool kenBurns READ kenBurns WRITE setKenBurns NOTIFY settingsChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusChanged)
    Q_PROPERTY(QString watchFolder READ watchFolder NOTIFY watchFolderChanged)
    Q_PROPERTY(bool watchFolderEnabled READ watchFolderEnabled WRITE setWatchFolderEnabled NOTIFY watchFolderChanged)
    Q_PROPERTY(QString watchStatusText READ watchStatusText NOTIFY watchFolderChanged)
    Q_PROPERTY(bool watchFolderProblem READ watchFolderProblem NOTIFY watchFolderChanged)
    Q_PROPERTY(bool scheduleEnabled READ scheduleEnabled WRITE setScheduleEnabled NOTIFY scheduleChanged)
    Q_PROPERTY(int scheduleStartHour READ scheduleStartHour WRITE setScheduleStartHour NOTIFY scheduleChanged)
    Q_PROPERTY(int scheduleStartMinute READ scheduleStartMinute WRITE setScheduleStartMinute NOTIFY scheduleChanged)
    Q_PROPERTY(int scheduleEndHour READ scheduleEndHour WRITE setScheduleEndHour NOTIFY scheduleChanged)
    Q_PROPERTY(int scheduleEndMinute READ scheduleEndMinute WRITE setScheduleEndMinute NOTIFY scheduleChanged)
    Q_PROPERTY(QVariantList scheduleDays READ scheduleDays NOTIFY scheduleChanged)
    Q_PROPERTY(bool scheduleActiveNow READ scheduleActiveNow NOTIFY scheduleChanged)
    Q_PROPERTY(bool signageWanted READ signageWanted NOTIFY scheduleChanged)
    Q_PROPERTY(bool waitingForSchedule READ waitingForSchedule NOTIFY scheduleChanged)

public:
    explicit Backend(FilePicker *picker = nullptr, const QString &appDataDir = {}, QObject *parent = nullptr);

    void start();
    void loadPlaylist();
    void retranslate() {
        refreshStatus();
        checkClockRefresh();
        refreshWatchStatus();
    }

    QVariantList items() const { return m_itemsCache; }
    QVariantList tvs() const { return m_tvsCache; }
    int chosenCount() const;
    bool scanning() const { return m_scanning; }
    bool rendering() const { return m_rendering; }
    double renderProgress() const { return m_renderProgress; }
    bool signageActive() const { return m_signage; }
    QString serverUrl() const { return m_serverUrl; }
    bool previewAvailable() const { return m_previewAvailable; }
    QUrl previewUrl() const;
    int resolutionHeight() const { return m_resolutionHeight; }
    Q_INVOKABLE void setResolutionHeight(int height);
    double fadeSeconds() const { return m_fadeSeconds; }
    void setFadeSeconds(double seconds);
    bool kenBurns() const { return m_kenBurns; }
    void setKenBurns(bool enabled);
    QString statusText() const { return m_statusText; }
    QString watchFolder() const { return m_watchFolder; }
    bool watchFolderEnabled() const { return m_watchFolderEnabled; }
    Q_INVOKABLE void setWatchFolderEnabled(bool enabled);
    QString watchStatusText() const { return m_watchStatusText; }
    bool watchFolderProblem() const { return m_watchProblem; }
    bool signageWanted() const { return m_wantSignage; }
    void setSignageWanted(bool wanted);
    bool waitingForSchedule() const { return m_state == State::Waiting; }
    bool scheduleEnabled() const { return m_schedule.enabled; }
    void setScheduleEnabled(bool enabled);
    int scheduleStartHour() const { return m_schedule.startMin / 60; }
    void setScheduleStartHour(int hour);
    int scheduleStartMinute() const { return m_schedule.startMin % 60; }
    void setScheduleStartMinute(int minute);
    int scheduleEndHour() const { return m_schedule.endMin / 60; }
    void setScheduleEndHour(int hour);
    int scheduleEndMinute() const { return m_schedule.endMin % 60; }
    void setScheduleEndMinute(int minute);
    QVariantList scheduleDays() const;
    bool scheduleActiveNow() const { return m_scheduleActiveNow; }

    void setTvDescriptionUrl(const QString &url);
    QString renderedPath() const { return outputPath(); }
    double resumePosition() const { return m_savedSec; }
    bool pendingClockRefresh() const { return m_pendingClockRefresh; }
    Q_INVOKABLE void pollNow() { pollSignage(); }
    // Starts a background clock refresh when the lines a clock slide (or a
    // text slide using {time}/{date}/{weekday}) would show now differ from
    // the ones baked into the playing loop. The poll timer and the aligned
    // clock timer call this; tests call it directly.
    Q_INVOKABLE void checkClockRefresh();
    void rendererState(const QUrl &descriptionUrl, const std::function<void(const QString &)> &done);
    void stopRenderer(const QUrl &descriptionUrl, const std::function<void(bool)> &done);
    void fetchDescription(const QUrl &url,
                          const std::function<void(bool, const QString &, const QString &, const QString &)> &done);

    Q_INVOKABLE void addMedia();
    Q_INVOKABLE void addTextSlide(const QString &title, const QString &text, int duration);
    // refreshSec 0 means "whenever the formatted lines change" (see
    // secondsUntilClockChange); a positive value is a minimum spacing.
    Q_INVOKABLE void addClockSlide(const QString &timeFormat, const QString &dateFormat, int duration,
                                   int refreshSec);
    Q_INVOKABLE void removeItem(int index);
    Q_INVOKABLE void moveItem(int index, int delta);
    Q_INVOKABLE void setItemDuration(int index, int seconds);
    Q_INVOKABLE void setItemKenBurns(int index, bool enabled);
    Q_INVOKABLE void setItemKenBurnsDirection(int index, const QString &direction);
    Q_INVOKABLE void cycleItemKenBurnsDirection(int index);
    Q_INVOKABLE void scan();
    Q_INVOKABLE void setTvChosen(int index, bool chosen);
    Q_INVOKABLE void render();
    Q_INVOKABLE void startSignage();
    Q_INVOKABLE void stopSignage();
    Q_INVOKABLE void setMonitoring(bool active);
    Q_INVOKABLE void chooseWatchFolder();
    Q_INVOKABLE void setWatchFolder(const QString &path);
    Q_INVOKABLE void setScheduleDay(int index, bool enabled);
    Q_INVOKABLE void evaluateSchedule();

    // The weekly showing window, Monday first. Start after end means the
    // window runs overnight into the next day; equal start and end means
    // the whole of each listed day.
    struct Schedule {
        bool enabled = false;
        int startMin = 8 * 60;
        int endMin = 18 * 60;
        bool days[7] = {true, true, true, true, true, false, false};
    };
    static bool isWithinSchedule(const Schedule &schedule, const QDateTime &when);

    // The user systemd service, as pure text and file work: the CLI passes
    // the real config directory and systemctl, tests pass their own.
    struct ServiceInfo {
        bool installed = false;
        bool enabled = false;
        bool active = false;
        QString unitPath;
    };
    static QString serviceUnitContents(const QString &executablePath);
    static QString serviceUnitPath(const QString &configHome);
    static bool installServiceUnit(const QString &configHome, const QString &executablePath,
                                   const QString &systemctl, QString *error = nullptr);
    static bool uninstallServiceUnit(const QString &configHome, const QString &systemctl,
                                     QString *error = nullptr);
    static ServiceInfo serviceStatus(const QString &configHome, const QString &systemctl);

    // Pure helpers, tested without any device or running ffmpeg.
    static QString kindForPath(const QString &path);

    // The file-to-item mapping of the watch folder, without a filesystem: a
    // folder-owned item whose file is gone leaves, a supported file that is
    // not in the playlist yet joins at the end, and a file that is already
    // in the playlist by hand is adopted, so its later removal leaves too.
    struct WatchRef {
        QString path;
        bool fromWatch = false;
    };
    struct WatchPlan {
        QStringList removePaths;
        QStringList addPaths;
        QStringList adoptPaths;
    };
    static QStringList supportedWatchPaths(const QStringList &paths);
    static WatchPlan watchPlan(const QVector<WatchRef> &current, const QStringList &presentPaths);
    static QStringList probeArgs(const QString &path);
    static QStringList imageSegmentArgs(const QString &path, const QString &out, int duration, int w, int h);
    static QStringList imageSegmentArgs(const QString &path, const QString &out, int duration, int w, int h,
                                        bool kenBurns, const QString &kenBurnsDirection);
    static QString kenBurnsFilter(int w, int h, int durationSeconds, const QString &direction);
    static QStringList xfadeJoinArgs(const QStringList &segments, const QVector<double> &durations,
                                     double fadeSeconds, const QString &out, int w, int h);
    static double effectiveFadeSeconds(const QVector<double> &durations, double fadeSeconds);
    static double plannedLoopDuration(const QVector<double> &durations, double fadeSeconds);
    static QStringList videoSegmentArgs(const QString &path, const QString &out, int durationCap, int w, int h,
                                        bool hasAudio);
    static QStringList textSegmentArgs(const QString &out, const QString &titleFile, const QString &bodyFile,
                                       const QString &boldFont, const QString &regularFont, int duration, int w,
                                       int h);
    static QString concatListText(const QStringList &segments);
    static QStringList rotationArgs(const QString &loopPath, const QString &outPath, double offsetSec);
    static QString fontFile(bool bold);
    static QString mimeForUrl(const QUrl &url);
    static QString protocolInfoFor(const QUrl &url, const QString &mimeOverride = {},
                                   const QString &features = "*");
    static QString didlMetadata(const QString &title, const QUrl &url, const QString &mimeOverride = {},
                                const QString &features = "*");
    static QByteArray soapEnvelope(const QString &action, const QString &inner);
    static QString setUriInner(const QUrl &url, const QString &metadata);
    static bool parseDescription(const QByteArray &xml, QString *name, QString *model, QString *control);
    static QString transportStateFromXml(const QByteArray &xml);
    static double relTimeToSeconds(const QString &relTime);
    static QString secondsToRelTime(double seconds);
    static int upnpErrorCode(const QByteArray &xml);
    static QString lanIpv4();
    // Pure clock helpers, tested without any device or running ffmpeg. The
    // locale is passed in so weekday and month names follow the Omarchy
    // language at render time (QLocale() is that locale in the app).
    static QString formatClockLine(const QString &format, const QDateTime &when, const QLocale &locale);
    // The two lines a clock slide draws: first the time (or the date, when
    // no time format is set), then the date. Both formats empty means the
    // default time format HH:mm.
    static QStringList clockSlideLines(const QString &timeFormat, const QString &dateFormat,
                                       const QDateTime &when, const QLocale &locale);
    static QString expandClockPlaceholders(const QString &text, const QDateTime &when, const QLocale &locale);
    static bool containsClockPlaceholder(const QString &text);
    // True when what the clock would show has changed and the configured
    // minimum spacing (intervalSec, 0 = whenever it changes) has elapsed.
    static bool clockRefreshDue(const QStringList &rendered, const QStringList &current,
                                const QDateTime &renderedAt, const QDateTime &now, int intervalSec);
    // Seconds from now until the lines for these formats next change, or
    // -1 when they never do (empty formats, or only quoted literals).
    static int secondsUntilClockChange(const QString &timeFormat, const QString &dateFormat,
                                       const QDateTime &now);

signals:
    void itemsChanged();
    void tvsChanged();
    void scanningChanged();
    void renderingChanged();
    void renderProgressChanged();
    void signageChanged();
    void serverChanged();
    void previewChanged();
    void resolutionChanged();
    void settingsChanged();
    void statusChanged();
    void watchFolderChanged();
    void scheduleChanged();
    void scanFinished();
    void renderFinished(bool ok);
    void signageFinished(bool ok);

private:
    struct Item {
        QString kind; // image, video, text, clock
        QString path; // empty for text and clock
        QString title;
        QString text;
        QString timeFormat; // clock only: Qt format for the big line
        QString dateFormat; // clock only: Qt format for the small line
        int refreshSec = 0; // clock and {…} text slides: 0 = on every change
        int duration = 8; // seconds; 0 = whole video
        double probed = 0;
        bool hasAudio = false;
        bool kenBurns = true; // images only: this photo drifts when the playlist allows it
        QString kenBurnsDirection = "in"; // in, out, left, or right
        bool fromWatch = false; // the watch folder owns this item: its removal leaves the playlist
    };
    struct Tv {
        QString name;
        QString model;
        QString descriptionUrl;
        QString controlUrl;
        bool chosen = false;
    };
    struct Job {
        QStringList args;
        int itemIndex = -1;
        double span = 0; // planned seconds this job covers, for progress
    };
    struct ActiveTv {
        int tvIndex = -1;
        QString controlUrl;
        int failures = 0;
    };
    enum class State { Idle, Scanning, Ready, Working, Rendering, Rendered, Signage, Waiting, Stopped, Error };
    // A clock refresh renders to a staged file beside the loop instead of
    // over it, so the TV keeps playing the old loop undisturbed; the staged
    // file takes over at the next natural loop replay.
    enum class RenderMode { Normal, ClockRefresh };
    using ReplyCallback = std::function<void(bool, const QByteArray &, int)>;

    void setState(State state, int errorCode = 0, const QString &errorArg = {});
    void refreshStatus();
    void refreshPreview();
    void rebuildItemsCache();
    void rebuildTvsCache();
    void savePlaylist();
    QString appDir() const;
    QString outputPath() const;
    QString cacheDir() const;
    void soapCall(const QString &controlUrl, const QString &action, const QString &inner, ReplyCallback callback);
    void httpGet(const QUrl &url, ReplyCallback callback);
    void probeMime(const QUrl &url, const std::function<void(const QString &, const QString &)> &done);
    void finishScan();
    void probeHosts();
    void addMediaUrls(const QList<QUrl> &urls);
    void buildSegments();
    void handleJobFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void setAndPlay(const QString &controlUrl, const std::function<void(bool, int)> &done);
    void loadPositions();
    void savePositions();
    double savedResumeSec();
    void startServing(const QString &filePath, double offsetSec);
    void startRender();
    void runNextJob();
    void finishRender(bool ok);
    void loadSettings();
    void saveSettings();
    bool reloadSettingsIfChanged();
    QString settingsPath() const;
    // Stops the TVs and the server without a deliberate stop's forgetting:
    // the schedule ended, so the intent and the saved position survive
    // until the next window. A deliberate external stop passes forget=true.
    void stopPlayback(bool forgetPosition = false);
    void sendStopToActive(const QVector<ActiveTv> &active);
    bool isDynamicItem(const Item &item) const;
    QString effectiveTimeFormat(const Item &item) const;
    QString effectiveDateFormat(const Item &item) const;
    QStringList dynamicItemLines(const Item &item, const QDateTime &when, const QLocale &locale) const;
    QStringList clockSnapshotLines(const QDateTime &when, const QLocale &locale) const;
    bool clockDueNow(const QDateTime &now) const;
    void startClockRefresh();
    bool promotePendingLoop();
    void scheduleClockTimer();
    double itemEffectiveDuration(const Item &item) const;
    void beginSignage();
    void startNextTv();
    void castToTv(int tvIndex);
    void playOnTv(const ActiveTv &tv);
    void pollSignage();
    void updatePollTimer();
    void refreshWatchStatus();
    void configureWatchWatcher();
    void syncWatchFolder();
    void maybeAutoRefresh(bool changed);
    void schedulePendingWatchSync();

    FilePicker *m_picker = nullptr;
    LoopServer *m_server = nullptr;
    QTimer *m_scheduleTimer = nullptr;
    Schedule m_schedule;
    bool m_scheduleActiveNow = true;
    bool m_wantSignage = false;
    qint64 m_settingsMtime = 0;
    QNetworkAccessManager *m_net = nullptr;
    QUdpSocket *m_ssdp = nullptr;
    QTimer *m_ssdpTimer = nullptr;
    QTimer *m_poll = nullptr;
    QTimer *m_clockTimer = nullptr;
    QProcess *m_process = nullptr;
    QFileSystemWatcher *m_watchWatcher = nullptr;
    QTimer *m_watchTimer = nullptr;
    QString m_watchFolder;
    bool m_watchFolderEnabled = false;
    enum class WatchState { Off, Watching, Empty, Unavailable };
    WatchState m_watchState = WatchState::Off;
    QString m_watchStatusText;
    bool m_watchProblem = false;
    // File signatures (size and mtime) from the previous scan and from the
    // last applied sync: a file still changing between two scans is still
    // being copied, so nothing is applied until it settles.
    QMap<QString, QString> m_watchSeen;
    QMap<QString, QString> m_watchApplied;
    bool m_watchSyncPending = false;
    bool m_watchRefreshAfterRender = false;
    bool m_startingSignage = false;

    QString m_appDataDir;
    QVector<Item> m_items;
    QVariantList m_itemsCache;
    QVector<Tv> m_tvs;
    QVariantList m_tvsCache;
    bool m_scanning = false;
    bool m_monitoring = true;
    QStringList m_scanQueue;
    QList<QNetworkReply *> m_scanReplies;
    int m_scanInFlight = 0;
    bool m_scanIsSsdpPhase = false;
    QStringList m_foundDescriptions;
    QVector<Tv> m_scanResults;
    bool m_segmentsBuilt = false;
    int m_segmentsHeight = 0; // resolution the cached segments were built at

    bool m_previewAvailable = false;
    bool m_rendering = false;
    RenderMode m_renderMode = RenderMode::Normal;
    double m_renderProgress = 0;
    QVector<Job> m_jobs;
    int m_jobIndex = 0;
    double m_plannedTotal = 0;
    double m_plannedDone = 0;
    QString m_ffmpegLog;
    bool m_signageAfterRender = false;

    bool m_signage = false;
    // One saved position for the signage loop (all TVs show the same loop),
    // as an offset into the rendered loop.mp4, plus that file's fingerprint
    // so a re-render invalidates it.
    double m_savedSec = 0;
    double m_savedDuration = 0;
    qint64 m_savedSize = 0;
    qint64 m_savedMtime = 0;
    bool m_hasSaved = false;
    double m_signageOffset = 0;
    QString m_serverUrl;
    QString m_signageInner;
    QString m_signageMime;
    QString m_signageFeatures;
    int m_loopRevision = 0;
    QVector<int> m_startQueue;
    QVector<ActiveTv> m_active;
    int m_startedCount = 0;
    int m_lastCastError = 0;
    bool m_polling = false;

    // What the dynamic items showed when the loop on disk was rendered, and
    // when. A clock refresh stages a new loop beside the playing one; it
    // becomes the served loop at the next replay (see promotePendingLoop).
    QStringList m_clockSnapshot;
    QDateTime m_clockRenderedAt;
    QStringList m_pendingClockSnapshot;
    QDateTime m_pendingClockRenderedAt;
    bool m_pendingClockRefresh = false;
    bool m_clockRefreshFailed = false;

    int m_resolutionHeight = 720;
    double m_fadeSeconds = 1.0; // playlist transition; 0 = hard cut, the old concat path
    bool m_kenBurns = true; // playlist-wide master switch for photo motion
    bool m_dirty = true;
    State m_state = State::Idle;
    int m_errorCode = 0;
    QString m_errorArg;
    QString m_statusText;
};
