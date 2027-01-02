// loop — digital signage: render a playlist into a looping video and play
// it on the DLNA TVs on this network.

#include <QCoreApplication>
#include <QEventLoop>
#include <QGuiApplication>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequence>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#include <csignal>
#include <cstdio>

#include "backend.h"
#include "portalfilepicker.h"
#include "theme.h"
#include "translator.h"

namespace {

volatile std::sig_atomic_t stopRequested = 0;
void handleStopSignal(int) {
    stopRequested = 1;
}

const char *usageText =
    "Loop — digital signage for the TVs on this network\n"
    "\n"
    "Usage:\n"
    "  loop open                     Open the window (default)\n"
    "  loop check [--json]           Scan for DLNA TVs on this network\n"
    "  loop render [--json]          Render every saved playlist profile to\n"
    "                                  its own looping MP4\n"
    "  loop play [--tv <url>] [--profile <name-or-id>]\n"
    "            [--watch-folder <path>] [--json]\n"
    "                                  Render if needed, then play on the chosen\n"
    "                                  TVs (all found TVs without --tv) and stay\n"
    "                                  running, looping playback, until Ctrl+C.\n"
    "                                  Each TV shows the profile assigned to it\n"
    "                                  in the window; with --profile only the\n"
    "                                  TVs assigned to that profile play (and\n"
    "                                  --tv is assigned to it). With\n"
    "                                  --watch-folder, files dropped in that\n"
    "                                  folder join the current profile's\n"
    "                                  playlist (and removed ones leave it);\n"
    "                                  each change re-renders and replays the\n"
    "                                  new loop. Outside the scheduled window\n"
    "                                  it waits (and plays by itself when the\n"
    "                                  window opens); Ctrl+C withdraws the\n"
    "                                  intent to show, until the next Start\n"
    "  loop stop [--tv <url>] [--json]\n"
    "                                  Stop signage (on one TV with --tv,\n"
    "                                  on every found TV without) and withdraw\n"
    "                                  the intent, so a running service stays\n"
    "                                  stopped too\n"
    "  loop status [--tv <url>] [--json]\n"
    "                                  Report playback state per TV\n"
    "  loop export <package.zip> [--profile <name-or-id>] [--json]\n"
    "                                  Write the current profile (or the named\n"
    "                                  one) as a shareable package: a zip with\n"
    "                                  playlist.json rewritten to relative\n"
    "                                  paths and the media files inside\n"
    "  loop import <package.zip> --into <folder> [--replace] [--json]\n"
    "                                  Unpack a package into <folder> and add\n"
    "                                  it to the current profile; --replace\n"
    "                                  replaces the current playlist instead\n"
    "                                  of adding to it (ask first: its items\n"
    "                                  are lost). Media named in the package\n"
    "                                  but not carried in it are listed\n"
    "  loop service install [--json]\n"
    "                                  Install the user systemd service that\n"
    "                                  runs `loop play` at login and restarts\n"
    "                                  it on failure\n"
    "  loop service uninstall [--json]\n"
    "                                  Remove that service\n"
    "  loop service status [--json]\n"
    "                                  Report whether the service is installed,\n"
    "                                  enabled, and active\n"
    "\n"
    "Exit code 0 means the command did its job; 1 means it could not.\n";

// Runs the event loop until pred() holds or the timeout passes; returns pred().
bool waitUntil(const std::function<bool()> &pred, int timeoutMs) {
    if (pred())
        return true;
    QEventLoop loop;
    QTimer timer;
    timer.setInterval(100);
    QObject::connect(&timer, &QTimer::timeout, &loop, [&loop, &pred] {
        if (pred())
            loop.quit();
    });
    QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    timer.start();
    loop.exec();
    return pred();
}

QString flagValue(const QStringList &args, const QString &flag) {
    const int at = args.indexOf(flag);
    return at >= 0 && at + 1 < args.size() ? args.at(at + 1) : QString();
}

void printJson(const QJsonObject &object) {
    std::printf("%s\n", QJsonDocument(object).toJson(QJsonDocument::Compact).constData());
}

int runCli(Backend &backend, const QStringList &args) {
    const QString command = args.value(1);
    const bool json = args.contains("--json");
    const QString tvOption = flagValue(args, "--tv");
    const int timeoutSeconds = flagValue(args, "--timeout").toInt();
    const int timeoutMs = timeoutSeconds > 0 ? timeoutSeconds * 1000 : 30000;

    if (command == "service") {
        const QString subcommand = args.value(2);
        const QString configHome = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
        const QString systemctl = QStandardPaths::findExecutable("systemctl");
        auto report = [&](const Backend::ServiceInfo &info, bool ok) {
            if (json) {
                printJson({{"ok", ok},
                           {"installed", info.installed},
                           {"enabled", info.enabled},
                           {"active", info.active},
                           {"unit", info.unitPath}});
            } else if (ok) {
                std::printf("loop.service: %s, %s, %s (%s)\n",
                            info.installed ? "installed" : "not installed",
                            info.enabled ? "enabled" : "not enabled",
                            info.active ? "active" : "inactive", qPrintable(info.unitPath));
            } else {
                std::fprintf(stderr, "systemctl could not manage the loop service.\n");
            }
        };
        if (subcommand == "install") {
            QString error;
            const bool ok = Backend::installServiceUnit(configHome, QCoreApplication::applicationFilePath(),
                                                        systemctl, &error);
            report(Backend::serviceStatus(configHome, systemctl), ok);
            return ok ? 0 : 1;
        }
        if (subcommand == "uninstall") {
            QString error;
            const bool ok = Backend::uninstallServiceUnit(configHome, systemctl, &error);
            report(Backend::serviceStatus(configHome, systemctl), ok);
            return ok ? 0 : 1;
        }
        if (subcommand == "status") {
            const Backend::ServiceInfo info = Backend::serviceStatus(configHome, systemctl);
            report(info, true);
            return info.active ? 0 : 1;
        }
        std::fprintf(stderr, "%s", usageText);
        return 2;
    }

    auto scanTvs = [&]() -> bool {
        backend.scan();
        return waitUntil([&] { return !backend.scanning(); }, timeoutMs) && !backend.tvs().isEmpty();
    };

    // A profile by the name shown in the window or by its stable id.
    auto resolveProfile = [&](const QString &value) -> QString {
        const QString wanted = value.trimmed();
        if (wanted.isEmpty())
            return {};
        for (const QVariant &entry : backend.profiles()) {
            const QVariantMap profile = entry.toMap();
            if (profile.value("id").toString() == wanted || profile.value("name").toString() == wanted)
                return profile.value("id").toString();
        }
        return {};
    };

    // The first argument that is not a flag or a flag's value.
    auto positionalArg = [&]() -> QString {
        for (int i = 2; i < args.size(); ++i) {
            const QString arg = args.at(i);
            if (arg.startsWith(QLatin1Char('-'))) {
                if (arg == "--into" || arg == "--profile" || arg == "--tv" || arg == "--watch-folder"
                    || arg == "--timeout")
                    ++i;
                continue;
            }
            return arg;
        }
        return {};
    };

    auto profileNameFor = [&](const QString &profileId) -> QString {
        for (const QVariant &entry : backend.profiles()) {
            const QVariantMap profile = entry.toMap();
            if (profile.value("id").toString() == profileId)
                return profile.value("name").toString();
        }
        return {};
    };

    if (command == "check") {
        backend.loadTvProfileAssignments();
        const bool found = scanTvs();
        QJsonArray list;
        for (const QVariant &value : backend.tvs()) {
            const QVariantMap tv = value.toMap();
            list.append(QJsonObject{{"name", tv.value("name").toString()},
                                    {"model", tv.value("model").toString()},
                                    {"profileId", tv.value("profileId").toString()},
                                    {"profileName", tv.value("profileName").toString()},
                                    {"descriptionUrl", tv.value("descriptionUrl").toString()}});
        }
        if (json) {
            printJson({{"found", found}, {"tvs", list}});
        } else if (found) {
            for (const QVariant &value : backend.tvs())
                std::printf("%s (%s) %s\n", qPrintable(value.toMap().value("name").toString()),
                            qPrintable(value.toMap().value("model").toString()),
                            qPrintable(value.toMap().value("descriptionUrl").toString()));
        } else {
            std::fprintf(stderr, "No DLNA TV found on this network.\n");
        }
        return found ? 0 : 1;
    }

    if (command == "render") {
        backend.loadPlaylist();
        bool ok = false;
        bool done = false;
        const QMetaObject::Connection connection = QObject::connect(
            &backend, &Backend::renderFinished, &backend, [&](bool result) { ok = result; done = true; });
        backend.renderAll();
        const bool arrived = waitUntil([&] { return done; }, 900000);
        QObject::disconnect(connection);
        QJsonArray rendered;
        for (const QVariant &value : backend.profiles()) {
            const QVariantMap profile = value.toMap();
            if (profile.value("items").toInt() == 0)
                continue; // renderAll() renders only profiles with items
            rendered.append(QJsonObject{{"id", profile.value("id").toString()},
                                        {"name", profile.value("name").toString()},
                                        {"path", backend.profileOutputPath(profile.value("id").toString())}});
        }
        if (json)
            printJson({{"ok", arrived && ok},
                       {"path", backend.renderedPath()},
                       {"items", backend.items().size()},
                       {"profiles", rendered}});
        else if (arrived && ok) {
            for (const QVariant &value : backend.profiles()) {
                const QVariantMap profile = value.toMap();
                if (profile.value("items").toInt() == 0)
                    continue;
                std::printf("Rendered %s (%s)\n",
                            qPrintable(backend.profileOutputPath(profile.value("id").toString())),
                            qPrintable(profile.value("name").toString()));
            }
        } else
            std::fprintf(stderr, "%s\n", qPrintable(backend.statusText()));
        return arrived && ok ? 0 : 1;
    }

    if (command == "play") {
        std::signal(SIGINT, handleStopSignal);
        std::signal(SIGTERM, handleStopSignal);
        backend.loadPlaylist();
        // `loop play` is a Start: the intent is recorded before anything
        // else, so a service restart (or a later window) knows the showing
        // was wanted. Ctrl+C below withdraws it again through stopSignage.
        backend.setSignageWanted(true);
        const QString watchOption = flagValue(args, "--watch-folder");
        if (!watchOption.isEmpty())
            backend.setWatchFolder(watchOption);
        const QString profileOption = flagValue(args, "--profile");
        const QString wantedProfile = resolveProfile(profileOption);
        if (!profileOption.isEmpty() && wantedProfile.isEmpty()) {
            std::fprintf(stderr, "No saved profile named %s.\n", qPrintable(profileOption));
            return 1;
        }
        // Staying alive is the job: the poll timer replays the loop on
        // each TV when it ends, and the schedule timer starts and stops
        // playback at the window's edges, both only while this runs.
        auto stayAlive = [&]() {
            while (!stopRequested)
                waitUntil([&] { return stopRequested != 0; }, 3600000);
            backend.stopSignage();
        };
        if (!tvOption.isEmpty()) {
            backend.setTvDescriptionUrl(tvOption);
            if (!wantedProfile.isEmpty())
                backend.setTvProfile(0, wantedProfile);
        } else if (!scanTvs()) {
            if (backend.scheduleEnabled() && !backend.scheduleActiveNow()) {
                // Nothing to show yet and no window to show it in: wait
                // here instead of failing, so systemd does not restart
                // this process in a tight loop all night. The schedule
                // timer rescans when the window opens.
                if (!json)
                    std::printf("Waiting for the scheduled time. Ctrl+C stops.\n");
                stayAlive();
                return 0;
            }
            std::fprintf(stderr, "No DLNA TV found on this network.\n");
            return 1;
        } else if (!wantedProfile.isEmpty()) {
            int matched = 0;
            const QVariantList found = backend.tvs();
            for (int i = 0; i < found.size(); ++i) {
                const bool onProfile = found.at(i).toMap().value("profileId").toString() == wantedProfile;
                backend.setTvChosen(i, onProfile);
                matched += onProfile ? 1 : 0;
            }
            if (matched == 0) {
                std::fprintf(stderr, "No found TV is assigned to profile %s.\n", qPrintable(profileOption));
                return 1;
            }
        }
        bool ok = false;
        bool done = false;
        const QMetaObject::Connection connection =
            QObject::connect(&backend, &Backend::signageFinished, &backend,
                             [&](bool result) { ok = result; done = true; });
        backend.startSignage();
        const bool arrived = waitUntil([&] { return done || stopRequested != 0; },
                                       timeoutSeconds > 0 ? timeoutMs : 900000);
        QObject::disconnect(connection);
        if (stopRequested) {
            // Ctrl+C during the first render or cast is still a deliberate
            // stop: withdraw the intent and exit 0, so systemd's
            // Restart=on-failure does not undo it by restarting us.
            backend.stopSignage();
            return 0;
        }
        if (backend.waitingForSchedule()) {
            if (json)
                printJson({{"ok", true}, {"signage", false}, {"waiting", true}, {"state", backend.statusText()}});
            else
                std::printf("Waiting for the scheduled time. Ctrl+C stops.\n");
            stayAlive();
            return 0;
        }
        if (json)
            printJson({{"ok", arrived && ok}, {"signage", backend.signageActive()}, {"state", backend.statusText()}});
        else if (arrived && ok)
            std::printf("Signage playing on %d TV(s). Ctrl+C stops.\n", backend.chosenCount());
        else
            std::fprintf(stderr, "%s\n", qPrintable(backend.statusText()));
        if (!arrived || !ok || !backend.signageActive())
            return 1;
        stayAlive();
        return 0;
    }

    if (command == "stop") {
        // A manual stop withdraws the intent first, on disk, so a `loop
        // play` process hosting the showing (the systemd service) hears it
        // and does not replay what this command is about to silence. The
        // settings are loaded so clearing the flag keeps the schedule.
        backend.loadPlaylist();
        backend.setSignageWanted(false);
        int stopped = 0;
        int attempted = 0;
        auto stopOne = [&](const QString &descriptionUrl) {
            bool done = false;
            bool ok = false;
            backend.stopRenderer(QUrl(descriptionUrl), [&](bool result) { ok = result; done = true; });
            waitUntil([&] { return done; }, 60000);
            ++attempted;
            if (ok)
                ++stopped;
        };
        if (!tvOption.isEmpty()) {
            stopOne(tvOption);
        } else {
            if (!scanTvs())
                return 1;
            for (const QVariant &value : backend.tvs())
                stopOne(value.toMap().value("descriptionUrl").toString());
        }
        if (json)
            printJson({{"stopped", stopped}, {"attempted", attempted}});
        else
            std::printf("Stopped signage on %d of %d TV(s).\n", stopped, attempted);
        return stopped > 0 ? 0 : 1;
    }

    if (command == "status") {
        backend.loadTvProfileAssignments();
        QJsonArray list;
        int queried = 0;
        auto queryOne = [&](const QVariantMap &tv) {
            QString state;
            bool done = false;
            backend.rendererState(QUrl(tv.value("descriptionUrl").toString()),
                                  [&](const QString &result) { state = result; done = true; });
            if (waitUntil([&] { return done; }, 30000)) {
                ++queried;
                const QString profileId = tv.value("profileId").toString();
                list.append(QJsonObject{{"name", tv.value("name").toString()},
                                        {"model", tv.value("model").toString()},
                                        {"profileId", profileId},
                                        {"profileName", profileNameFor(profileId)},
                                        {"state", state}});
                if (!json)
                    std::printf("%s (%s) [%s]: %s\n", qPrintable(tv.value("name").toString()),
                                qPrintable(tv.value("model").toString()),
                                qPrintable(profileNameFor(profileId)), qPrintable(state));
            }
        };
        if (!tvOption.isEmpty()) {
            queryOne(QVariantMap{{"name", ""},
                                 {"model", ""},
                                 {"profileId", backend.profileIdForTv(tvOption)},
                                 {"descriptionUrl", tvOption}});
        } else {
            if (!scanTvs())
                return 1;
            for (const QVariant &value : backend.tvs())
                queryOne(value.toMap());
        }
        if (json)
            printJson({{"tvs", list}});
        return queried > 0 ? 0 : 1;
    }

    if (command == "export" || command == "import") {
        backend.loadPlaylist();
        const QString zipPath = positionalArg();
        if (zipPath.isEmpty()) {
            std::fprintf(stderr, "Usage: loop %s <package.zip>%s\n", qPrintable(command),
                         command == "import" ? " --into <folder> [--replace]" : " [--profile <name-or-id>]");
            return 1;
        }
        auto missingJson = [&]() {
            QJsonArray list;
            for (const QString &path : backend.packageMissing())
                list.append(path);
            return list;
        };
        auto printMissing = [&]() {
            for (const QString &path : backend.packageMissing())
                std::fprintf(stderr, "Missing: %s\n", qPrintable(path));
        };
        if (command == "export") {
            const QString profileOption = flagValue(args, "--profile");
            const QString wantedProfile = resolveProfile(profileOption);
            if (!profileOption.isEmpty() && wantedProfile.isEmpty()) {
                std::fprintf(stderr, "No saved profile named %s.\n", qPrintable(profileOption));
                return 1;
            }
            if (!wantedProfile.isEmpty())
                backend.setCurrentProfile(wantedProfile);
            const bool ok = backend.exportPackage(zipPath);
            if (json) {
                printJson({{"ok", ok && backend.packageMissing().isEmpty()},
                           {"path", zipPath},
                           {"items", backend.items().size()},
                           {"missing", missingJson()}});
            } else if (ok) {
                std::printf("Exported the current playlist to %s\n", qPrintable(zipPath));
                printMissing();
            } else {
                std::fprintf(stderr, "Could not write %s\n", qPrintable(zipPath));
            }
            return ok && backend.packageMissing().isEmpty() ? 0 : 1;
        }
        const QString into = flagValue(args, "--into");
        if (into.isEmpty()) {
            std::fprintf(stderr, "Usage: loop import <package.zip> --into <folder> [--replace]\n");
            return 1;
        }
        const bool replace = args.contains("--replace");
        if (replace && !backend.items().isEmpty())
            std::fprintf(stderr, "Replacing the current playlist (%d item(s)) with %s.\n",
                         int(backend.items().size()), qPrintable(zipPath));
        const bool ok = backend.importPackage(zipPath, into, replace);
        if (json) {
            printJson({{"ok", ok},
                       {"path", zipPath},
                       {"into", into},
                       {"replaced", replace},
                       {"items", backend.items().size()},
                       {"missing", missingJson()}});
        } else if (ok) {
            std::printf("Imported %s into %s and the current playlist (%s).\n", qPrintable(zipPath),
                        qPrintable(into), replace ? "replacing it" : "adding to it");
            printMissing();
        } else {
            std::fprintf(stderr, "Could not import %s\n", qPrintable(zipPath));
        }
        return ok && backend.packageMissing().isEmpty() ? 0 : 1;
    }

    std::fprintf(stderr, "%s", usageText);
    return 2;
}

} // namespace

int main(int argc, char *argv[]) {
    QStringList args;
    for (int i = 0; i < argc; ++i)
        args << QString::fromLocal8Bit(argv[i]);
    const bool cli = args.size() > 1 && args.at(1) != "open";
    if (cli)
        qputenv("QT_QPA_PLATFORM", "offscreen");

    QGuiApplication app(argc, argv);
    app.setApplicationName("loop");
    app.setApplicationVersion("0.1.0");

    // Matches the window to loop.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon. The compiled-in copy covers
    // a run from build/, and needs qt6-svg's icon engine.
    app.setDesktopFileName("loop");
    app.setWindowIcon(QIcon::fromTheme("loop", QIcon(":/loop.svg")));

    QQuickStyle::setStyle("Material");

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    PortalFilePicker picker;
    Backend backend(&picker);
    QObject::connect(&translator, &Translator::changed, &backend, &Backend::retranslate);

    if (args.contains("--help") || args.contains("-h")) {
        std::printf("%s", usageText);
        return 0;
    }
    if (args.contains("--version")) {
        std::printf("loop 0.1.0\n");
        return 0;
    }
    if (cli)
        return runCli(backend, args);

    backend.start();

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    // `omarchy agent look app` runs the app offscreen with these set, to see
    // the window without a display: size it to OMARCHY_LOOK_SIZE when given,
    // press the keys in OMARCHY_LOOK_KEYS through the window's Shortcuts,
    // save it once it has settled, and quit.
    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, key = QKeySequence(keys[i])] {
                for (QObject *shortcut : engine.rootObjects().constFirst()->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") == 0
                        && shortcut->property("enabled").toBool()
                        && QKeySequence(shortcut->property("sequence").toString()) == key) {
                        QMetaObject::invokeMethod(shortcut, "activated");
                        break;
                    }
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [&engine, shot] {
            if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()))
                window->grabWindow().save(shot);
            QCoreApplication::quit();
        });
    }

    return app.exec();
}
