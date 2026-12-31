#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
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
    Q_PROPERTY(bool splitLayout READ splitLayout WRITE setSplitLayout NOTIFY settingsChanged)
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
    Q_PROPERTY(QString backgroundTrack READ backgroundTrack NOTIFY settingsChanged)
    Q_PROPERTY(QVariantList profiles READ profiles NOTIFY profilesChanged)
    Q_PROPERTY(QStringList profileNames READ profileNames NOTIFY profilesChanged)
    Q_PROPERTY(QString currentProfileId READ currentProfileId NOTIFY profilesChanged)
    Q_PROPERTY(QString currentProfileName READ currentProfileName NOTIFY profilesChanged)
    Q_PROPERTY(int currentProfileIndex READ currentProfileIndex NOTIFY profilesChanged)
    // The style the next text or clock slide starts from: the last one used
    // in the profile in view, or the defaults before any slide was styled.
    Q_PROPERTY(QString lastSlideBackground READ lastSlideBackground NOTIFY slideStyleChanged)
    Q_PROPERTY(QString lastSlideTextColor READ lastSlideTextColor NOTIFY slideStyleChanged)
    Q_PROPERTY(int lastSlideScale READ lastSlideScale NOTIFY slideStyleChanged)
    Q_PROPERTY(QString lastSlideLayout READ lastSlideLayout NOTIFY slideStyleChanged)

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
    double fadeSeconds() const;
    void setFadeSeconds(double seconds);
    bool kenBurns() const;
    void setKenBurns(bool enabled);
    bool splitLayout() const;
    void setSplitLayout(bool enabled);
    QString statusText() const { return m_statusText; }
    QString watchFolder() const;
    bool watchFolderEnabled() const;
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
    QString backgroundTrack() const;

    QVariantList profiles() const { return m_profilesCache; }
    QStringList profileNames() const;
    QString currentProfileId() const { return m_currentProfileId; }
    QString currentProfileName() const;
    int currentProfileIndex() const;
    QString lastSlideBackground() const;
    QString lastSlideTextColor() const;
    int lastSlideScale() const;
    QString lastSlideLayout() const;
    Q_INVOKABLE QString addProfile(const QString &name);
    Q_INVOKABLE void renameProfile(const QString &profileId, const QString &name);
    Q_INVOKABLE void removeProfile(const QString &profileId);
    Q_INVOKABLE void setCurrentProfile(const QString &profileId);
    Q_INVOKABLE void setCurrentProfileIndex(int index);
    Q_INVOKABLE void setTvProfile(int tvIndex, const QString &profileId);

    void setTvDescriptionUrl(const QString &url);
    void addTvDescriptionUrl(const QString &url);
    QString profileIdForTv(const QString &descriptionUrl) const;
    // Reads only the saved profile names and TV assignments, for the
    // read-only CLI queries (check/status): no watch-folder sync, no
    // playlist rewrite, nothing a status command should cause.
    void loadTvProfileAssignments();
    QString renderedPath() const;
    Q_INVOKABLE QString profileOutputPath(const QString &profileId) const { return outputPath(profileId); }
    QString profileServerUrl(const QString &profileId) const;
    double resumePosition() const;
    double resumePositionFor(const QString &profileId) const;
    bool pendingClockRefresh() const { return m_pendingClockRefresh; }
    Q_INVOKABLE void pollNow() { pollSignage(); }
    // Starts a background clock refresh when the lines a clock slide (or a
    // text slide using {time}/{date}/{weekday}) would show now differ from
    // the ones baked into the playing loop. The poll timer and the aligned
    // clock timer call this; tests call it directly.
    Q_INVOKABLE void checkClockRefresh();
    void rendererState(const QUrl &descriptionUrl, const std::function<void(const QString &)> &done);
    void stopRenderer(const QUrl &descriptionUrl, const std::function<void(bool)> &done);
    void fetchDescription(
        const QUrl &url,
        const std::function<void(bool, const QString &, const QString &, const QString &, const QString &)> &done);

    Q_INVOKABLE void addMedia();
    // A playlist item by http(s) URL: downloaded into the remote cache at
    // render time, then treated as the local file it landed as.
    Q_INVOKABLE void addMediaUrl(const QString &url);
    // A slide added without a style inherits the last style used in this
    // profile (the defaults before the first styled slide); the styled
    // overloads are what the dialogs call, so what the user picked there
    // becomes the style the next slide starts from. Colors are "#rrggbb"
    // (a named color is accepted too), scale is a percentage of the usual
    // font sizes, and layout is "center" or "lower-third".
    Q_INVOKABLE void addTextSlide(const QString &title, const QString &text, int duration);
    Q_INVOKABLE void addTextSlide(const QString &title, const QString &text, int duration,
                                  const QString &slideBackground, const QString &slideTextColor,
                                  int slideScale, const QString &slideLayout);
    // refreshSec 0 means "whenever the formatted lines change" (see
    // secondsUntilClockChange); a positive value is a minimum spacing.
    Q_INVOKABLE void addClockSlide(const QString &timeFormat, const QString &dateFormat, int duration,
                                   int refreshSec);
    Q_INVOKABLE void addClockSlide(const QString &timeFormat, const QString &dateFormat, int duration,
                                   int refreshSec, const QString &slideBackground,
                                   const QString &slideTextColor, int slideScale,
                                   const QString &slideLayout);
    // Editing an existing slide in place (the dialogs' Edit), and restyling
    // one without touching its words. Style setters ignore items that are
    // not drawn as text.
    Q_INVOKABLE void setTextSlide(int index, const QString &title, const QString &text, int duration,
                                  const QString &slideBackground, const QString &slideTextColor,
                                  int slideScale, const QString &slideLayout);
    Q_INVOKABLE void setClockSlide(int index, const QString &timeFormat, const QString &dateFormat,
                                   int duration, int refreshSec, const QString &slideBackground,
                                   const QString &slideTextColor, int slideScale,
                                   const QString &slideLayout);
    Q_INVOKABLE void setItemSlideStyle(int index, const QString &slideBackground,
                                       const QString &slideTextColor, int slideScale,
                                       const QString &slideLayout);
    Q_INVOKABLE void removeItem(int index);
    Q_INVOKABLE void moveItem(int index, int delta);
    Q_INVOKABLE void setItemDuration(int index, int seconds);
    Q_INVOKABLE void setItemKenBurns(int index, bool enabled);
    // Text and clock slides only: zone "side" puts the slide in the split
    // layout's lateral strip instead of the main sequence.
    Q_INVOKABLE void setItemSide(int index, bool side);
    Q_INVOKABLE void setItemKenBurnsDirection(int index, const QString &direction);
    Q_INVOKABLE void cycleItemKenBurnsDirection(int index);
    Q_INVOKABLE void scan();
    Q_INVOKABLE void setTvChosen(int index, bool chosen);
    Q_INVOKABLE void render();
    Q_INVOKABLE void renderAll();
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
    // The profile's background audio track: an audio file mixed over the
    // whole rendered loop (empty = the videos' own sound, as before).
    Q_INVOKABLE void chooseBackgroundTrack();
    Q_INVOKABLE void setBackgroundTrack(const QString &path);
    // The current profile as a shareable package (see package.h): export
    // writes it to zipPath; import unpacks the media into destDir and
    // either appends the items to the current profile or, with replace,
    // takes the package's items and settings over. Files the package
    // names but does not carry stay in the playlist as missing items and
    // are listed in packageMissing(), never dropped silently.
    Q_INVOKABLE bool exportPackage(const QString &zipPath);
    Q_INVOKABLE bool importPackage(const QString &zipPath, const QString &destDir, bool replace);
    QStringList packageMissing() const { return m_packageMissing; }
    // Per-TV volume and mute (RenderingControl), persisted by description
    // URL and applied again whenever that TV is connected to.
    Q_INVOKABLE void setTvVolume(int index, int volume);
    Q_INVOKABLE void setTvMuted(int index, bool muted);
    Q_INVOKABLE void refreshTvVolume(int index);

    // Bounds on a render-time remote download: a slow or huge URL fails its
    // item instead of stalling the render or filling the disk.
    static constexpr qint64 kRemoteMaxBytes = 200LL * 1024 * 1024;
    static constexpr int kRemoteTimeoutMs = 15000;
    // Shrink the bounds above; exists so tests can use a tiny limit.
    void setRemoteMaxBytes(qint64 maxBytes);
    void setRemoteTimeoutMs(int timeoutMs);

    // Pure helpers, tested without any device or running ffmpeg.
    static QString kindForPath(const QString &path);
    static QString kindForUrl(const QUrl &url);
    // An http(s) URL naming a supported image or video by its path suffix.
    static bool isRemoteUrl(const QString &url);
    // The cache key of a URL: a hash of the whole URL, query included, so
    // two links to one file with different tokens cache side by side.
    static QString remoteCacheKey(const QString &url);
    // Whether a cached file still matches what the server advertises: an
    // ETag present on both sides must match, and a size the server sends
    // must match the cached file's. No signal at all is never fresh.
    static bool remoteCacheFresh(const QString &cachedEtag, qint64 cachedSize, const QString &remoteEtag,
                                 qint64 remoteSize);
    // The stable ids, loop file names, and server routes of the profiles:
    // the migrated single playlist keeps the id "default", its file name
    // loop.mp4, and its route /loop.mp4, so nothing that pointed at the
    // old loop moves; every later profile gets "profile-<n>".
    static QString nextProfileId(const QStringList &existingIds);
    static QString loopFileNameForProfile(const QString &profileId);
    static QString routeForProfile(const QString &profileId);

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
    // Split geometry and pairing, tested through the filter graphs below:
    // main takes the left two thirds (even widths, for yuv420p), side the
    // rest; the k-th main pairs with the k-th side, the last side stays
    // once they run out, and -1 means no side item at all.
    static int splitMainWidth(int w);
    static int splitSideWidth(int w);
    static int splitSideItemIndex(int mainIndex, int sideCount);
    // The side strip with no slide in it: the text slides' own dark
    // background, so the split frame still reads as framed.
    static QStringList sideBlankSegmentArgs(const QString &out, int duration, int w, int h);
    // One composite segment (hstack, main's audio), trimmed to the main
    // item's duration so the strip lasts exactly as long as its item.
    static QStringList splitCompositeArgs(const QString &mainSegment, const QString &sideSegment,
                                          const QString &out, double duration, int mainWidth, int sideWidth, int h);
    static QStringList textSegmentArgs(const QString &out, const QString &titleFile, const QString &bodyFile,
                                       const QString &boldFont, const QString &regularFont, int duration, int w,
                                       int h, const QString &slideBackground, const QString &slideTextColor,
                                       int slideScale, const QString &slideLayout, int bodyLines = 1);
    // The style values a slide carries, normalized the way a saved playlist
    // is read: an unusable color falls back, an unknown layout is centered,
    // and the size is clamped to the range the dialogs offer.
    static QString normalizedSlideColor(const QString &color, const QString &fallback);
    static QString normalizedSlideLayout(const QString &layout);
    static int normalizedSlideScale(int scalePercent);
    static QString concatListText(const QStringList &segments);
    static QStringList rotationArgs(const QString &loopPath, const QString &outPath, double offsetSec);
    // Whether a path names a supported background-track audio file. Kept
    // apart from kindForPath so an mp3 dropped in a watch folder is still
    // not a playlist item.
    static bool isAudioPath(const QString &path);
    // The fade applied at both edges of the background track so the loop
    // point never clicks or blasts: one second, halved on very short loops.
    static double backgroundFadeSeconds(double loopDuration);
    // Mix the track, looped until it covers the loop and trimmed to it,
    // over the joined loop's own audio; the video is copied through.
    static QStringList backgroundMixArgs(const QString &loopPath, const QString &trackPath, double loopDuration,
                                         const QString &out);
    static QString fontFile(bool bold);
    static QString mimeForUrl(const QUrl &url);
    static QString protocolInfoFor(const QUrl &url, const QString &mimeOverride = {},
                                   const QString &features = "*");
    static QString didlMetadata(const QString &title, const QUrl &url, const QString &mimeOverride = {},
                                const QString &features = "*");
    static QByteArray soapEnvelope(const QString &action, const QString &inner,
                                   const QString &serviceNamespace =
                                       QStringLiteral("urn:schemas-upnp-org:service:AVTransport:1"));
    static QString setUriInner(const QUrl &url, const QString &metadata);
    static bool parseDescription(const QByteArray &xml, QString *name, QString *model, QString *control,
                                 QString *renderingControl = nullptr);
    // RenderingControl volume helpers: numbers are 0..100 on the wire, and
    // mute is 1/0. volumeFromXml is -1 when the reply carries no volume.
    static int normalizedVolume(int volume);
    static QString setVolumeInner(int volume);
    static QString setMuteInner(bool muted);
    static int volumeFromXml(const QByteArray &xml);
    static bool muteFromXml(const QByteArray &xml);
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
    void profilesChanged();
    void slideStyleChanged();
    void scanFinished();
    void renderFinished(bool ok);
    void signageFinished(bool ok);

private:
    struct Item {
        QString kind; // image, video, text, clock
        QString path; // empty for text and clock; the cache file for a remote item
        QString remoteUrl; // http(s) source of a remote item; empty for local ones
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
        QString zone = "main"; // main, or side (text/clock in the split layout's strip)
        bool fromWatch = false; // the watch folder owns this item: its removal leaves the playlist
        // How a text or clock slide is drawn. The defaults are the one look
        // every slide had before styles existed: dark ground, white words,
        // usual sizes, centered.
        QString slideBackground = QStringLiteral("#14171d");
        QString slideTextColor = QStringLiteral("#ffffff");
        int slideScale = 100; // percent of the usual font sizes
        QString slideLayout = QStringLiteral("center"); // center or lower-third
    };
    // One named playlist: its items and its own render settings (transition,
    // photo motion, watch folder), dirtied by any edit to them. The rendered
    // loop sits at outputPath(id), and the saved playback position is keyed
    // by the same id, so profiles never resume into each other's loops.
    struct Profile {
        QString id;
        QString name;
        QVector<Item> items;
        double fadeSeconds = 1.0; // playlist transition; 0 = hard cut, the old concat path
        bool kenBurns = true;
        bool splitLayout = false; // false = full frame, the original render; true = main + side strip
        QString watchFolder;
        bool watchFolderEnabled = false;
        QString backgroundTrack; // audio file mixed over the loop; empty = none
        bool dirty = true; // a rendered loop.mp4 is not current for these items/settings
        // The style the next slide added to this profile starts from: the
        // last one a slide here was given (or edited to), kept with the
        // profile so a restart starts from the same identity.
        QString lastSlideBackground = QStringLiteral("#14171d");
        QString lastSlideTextColor = QStringLiteral("#ffffff");
        int lastSlideScale = 100;
        QString lastSlideLayout = QStringLiteral("center");
    };
    struct Tv {
        QString name;
        QString model;
        QString descriptionUrl;
        QString controlUrl; // AVTransport
        QString renderingControlUrl; // RenderingControl, for volume and mute
        bool chosen = false;
        QString profileId; // the profile this TV shows; empty until assigned
        int volume = -1; // last known or saved volume, 0..100; -1 = unknown
        bool muted = false;
    };
    // The volume a user asked for on one TV, keyed by its description URL
    // like the profile assignment, so a reconnect restores it.
    struct SavedVolume {
        int volume = -1;
        bool muted = false;
        bool has = false;
    };
    struct Job {
        QStringList args;
        int itemIndex = -1;
        double span = 0; // planned seconds this job covers, for progress
    };
    struct ActiveTv {
        int tvIndex = -1;
        QString controlUrl;
        QString profileId;
        int failures = 0;
    };
    struct SavedPosition {
        double sec = 0;
        double duration = 0;
        qint64 size = 0;
        qint64 mtime = 0;
        bool has = false;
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
    void rebuildProfilesCache();
    void rebuildTvsCache();
    void savePlaylist();
    QJsonObject profileToJson(const Profile &profile) const;
    Profile profileFromJson(const QJsonObject &object) const;
    QString appDir() const;
    QString outputPath() const;
    QString outputPath(const QString &profileId) const;
    QString cacheDir() const;
    Profile *currentProfile();
    const Profile *currentProfile() const;
    Profile *profileById(const QString &profileId);
    const Profile *profileById(const QString &profileId) const;
    QVector<Item> &currentItems();
    void markDirty(const QString &profileId);
    void markCurrentDirty();
    void rememberSlideStyle(const QString &slideBackground, const QString &slideTextColor, int slideScale,
                            const QString &slideLayout);
    QString uniqueProfileName(const QString &base, const QString &ignoreProfileId) const;
    QString resolvedProfileId(const Tv &tv) const;
    void applyTvProfileAssignments();
    void applySavedVolume(Tv &tv) const;
    void applySavedTvVolumes();
    // Sends the TV's saved volume and mute over RenderingControl, in that
    // order, and calls done afterwards whatever the TV answered: a TV
    // without the service must never block the cast that follows.
    void applyTvVolume(const Tv &tv, const std::function<void()> &done);
    QStringList neededProfileIds() const;
    void soapCall(const QString &controlUrl, const QString &action, const QString &inner, ReplyCallback callback,
                  const QString &service = QStringLiteral("AVTransport:1"));
    void httpGet(const QUrl &url, ReplyCallback callback);
    QString remoteCacheDir() const;
    QString remoteCachePath(const QString &url) const;
    bool appendRemoteItem(const QUrl &url);
    // Downloads every remote URL queued for the pending render, one at a
    // time; a failure aborts the render through failRemoteRender.
    void resolveRemoteItems();
    void failRemoteRender(const QString &url);
    void ensureRemoteCached(const QString &url, const std::function<void(bool)> &done);
    void downloadRemote(const QString &url, const QString &path, const QString &etag,
                        const std::function<void(bool)> &done);
    struct RemoteMeta {
        QString etag;
    };
    static RemoteMeta readRemoteMeta(const QString &cachePath);
    static void writeRemoteMeta(const QString &cachePath, const RemoteMeta &meta);
    void probeMime(const QUrl &url, const std::function<void(const QString &, const QString &)> &done);
    void finishScan();
    void probeHosts();
    void addMediaUrls(const QList<QUrl> &urls);
    void buildSegments();
    void handleJobFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void setAndPlay(const QString &controlUrl, const QString &signageInner,
                    const std::function<void(bool, int)> &done);
    void loadPositions();
    void savePositions();
    double savedResumeSec(const QString &profileId);
    bool queueRender(const QStringList &profileIds);
    void startNextProfileRender();
    void startCasting(const QStringList &profileIds);
    void startRender();
    void runNextJob();
    void finishRender(bool ok, int errorCode = -11, const QString &errorArg = {});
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
    bool isSideItem(const Item &item) const;
    QStringList segmentArgsForItem(const Profile *profile, const Item &item, const QString &out, int textDuration,
                                   int w, int h, const QString &textStem, const QDateTime &when,
                                   const QLocale &locale);
    QString effectiveTimeFormat(const Item &item) const;
    QString effectiveDateFormat(const Item &item) const;
    QStringList dynamicItemLines(const Item &item, const QDateTime &when, const QLocale &locale) const;
    QStringList clockSnapshotLines(const QString &profileId, const QDateTime &when, const QLocale &locale) const;
    bool clockDueNow(const QString &profileId, const QDateTime &now) const;
    void startClockRefresh(const QString &profileId);
    bool promotePendingLoop(const QString &profileId);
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
    QVector<Profile> m_profiles;
    QVariantList m_profilesCache;
    QString m_currentProfileId = QStringLiteral("default");
    // The TV-to-profile assignment, keyed by each TV's description URL so
    // it survives rescans and restarts of the app.
    QMap<QString, QString> m_tvProfiles;
    QMap<QString, SavedVolume> m_tvVolumes; // by description URL, like m_tvProfiles
    QStringList m_packageMissing; // media the last package import/export could not carry
    QVariantList m_itemsCache; // the current profile's items, as QML sees them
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
    QStringList m_renderQueue; // profile ids still waiting for their render
    QString m_renderProfileId; // the profile the running jobs belong to
    QStringList m_remoteQueue; // remote URLs still to resolve before that render
    qint64 m_remoteMaxBytes = kRemoteMaxBytes;
    int m_remoteTimeoutMs = kRemoteTimeoutMs;

    bool m_signage = false;
    // One saved position per profile: an offset into that profile's
    // rendered loop, plus the file's fingerprint so a re-render of that
    // profile invalidates only its own position.
    QMap<QString, SavedPosition> m_positions;
    QMap<QString, double> m_signageOffsets; // this session's resume offset, per profile
    QMap<QString, QString> m_signageInners; // SetAVTransportURI inner XML, per profile
    QString m_serverUrl;
    QMap<QString, QString> m_signageMimes; // probed MIME/features per profile, for rebuilds
    QMap<QString, QString> m_signageFeatures;
    int m_loopRevision = 0;
    QVector<int> m_startQueue;
    QVector<ActiveTv> m_active;
    int m_startedCount = 0;
    int m_lastCastError = 0;
    bool m_polling = false;

    // What each profile's dynamic items showed when its loop on disk was
    // rendered, and when. A clock refresh stages a new loop beside the
    // playing one; it becomes the served loop at the next replay of that
    // profile (see promotePendingLoop). One refresh is in flight or
    // staged at a time, so the pending snapshot and profile are single.
    QMap<QString, QStringList> m_clockSnapshots;
    QMap<QString, QDateTime> m_clockRenderedAts;
    QStringList m_pendingClockSnapshot;
    QDateTime m_pendingClockRenderedAt;
    bool m_pendingClockRefresh = false;
    QString m_pendingClockProfileId;
    QStringList m_clockRefreshFailedProfiles;

    int m_resolutionHeight = 720;
    State m_state = State::Idle;
    int m_errorCode = 0;
    QString m_errorArg;
    QString m_statusText;
};
