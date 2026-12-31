#include <QDir>
#include <QEventLoop>
#include <QTimer>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtTest>

#include "backend.h"
#include "filepicker.h"
#include "loopserver.h"
#include "theme.h"
#include "translator.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

// A real, tiny rendered loop at path, so a window opened on a playlist
// whose loop.mp4 is current drives the preview player with media it can
// actually decode, the way a render() would leave it.
bool renderTinyLoop(const QString &path) {
    const QString ffmpeg = QStandardPaths::findExecutable("ffmpeg");
    if (ffmpeg.isEmpty())
        return false;
    QProcess render;
    render.setProgram(ffmpeg);
    render.setArguments({"-y", "-f", "lavfi", "-i", "color=c=0x2050a0:s=320x180:r=10:d=3", "-f", "lavfi",
                         "-i", "anullsrc=channel_layout=stereo:sample_rate=48000", "-shortest", "-c:v",
                         "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", path});
    render.start();
    return render.waitForFinished(30000) && render.exitCode() == 0;
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

// A DLNA renderer just enough for Beam: serves a Samsung-shaped description
// and answers AVTransport and RenderingControl actions, keeping the
// transport state and the volume the test set.
struct FakeTv {
    QTcpServer server;
    QStringList actions;
    QString lastSetBody;
    QString lastSeekTarget;
    double positionSec = 83;
    QString transportState = "PLAYING";
    int volume = 30;
    bool muted = false;
    QMap<QTcpSocket *, QByteArray> buffers;

    bool start() {
        QObject::connect(&server, &QTcpServer::newConnection, [this] {
            while (server.hasPendingConnections()) {
                auto *socket = server.nextPendingConnection();
                QObject::connect(socket, &QTcpSocket::readyRead, &server, [this, socket] { onReady(socket); });
            }
        });
        return server.listen(QHostAddress::LocalHost, 0);
    }
    QString descriptionUrl() const {
        return "http://127.0.0.1:" + QString::number(server.serverPort()) + "/dmr";
    }
    void onReady(QTcpSocket *socket) {
        QByteArray &buffer = buffers[socket];
        buffer += socket->readAll();
        const int headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0)
            return;
        const QString headers = QString::fromUtf8(buffer.left(headerEnd));
        static const QRegularExpression lengthPattern(R"((?i)Content-Length: (\d+))");
        const int length = lengthPattern.match(headers).captured(1).toInt();
        if (buffer.size() < headerEnd + 4 + length)
            return;
        const QString request = QString::fromUtf8(buffer.left(headerEnd + 4 + length));
        buffers.remove(socket);
        respond(socket, headers, request);
    }
    static QString envelope(const QString &action, const QString &inner) {
        const bool rendering = action == "GetVolume" || action == "SetVolume" || action == "GetMute"
                               || action == "SetMute";
        return "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
               "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
               "<s:Body><u:" + action + "Response xmlns:u=\"urn:schemas-upnp-org:service:"
               + (rendering ? "RenderingControl:1" : "AVTransport:1") + "\">"
               + inner + "</u:" + action + "Response></s:Body></s:Envelope>";
    }
    void respond(QTcpSocket *socket, const QString &headers, const QString &request) {
        QString body;
        if (headers.startsWith("GET")) {
            body = "<?xml version=\"1.0\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\"><device>"
                   "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
                   "<friendlyName>[TV] Samsung 7 Series (43)</friendlyName>"
                   "<manufacturer>Samsung Electronics</manufacturer>"
                   "<modelName>UN43NU7100</modelName>"
                   "<serviceList><service>"
                   "<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
                   "<controlURL>/upnp/control/AVTransport1</controlURL>"
                   "</service><service>"
                   "<serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>"
                   "<controlURL>/upnp/control/RenderingControl1</controlURL>"
                   "</service></serviceList></device></root>";
        } else {
            QString action;
            for (const char *candidate : {"SetAVTransportURI", "GetTransportInfo", "GetPositionInfo", "Seek",
                                          "Play", "Pause", "Stop", "GetVolume", "SetVolume", "GetMute", "SetMute"}) {
                if (headers.contains('#' + QString(candidate)))
                    action = candidate;
            }
            actions << action;
            if (action == "SetAVTransportURI")
                lastSetBody = request;
            else if (action == "Play")
                transportState = "PLAYING";
            else if (action == "Pause")
                transportState = "PAUSED_PLAYBACK";
            else if (action == "Stop")
                transportState = "STOPPED";
            else if (action == "SetVolume") {
                static const QRegularExpression wanted(R"(<DesiredVolume>([^<]*)</DesiredVolume>)");
                volume = wanted.match(request).captured(1).toInt();
            } else if (action == "SetMute") {
                static const QRegularExpression wanted(R"(<DesiredMute>([^<]*)</DesiredMute>)");
                const QString value = wanted.match(request).captured(1);
                muted = value == "1" || value == "true";
            } else if (action == "Seek") {
                static const QRegularExpression target(R"(<Target>([^<]*)</Target>)");
                lastSeekTarget = target.match(request).captured(1);
                transportState = "PLAYING";
            }
            QString inner;
            if (action == "GetPositionInfo") {
                const long long total = qRound64(positionSec);
                const QString relTime = QString("%1:%2:%3").arg(total / 3600)
                                            .arg((total % 3600) / 60, 2, 10, QChar('0'))
                                            .arg(total % 60, 2, 10, QChar('0'));
                inner = "<Track>1</Track><TrackDuration>0:03:20</TrackDuration>"
                        "<TrackURI>http://127.0.0.1/loop.mp4</TrackURI><RelTime>" + relTime
                        + "</RelTime><AbsTime>" + relTime + "</AbsTime>";
            } else if (action == "GetTransportInfo")
                inner = "<CurrentTransportState>" + transportState + "</CurrentTransportState>"
                        "<CurrentTransportStatus>OK</CurrentTransportStatus><CurrentSpeed>1</CurrentSpeed>";
            else if (action == "GetVolume")
                inner = "<CurrentVolume>" + QString::number(volume) + "</CurrentVolume><Channel>Master</Channel>";
            else if (action == "GetMute")
                inner = QString("<CurrentMute>%1</CurrentMute><Channel>Master</Channel>").arg(muted ? 1 : 0);
            body = envelope(action, inner);
        }
        const QByteArray payload = body.toUtf8();
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: text/xml; charset=utf-8\r\nContent-Length: "
                      + QByteArray::number(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload);
        // Deleting the socket now would take the not-yet-flushed response
        // with it; let the close finish first.
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        socket->disconnectFromHost();
    }
};


// A tiny HTTP server for one downloadable file, with the counters and the
// knobs (status, ETag, delay) a remote-cache test needs to turn.
struct RemoteMediaServer {
    QTcpServer server;
    QByteArray body;
    QString etag = "\"v1\"";
    int status = 200;
    int delayMs = 0;
    int getCount = 0;
    int headCount = 0;
    QMap<QTcpSocket *, QByteArray> buffers;

    bool start() {
        QObject::connect(&server, &QTcpServer::newConnection, [this] {
            while (server.hasPendingConnections()) {
                auto *socket = server.nextPendingConnection();
                QObject::connect(socket, &QTcpSocket::readyRead, &server, [this, socket] { onReady(socket); });
            }
        });
        return server.listen(QHostAddress::LocalHost, 0);
    }
    QString url(const QString &path = "/photo.png") const {
        return "http://127.0.0.1:" + QString::number(server.serverPort()) + path;
    }
    void onReady(QTcpSocket *socket) {
        QByteArray &buffer = buffers[socket];
        buffer += socket->readAll();
        const int headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0)
            return;
        const bool head = QString::fromUtf8(buffer.left(headerEnd)).startsWith("HEAD");
        if (head)
            ++headCount;
        else
            ++getCount;
        buffers.remove(socket);
        if (delayMs > 0) {
            QTimer::singleShot(delayMs, socket, [this, socket, head] { respond(socket, head); });
            return;
        }
        respond(socket, head);
    }
    void respond(QTcpSocket *socket, bool head) {
        if (socket->state() == QAbstractSocket::UnconnectedState)
            return;
        const int length = status == 200 ? body.size() : 0;
        QString headers = "HTTP/1.1 " + QString::number(status) + (status == 200 ? " OK" : " Error")
                          + "\r\nContent-Length: " + QString::number(length)
                          + "\r\nContent-Type: image/png\r\n";
        if (!etag.isEmpty())
            headers += "ETag: " + etag + "\r\n";
        headers += "Connection: close\r\n\r\n";
        socket->write(headers.toUtf8() + (head || status != 200 ? QByteArray() : body));
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        socket->disconnectFromHost();
    }
};

class FakePicker : public FilePicker {
public:
    void openMedia() override { opened = true; }
    void openFolder() override { folderOpened = true; }
    void openAudio() override { audioOpened = true; }
    void select(const QList<QUrl> &urls) { emit mediaSelected(urls); }
    void selectFolder(const QString &path) { emit folderSelected(path); }
    void selectAudio(const QString &path) { emit audioSelected(path); }
    bool opened = false;
    bool folderOpened = false;
    bool audioOpened = false;
};

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. It walks the code a token at a time, so a string never hides a
// comment or the other way round, C++'s adjacent literals join, and QML's
// single quotes count. A text that isn't a literal can't be in a catalog.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                // The arguments after the text, to the call's closing parenthesis.
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

} // namespace

class LoopTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void playlistPersistsAndReorders() {
        QTemporaryDir dir;
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.addTextSlide("Sale", "Half price\nToday only", 6);
        backend.addTextSlide("Info", "Welcome", 10);
        QCOMPARE(backend.items().size(), 2);
        backend.moveItem(1, -1);
        QCOMPARE(backend.items().first().toMap().value("title").toString(), QString("Info"));
        backend.setItemDuration(0, 3);
        QCOMPARE(backend.items().first().toMap().value("duration").toInt(), 3);

        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QCOMPARE(reloaded.items().size(), 2);
        QCOMPARE(reloaded.items().at(1).toMap().value("text").toString(), QString("Half price\nToday only"));
        reloaded.removeItem(0);
        QCOMPARE(reloaded.items().size(), 1);
    }

    void playlistPackageRoundTripsAndListsMissing() {
        QTemporaryDir app, media, otherApp, dest;
        const QString photo = media.filePath("photo.jpg");
        const QString clip = media.filePath("clip.mp4");
        const QString track = media.filePath("track.mp3");
        QVERIFY(write(photo, "photo-bytes"));
        QVERIFY(write(clip, "clip-bytes"));
        QVERIFY(write(track, "track-bytes"));

        FakePicker picker;
        Backend backend(&picker, app.path());
        backend.loadPlaylist();
        backend.addMedia();
        picker.select({QUrl::fromLocalFile(photo), QUrl::fromLocalFile(clip)});
        backend.addTextSlide("Sale", "Half price", 6);
        backend.setBackgroundTrack(track);
        QCOMPARE(backend.items().size(), 3);

        const QString zip = app.filePath("playlist-package.zip");
        QVERIFY(backend.exportPackage(zip));
        QVERIFY(backend.packageMissing().isEmpty());
        // Another folder (another machine): append first, then replace.
        Backend other(nullptr, otherApp.path());
        other.loadPlaylist();
        other.addTextSlide("Keep", "me", 5);
        QVERIFY(other.importPackage(zip, dest.path(), false));
        QVERIFY(other.packageMissing().isEmpty());
        QCOMPARE(other.items().size(), 4);
        QCOMPARE(other.items().at(0).toMap().value("title").toString(), QString("Keep"));
        const QString importedPhoto = other.items().at(1).toMap().value("path").toString();
        QCOMPARE(importedPhoto, QDir(dest.path()).filePath("media/0001-photo.jpg"));
        QFile photoCopy(importedPhoto);
        QVERIFY(photoCopy.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(photoCopy.readAll()), QString("photo-bytes"));
        QCOMPARE(other.items().at(3).toMap().value("title").toString(), QString("Sale"));
        QVERIFY(other.backgroundTrack().startsWith(dest.path()));
        QVERIFY(!other.items().at(1).toMap().value("missing").toBool());

        // A file gone at export is listed, and at import it lands in the
        // playlist as a named missing item instead of vanishing.
        QVERIFY(QFile::remove(clip));
        const QString incomplete = app.filePath("incomplete.zip");
        QVERIFY(backend.exportPackage(incomplete));
        QCOMPARE(backend.packageMissing(), QStringList{QDir::cleanPath(clip)});

        QTemporaryDir replacedApp, replacedDest;
        Backend replaced(nullptr, replacedApp.path());
        replaced.loadPlaylist();
        replaced.addTextSlide("Old", "gone soon", 5);
        QVERIFY(replaced.importPackage(incomplete, replacedDest.path(), true));
        QCOMPARE(replaced.items().size(), 3);
        QVERIFY(replaced.items().first().toMap().value("title").toString().contains("photo.jpg"));
        QCOMPARE(replaced.packageMissing().size(), 1);
        QVERIFY(replaced.packageMissing().first().contains("clip.mp4"));
        bool clipListedMissing = false;
        for (const QVariant &value : replaced.items()) {
            const QVariantMap item = value.toMap();
            clipListedMissing |= item.value("path").toString().contains("clip.mp4")
                                 && item.value("missing").toBool();
        }
        QVERIFY(clipListedMissing);
    }

    void pickerAddsSupportedMediaOnly() {
        QTemporaryDir dir;
        FakePicker picker;
        Backend backend(&picker, dir.path());
        backend.loadPlaylist();
        QVERIFY(write(dir.filePath("photo.jpg"), "not really a jpeg"));
        QVERIFY(write(dir.filePath("notes.txt"), "text"));
        backend.addMedia();
        QVERIFY(picker.opened);
        picker.select({QUrl::fromLocalFile(dir.filePath("photo.jpg")),
                       QUrl::fromLocalFile(dir.filePath("notes.txt"))});
        QCOMPARE(backend.items().size(), 1);
        QCOMPARE(backend.items().first().toMap().value("kind").toString(), QString("image"));
        QCOMPARE(Backend::kindForPath("clip.MKV"), QString("video"));
        QCOMPARE(Backend::kindForPath("song.mp3"), QString());
    }

    void remoteUrlRendersCachesAndRevalidates() {
        QVERIFY2(!QStandardPaths::findExecutable("ffmpeg").isEmpty(), "ffmpeg not found");
        QVERIFY2(!QStandardPaths::findExecutable("ffprobe").isEmpty(), "ffprobe not found");
        QTemporaryDir dir;
        const QByteArray png = QByteArray::fromBase64(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNgYGD4DwABBAEAX+XDSwAAAABJRU5ErkJggg==");
        QVERIFY(!png.isEmpty());
        RemoteMediaServer media;
        media.body = png;
        QVERIFY(media.start());

        // The cache rules, without a server: only ETag and size agree is fresh.
        QVERIFY(Backend::isRemoteUrl("https://example.com/a/photo.JPG?token=1"));
        QVERIFY(!Backend::isRemoteUrl("ftp://example.com/photo.png"));
        QVERIFY(!Backend::isRemoteUrl("https://example.com/song.mp3"));
        QCOMPARE(Backend::kindForUrl(QUrl("http://example.com/clip.mp4?token=1")), QString("video"));
        QVERIFY(Backend::remoteCacheFresh("\"v1\"", png.size(), "\"v1\"", png.size()));
        QVERIFY(!Backend::remoteCacheFresh("\"v1\"", png.size(), "\"v2\"", png.size()));
        QVERIFY(!Backend::remoteCacheFresh("\"v1\"", png.size(), "\"v1\"", png.size() + 1));
        QVERIFY(!Backend::remoteCacheFresh("\"v1\"", -1, "\"v1\"", png.size()));
        QVERIFY(Backend::remoteCacheKey(media.url()) == Backend::remoteCacheKey(media.url()));

        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.addMediaUrl("ftp://127.0.0.1/photo.png");
        QCOMPARE(backend.items().size(), 0);
        backend.addMediaUrl(media.url());
        QCOMPARE(backend.items().size(), 1);
        QCOMPARE(backend.items().first().toMap().value("kind").toString(), QString("image"));
        QCOMPARE(backend.items().first().toMap().value("url").toString(), media.url());
        QVERIFY(backend.items().first().toMap().value("remote").toBool());
        QVERIFY(!backend.items().first().toMap().value("missing").toBool());

        backend.render();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.rendering() && QFileInfo::exists(dir.filePath("loop.mp4")), 60000);
        QCOMPARE(media.getCount, 1);

        // The URL, not the cache path, is what a reload puts back.
        {
            Backend reloaded(nullptr, dir.path());
            reloaded.loadPlaylist();
            QCOMPARE(reloaded.items().size(), 1);
            QCOMPARE(reloaded.items().first().toMap().value("url").toString(), media.url());
        }

        // Unchanged ETag and size: revalidated, but the body is not downloaded again.
        backend.render();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.rendering() && QFileInfo::exists(dir.filePath("loop.mp4")), 60000);
        QCOMPARE(media.getCount, 1);
        QVERIFY(media.headCount >= 1);

        // A changed ETag is a changed file: the body comes down again.
        media.etag = "\"v2\"";
        backend.render();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.rendering() && QFileInfo::exists(dir.filePath("loop.mp4")), 60000);
        QCOMPARE(media.getCount, 2);
    }

    void remoteDownloadFailureKeepsPreviousLoop() {
        QVERIFY2(!QStandardPaths::findExecutable("ffmpeg").isEmpty(), "ffmpeg not found");
        QVERIFY2(!QStandardPaths::findExecutable("ffprobe").isEmpty(), "ffprobe not found");
        QTemporaryDir dir;
        const QByteArray png = QByteArray::fromBase64(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNgYGD4DwABBAEAX+XDSwAAAABJRU5ErkJggg==");
        RemoteMediaServer media;
        media.body = png;
        QVERIFY(media.start());

        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.addMediaUrl(media.url());
        backend.render();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.rendering() && QFileInfo::exists(dir.filePath("loop.mp4")), 60000);
        const QByteArray goodLoop = [&] {
            QFile file(dir.filePath("loop.mp4"));
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        }();
        QVERIFY(!goodLoop.isEmpty());
        auto loopUnchanged = [&] {
            QFile file(dir.filePath("loop.mp4"));
            return file.open(QIODevice::ReadOnly) && file.readAll() == goodLoop;
        };
        auto expectKeptLoopAndItemReported = [&] {
            QTRY_VERIFY_WITH_TIMEOUT(!backend.rendering(), 15000);
            QVERIFY(loopUnchanged());
            QVERIFY2(backend.statusText().contains(media.url()), qPrintable(backend.statusText()));
        };

        // The server fails: the render stops at the item, the loop on disk stays.
        media.status = 500;
        media.etag = "\"v2\"";
        backend.render();
        expectKeptLoopAndItemReported();

        // Over the size limit: the download is aborted, not stored or rendered.
        media.status = 200;
        backend.setRemoteMaxBytes(png.size() - 1);
        backend.render();
        expectKeptLoopAndItemReported();
        backend.setRemoteMaxBytes(Backend::kRemoteMaxBytes);

        // Slower than the timeout: the item fails instead of stalling the render.
        media.delayMs = 5000;
        backend.setRemoteTimeoutMs(300);
        backend.render();
        expectKeptLoopAndItemReported();
        media.delayMs = 0;
        backend.setRemoteTimeoutMs(Backend::kRemoteTimeoutMs);
    }

    void watchPlanMapsFilesToItems() {
        // The mapping, with no filesystem and no watcher: these are just
        // names, and the plan is the only thing being tested.
        const QStringList present = Backend::supportedWatchPaths(
            {"/media/owned.jpg", "/media/clip.mp4", "/media/clip.mp4", "/media/new.PNG", "/media/notes.txt",
             "/media/song.mp3", "/media/.hidden.jpg", "/media/z-last.jpg", "/media/a-first.jpg",
             "/media/sub/b-mid.jpg"});
        QCOMPARE(present, QStringList({"/media/a-first.jpg", "/media/sub/b-mid.jpg", "/media/clip.mp4",
                                       "/media/new.PNG", "/media/owned.jpg", "/media/z-last.jpg"}));

        const QVector<Backend::WatchRef> current = {
            {"/media/manual.jpg", false}, {"/media/owned.jpg", true}, {"/media/gone.jpg", true},
            {"/media/clip.mp4", true}};
        const Backend::WatchPlan plan = Backend::watchPlan(current, present + QStringList{"/media/gone.txt"});
        // Only the folder-owned item whose file is gone leaves; the manual
        // item stays even though its file is not in the folder at all.
        QCOMPARE(plan.removePaths, QStringList{"/media/gone.jpg"});
        // Newcomers join at the end, in filename order within the batch.
        QCOMPARE(plan.addPaths, QStringList({"/media/a-first.jpg", "/media/sub/b-mid.jpg", "/media/new.PNG",
                                             "/media/z-last.jpg"}));
        // A file already in by hand is adopted, not duplicated.
        QCOMPARE(plan.adoptPaths, QStringList({"/media/clip.mp4", "/media/owned.jpg"}));

        const Backend::WatchPlan emptied = Backend::watchPlan(current, {});
        QCOMPARE(emptied.removePaths,
                 QStringList({"/media/owned.jpg", "/media/gone.jpg", "/media/clip.mp4"}));
        QVERIFY(emptied.addPaths.isEmpty());
        QVERIFY(emptied.adoptPaths.isEmpty());
    }

    void watchFolderSyncsPlaylist() {
        QTemporaryDir dir, media;
        {
            Backend backend(nullptr, dir.path());
            backend.loadPlaylist();
            backend.addTextSlide("Sale", "Half price", 6);
            QVERIFY(write(media.filePath("b.jpg"), "b"));
            QVERIFY(write(media.filePath("a.mp4"), "a"));
            QVERIFY(write(media.filePath("notes.txt"), "n"));
            backend.setWatchFolder(media.path());
            QVERIFY(backend.watchFolderEnabled());
            // The text slide stays put; the folder's files append in name
            // order, supported types only.
            QTRY_COMPARE_WITH_TIMEOUT(backend.items().size(), 3, 10000);
            QCOMPARE(backend.items().at(1).toMap().value("title").toString(), QString("a.mp4"));
            QCOMPARE(backend.items().at(1).toMap().value("watch").toBool(), true);
            QCOMPARE(backend.items().at(2).toMap().value("kind").toString(), QString("image"));

            QVERIFY(write(media.filePath("c.jpg"), "c"));
            QTRY_COMPARE_WITH_TIMEOUT(backend.items().size(), 4, 10000);
            QCOMPARE(backend.items().last().toMap().value("title").toString(), QString("c.jpg"));

            QVERIFY(QFile::remove(media.filePath("b.jpg")));
            QTRY_COMPARE_WITH_TIMEOUT(backend.items().size(), 3, 10000);
            QCOMPARE(backend.items().last().toMap().value("title").toString(), QString("c.jpg"));
        }

        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QCOMPARE(reloaded.items().size(), 3);
        QCOMPARE(reloaded.watchFolder(), media.path());
        QVERIFY(reloaded.watchFolderEnabled());
        QCOMPARE(reloaded.items().at(1).toMap().value("watch").toBool(), true);

        // Off means off: removals in the folder leave the playlist alone.
        reloaded.setWatchFolderEnabled(false);
        QVERIFY(reloaded.watchStatusText().startsWith("Watch folder is off:"));
        QVERIFY(QFile::remove(media.filePath("a.mp4")));
        QTest::qWait(1300);
        QCOMPARE(reloaded.items().size(), 3);

        // Back on, the folder is the truth again.
        reloaded.setWatchFolderEnabled(true);
        QTRY_COMPARE_WITH_TIMEOUT(reloaded.items().size(), 2, 10000);

        // Clearing the folder keeps its items, as a manual playlist.
        reloaded.setWatchFolder("");
        QVERIFY(reloaded.watchFolder().isEmpty());
        QVERIFY(!reloaded.watchFolderEnabled());
        for (const QVariant &value : reloaded.items())
            QVERIFY(!value.toMap().value("watch").toBool());
    }

    void watchFolderReportsEmptyAndUnavailable() {
        QTemporaryDir dir, media;
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.addTextSlide("Sale", "Half price", 6);
        backend.setWatchFolder(media.path());
        QTRY_VERIFY_WITH_TIMEOUT(backend.watchStatusText().startsWith("Watch folder is empty:"), 10000);
        QVERIFY(!backend.watchFolderProblem());
        QCOMPARE(backend.items().size(), 1);

        backend.setWatchFolder(media.path() + "/missing");
        QTRY_VERIFY_WITH_TIMEOUT(backend.watchStatusText().startsWith("Watch folder is unavailable:"), 10000);
        QVERIFY(backend.watchFolderProblem());
        // Reporting only: what is showing goes on showing.
        QCOMPARE(backend.items().size(), 1);
    }

    void watchFolderChangeRendersAndReplays() {
        // ffmpeg is a hard dependency of the app itself, so its absence
        // should fail here, not pass quietly.
        QVERIFY2(!QStandardPaths::findExecutable("ffmpeg").isEmpty(), "ffmpeg not found");
        QVERIFY2(!QStandardPaths::findExecutable("ffprobe").isEmpty(), "ffprobe not found");
        QTemporaryDir dir, media;
        // A 1x1 PNG, so the renders below need no font and no image plugin.
        const QByteArray png = QByteArray::fromBase64(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNgYGD4DwABBAEAX+XDSwAAAABJRU5ErkJggg==");
        QVERIFY(!png.isEmpty());
        FakePicker picker;
        {
            Backend backend(&picker, dir.path());
            backend.loadPlaylist();
            QVERIFY(write(dir.filePath("first.png"), png));
            picker.select({QUrl::fromLocalFile(dir.filePath("first.png"))});
            QCOMPARE(backend.items().size(), 1);
        }
        QVERIFY(write(dir.filePath("loop.mp4"), "rendered-loop-bytes"));
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend(&picker, dir.path());
        backend.loadPlaylist();
        backend.setTvDescriptionUrl(tv.descriptionUrl());
        backend.setWatchFolder(media.path());
        QTRY_VERIFY_WITH_TIMEOUT(backend.watchStatusText().startsWith("Watch folder is empty:"), 10000);
        backend.startSignage();
        QTRY_VERIFY_WITH_TIMEOUT(backend.signageActive(), 10000);
        tv.actions.clear();

        // Dropping a file in the folder, with nobody touching a button,
        // renders the new loop and replays it on the TV.
        QVERIFY(write(media.filePath("second.png"), png));
        QTRY_COMPARE_WITH_TIMEOUT(backend.items().size(), 2, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.count("Play") >= 1, 60000);
        QVERIFY(backend.signageActive());
        QVERIFY(!backend.rendering());

        backend.stopSignage();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.signageActive(), 10000);
    }

    void scheduleWindowCoversWeekdaysOvernightAndWeekWrap() {
        // January 2024 starts on a Monday: the 1st is Monday, the 5th
        // Friday, the 6th Saturday, the 7th Sunday, the 8th Monday again.
        auto at = [](int day, int hour, int minute) {
            return QDateTime(QDate(2024, 1, day), QTime(hour, minute));
        };

        // No schedule at all: always inside, whatever the clock says.
        QVERIFY(Backend::isWithinSchedule(Backend::Schedule{}, at(6, 3, 0)));

        // A weekday window: the start minute is in, the end minute is out.
        Backend::Schedule weekday;
        weekday.enabled = true;
        QVERIFY(Backend::isWithinSchedule(weekday, at(1, 8, 0)));
        QVERIFY(Backend::isWithinSchedule(weekday, at(1, 17, 59)));
        QVERIFY(!Backend::isWithinSchedule(weekday, at(1, 7, 59)));
        QVERIFY(!Backend::isWithinSchedule(weekday, at(1, 18, 0)));
        QVERIFY(!Backend::isWithinSchedule(weekday, at(6, 12, 0)));

        // Overnight, opened on Friday: after midnight is still Friday's
        // window, and Saturday night is nobody's.
        Backend::Schedule overnight;
        overnight.enabled = true;
        overnight.startMin = 22 * 60;
        overnight.endMin = 2 * 60;
        for (bool &day : overnight.days)
            day = false;
        overnight.days[4] = true; // Friday
        QVERIFY(!Backend::isWithinSchedule(overnight, at(5, 21, 59)));
        QVERIFY(Backend::isWithinSchedule(overnight, at(5, 22, 0)));
        QVERIFY(Backend::isWithinSchedule(overnight, at(6, 1, 30)));
        QVERIFY(!Backend::isWithinSchedule(overnight, at(6, 2, 0)));
        QVERIFY(!Backend::isWithinSchedule(overnight, at(6, 23, 0)));
        QVERIFY(!Backend::isWithinSchedule(overnight, at(4, 23, 0)));

        // The week wraps: a window opened on Sunday is still open in the
        // small hours of Monday, and Monday's own night is shut.
        Backend::Schedule weekWrap = overnight;
        for (bool &day : weekWrap.days)
            day = false;
        weekWrap.days[6] = true; // Sunday
        QVERIFY(Backend::isWithinSchedule(weekWrap, at(7, 23, 0)));
        QVERIFY(Backend::isWithinSchedule(weekWrap, at(8, 1, 0)));
        QVERIFY(!Backend::isWithinSchedule(weekWrap, at(8, 23, 0)));
        QVERIFY(!Backend::isWithinSchedule(weekWrap, at(9, 1, 0)));

        // Equal start and end is the whole of each listed day.
        Backend::Schedule fullDay;
        fullDay.enabled = true;
        fullDay.startMin = fullDay.endMin = 8 * 60;
        for (bool &day : fullDay.days)
            day = false;
        fullDay.days[2] = true; // Wednesday
        QVERIFY(Backend::isWithinSchedule(fullDay, at(3, 0, 0)));
        QVERIFY(Backend::isWithinSchedule(fullDay, at(3, 23, 59)));
        QVERIFY(!Backend::isWithinSchedule(fullDay, at(4, 3, 0)));
    }

    void scheduleAndIntentPersistInSettings() {
        QTemporaryDir dir;
        {
            Backend backend(nullptr, dir.path());
            backend.loadPlaylist();
            QVERIFY(!backend.scheduleEnabled());
            QVERIFY(!backend.signageWanted());
            backend.setScheduleEnabled(true);
            backend.setScheduleStartHour(7);
            backend.setScheduleStartMinute(30);
            backend.setScheduleEndHour(19);
            backend.setScheduleEndMinute(45);
            backend.setScheduleDay(1, false); // Tuesday off
            backend.setScheduleDay(5, true); // Saturday on
            backend.setSignageWanted(true);
        }
        QVERIFY(QFileInfo::exists(dir.filePath("settings.json")));

        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QVERIFY(reloaded.scheduleEnabled());
        QCOMPARE(reloaded.scheduleStartHour(), 7);
        QCOMPARE(reloaded.scheduleStartMinute(), 30);
        QCOMPARE(reloaded.scheduleEndHour(), 19);
        QCOMPARE(reloaded.scheduleEndMinute(), 45);
        QCOMPARE(reloaded.scheduleDays(),
                 QVariantList({true, false, true, true, true, true, false}));
        QVERIFY(reloaded.signageWanted());

        // Out-of-range edits clamp instead of wrapping into another day.
        reloaded.setScheduleStartHour(99);
        QCOMPARE(reloaded.scheduleStartHour(), 23);
        reloaded.setScheduleStartMinute(-5);
        QCOMPARE(reloaded.scheduleStartMinute(), 0);
        reloaded.setScheduleDay(7, true);
        QCOMPARE(reloaded.scheduleDays(), QVariantList({true, false, true, true, true, true, false}));
    }

    void scheduleWaitsOutsideWindowAndPlaysInside() {
        QTemporaryDir dir;
        {
            Backend backend(nullptr, dir.path());
            backend.loadPlaylist();
            backend.addTextSlide("Sale", "Half price today", 6);
        }
        QVERIFY(write(dir.filePath("loop.mp4"), "rendered-loop-bytes"));
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.setTvDescriptionUrl(tv.descriptionUrl());

        // A schedule with no day on is a window that never opens today.
        backend.setScheduleEnabled(true);
        for (int day = 0; day < 7; ++day)
            backend.setScheduleDay(day, false);
        backend.setSignageWanted(true);
        backend.evaluateSchedule();
        QVERIFY(backend.waitingForSchedule());
        QCOMPARE(backend.statusText(), QString("Waiting for the scheduled time."));
        QVERIFY(!tv.actions.contains("Play"));

        // Pressing Start outside the window waits too, and plays nothing.
        backend.startSignage();
        QVERIFY(backend.waitingForSchedule());
        QVERIFY(!tv.actions.contains("Play"));

        // The window opens (no schedule: always inside): the showing
        // starts by itself, with nobody pressing anything again.
        backend.setScheduleEnabled(false);
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.signageActive(), 8000);

        backend.pollNow();
        QTRY_COMPARE_WITH_TIMEOUT(backend.resumePosition(), 83.0, 8000);

        // The window closes: playback stops, but the intent and the
        // saved position survive until the next window.
        backend.setScheduleEnabled(true);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.signageActive(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Stop"), 8000);
        QVERIFY(backend.signageWanted());
        QVERIFY(backend.waitingForSchedule());
        QCOMPARE(backend.resumePosition(), 83.0);

        // A manual stop while waiting withdraws the intent outright.
        backend.stopSignage();
        QVERIFY(!backend.signageWanted());
        QVERIFY(!backend.waitingForSchedule());
    }

    void serviceUnitInstallsWithFakeSystemctl() {
        QTemporaryDir dir;
        const QString systemctl = dir.filePath("systemctl");
        QVERIFY(write(systemctl, "#!/bin/bash\n"
                                 "echo \"$@\" >> '" + dir.path().toUtf8() + "/calls'\n"
                                 "for a in \"$@\"; do\n"
                                 "  if [ \"$a\" = \"is-enabled\" ]; then echo enabled; exit 0; fi\n"
                                 "  if [ \"$a\" = \"is-active\" ]; then echo active; exit 0; fi\n"
                                 "done\n"
                                 "exit 0\n"));
        QFile::setPermissions(systemctl, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        const QString contents = Backend::serviceUnitContents("/usr/bin/loop");
        QVERIFY(contents.contains("ExecStart=/usr/bin/loop play"));
        QVERIFY(contents.contains("Restart=on-failure"));
        QVERIFY(contents.contains("WantedBy=default.target"));

        QString error;
        QVERIFY2(Backend::installServiceUnit(dir.path(), "/usr/bin/loop", systemctl, &error),
                 qPrintable(error));
        const QString unitPath = Backend::serviceUnitPath(dir.path());
        QCOMPARE(unitPath, dir.path() + "/systemd/user/loop.service");
        QVERIFY(QFileInfo::exists(unitPath));
        QFile calls(dir.filePath("calls"));
        QVERIFY(calls.open(QIODevice::ReadOnly));
        const QString callsText = QString::fromUtf8(calls.readAll());
        QVERIFY(callsText.contains("daemon-reload"));
        QVERIFY(callsText.contains("enable --now loop.service"));

        const Backend::ServiceInfo info = Backend::serviceStatus(dir.path(), systemctl);
        QVERIFY(info.installed);
        QVERIFY(info.enabled);
        QVERIFY(info.active);
        QCOMPARE(info.unitPath, unitPath);

        QVERIFY(Backend::uninstallServiceUnit(dir.path(), systemctl, &error));
        QVERIFY(!QFileInfo::exists(unitPath));
        QFile callsAgain(dir.filePath("calls"));
        QVERIFY(callsAgain.open(QIODevice::ReadOnly));
        QVERIFY(QString::fromUtf8(callsAgain.readAll()).contains("disable --now loop.service"));
    }

    void segmentBuildersShapeFfmpegArgs() {
        const QStringList image = Backend::imageSegmentArgs("/x/a.jpg", "/c/seg-0.mp4", 8, 1280, 720);
        QVERIFY(image.join(' ').contains("scale=1280:720:force_original_aspect_ratio=decrease"));
        QVERIFY(image.contains("-loop"));
        const QStringList silent = Backend::videoSegmentArgs("/x/a.mkv", "/c/seg-1.mp4", 0, 1280, 720, false);
        QVERIFY(silent.join(' ').contains("anullsrc"));
        QVERIFY(silent.join(' ').contains("filter_complex"));
        const QStringList voiced = Backend::videoSegmentArgs("/x/a.mp4", "/c/seg-1.mp4", 30, 1920, 1080, true);
        QVERIFY(voiced.contains("-t"));
        QVERIFY(voiced.contains("30"));
        QVERIFY(voiced.contains("aac"));
        const QStringList text = Backend::textSegmentArgs("/c/seg-2.mp4", "/c/t.txt", "/c/b.txt",
                                                          "/f/Bold.ttf", "/f/Regular.ttf", 6, 1280, 720);
        QVERIFY(text.join(' ').contains("drawtext=fontfile=/f/Bold.ttf"));
        QVERIFY(text.join(' ').contains("color=c=0x14171d:s=1280x720:r=30"));
        QCOMPARE(Backend::concatListText({"/c/a'b.mp4"}), QString("file '/c/a'\\''b.mp4'\n"));
        const QStringList rotation = Backend::rotationArgs("/c/loop.mp4", "/c/rotated.mp4", 14.5);
        QVERIFY(rotation.contains("-ss"));
        QVERIFY(rotation.contains("14.500"));
        QVERIFY(rotation.join(' ').contains("concat=n=2:v=1:a=1"));
        QVERIFY(Backend::probeArgs("/x/a.mp4").contains("format=duration"));
    }

    void slideStyleShapesFfmpegArgs() {
        // The defaults are the look every slide had: dark ground, white
        // words at the usual sizes, centered.
        const QStringList plain = Backend::textSegmentArgs("/c/seg-2.mp4", "/c/t.txt", "/c/b.txt",
                                                           "/f/Bold.ttf", "/f/Regular.ttf", 6, 1280, 720);
        const QString plainJoined = plain.join(' ');
        QVERIFY(plainJoined.contains("color=c=0x14171d:s=1280x720:r=30"));
        QCOMPARE(plainJoined.count("fontcolor=0xffffff"), 2);
        QVERIFY(plainJoined.contains(":fontsize=54:"));
        QVERIFY(plainJoined.contains(":fontsize=34:"));
        QVERIFY(plainJoined.contains(":y=(h/2)-110:"));
        QVERIFY(plainJoined.contains(":y=(h/2)+16:"));

        // A styled slide carries its own ground and words into both the
        // color source and the two drawtext filters, sizes scale from the
        // usual ones, and the lower third anchors to the bottom edge.
        const QStringList styled = Backend::textSegmentArgs("/c/seg-2.mp4", "/c/t.txt", "/c/b.txt",
                                                            "/f/Bold.ttf", "/f/Regular.ttf", 6, 1280, 720,
                                                            "#204080", "#ffe040", 150, "lower-third");
        const QString styledJoined = styled.join(' ');
        QVERIFY(styledJoined.contains("color=c=0x204080:s=1280x720:r=30"));
        QCOMPARE(styledJoined.count("fontcolor=0xffe040"), 2);
        QVERIFY(styledJoined.contains(":fontsize=81:"));
        QVERIFY(styledJoined.contains(":fontsize=51:"));
        // Bottom-anchored by each line's own height: the body keeps a
        // scaled margin off the edge, the title stacks above it.
        QVERIFY(styledJoined.contains(":y=h-text_h-159:"));
        QVERIFY(styledJoined.contains(":y=h-text_h-72:"));
        QVERIFY(!styledJoined.contains("(h/2)"));
        // A two-line body lifts the title by the second line's height, so
        // neither line is pushed off the bottom or into the other.
        const QStringList twoLines = Backend::textSegmentArgs("/c/seg-2.mp4", "/c/t.txt", "/c/b.txt",
                                                              "/f/Bold.ttf", "/f/Regular.ttf", 6, 1280, 720,
                                                              "#204080", "#ffe040", 125, "lower-third", 2);
        const QString twoJoined = twoLines.join(' ');
        QVERIFY(twoJoined.contains(":fontsize=68:"));
        QVERIFY(twoJoined.contains(":fontsize=43:"));
        QVERIFY(twoJoined.contains(":y=h-text_h-186:"));
        QVERIFY(twoJoined.contains(":y=h-text_h-60:"));

        // Centered at half size keeps the centered gaps, halved.
        const QStringList small = Backend::textSegmentArgs("/c/seg-2.mp4", "/c/t.txt", "/c/b.txt",
                                                           "/f/Bold.ttf", "/f/Regular.ttf", 6, 1280, 720,
                                                           "#102040", "#ffffff", 50, "center");
        const QString smallJoined = small.join(' ');
        QVERIFY(smallJoined.contains(":fontsize=27:"));
        QVERIFY(smallJoined.contains(":fontsize=17:"));
        QVERIFY(smallJoined.contains(":y=(h/2)-55:"));
        QVERIFY(smallJoined.contains(":y=(h/2)+8:"));

        // Unusable values normalize instead of reaching ffmpeg: colors fall
        // back, the size clamps, and an unknown layout is centered.
        QCOMPARE(Backend::normalizedSlideColor("#FFF", "#000000"), QString("#ffffff"));
        QCOMPARE(Backend::normalizedSlideColor("red", "#000000"), QString("#ff0000"));
        QCOMPARE(Backend::normalizedSlideColor("0x00ff00", "#000000"), QString("#00ff00"));
        QCOMPARE(Backend::normalizedSlideColor("bogus", "#123456"), QString("#123456"));
        QCOMPARE(Backend::normalizedSlideLayout("lower-third"), QString("lower-third"));
        QCOMPARE(Backend::normalizedSlideLayout("bottom"), QString("lower-third"));
        QCOMPARE(Backend::normalizedSlideLayout("sideways"), QString("center"));
        QCOMPARE(Backend::normalizedSlideScale(0), 50);
        QCOMPARE(Backend::normalizedSlideScale(999), 200);
        QCOMPARE(Backend::normalizedSlideScale(100), 100);
        const QStringList rough = Backend::textSegmentArgs("/c/seg-2.mp4", "/c/t.txt", "/c/b.txt",
                                                           "/f/Bold.ttf", "/f/Regular.ttf", 6, 1280, 720,
                                                           "bogus", "also-bogus", 999, "sideways");
        const QString roughJoined = rough.join(' ');
        QVERIFY(roughJoined.contains("color=c=0x14171d:"));
        QCOMPARE(roughJoined.count("fontcolor=0xffffff"), 2);
        QVERIFY(roughJoined.contains(":fontsize=108:"));
        QVERIFY(roughJoined.contains(":y=(h/2)-220:"));
    }

    void slideStylePersistsAndNewSlidesInherit() {
        QTemporaryDir dir;
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        QCOMPARE(backend.lastSlideBackground(), QString("#14171d"));
        QCOMPARE(backend.lastSlideTextColor(), QString("#ffffff"));
        QCOMPARE(backend.lastSlideScale(), 100);
        QCOMPARE(backend.lastSlideLayout(), QString("center"));

        // A slide added with no style keeps the defaults; styling the next
        // one makes its style the one the following slides start from.
        backend.addTextSlide("Plain", "Default look", 5);
        backend.addTextSlide("Promo", "Half price", 5, "#801020", "#FFD9A0", 150, "lower-third");
        backend.addTextSlide("Next", "Inherits promo", 5);
        backend.addClockSlide("HH:mm", "", 5, 0);
        QCOMPARE(backend.items().size(), 4);
        const QVariantMap plain = backend.items().at(0).toMap();
        QCOMPARE(plain.value("slideBackground").toString(), QString("#14171d"));
        QCOMPARE(plain.value("slideTextColor").toString(), QString("#ffffff"));
        QCOMPARE(plain.value("slideScale").toInt(), 100);
        QCOMPARE(plain.value("slideLayout").toString(), QString("center"));
        for (int i = 1; i < 4; ++i) {
            const QVariantMap styled = backend.items().at(i).toMap();
            QCOMPARE(styled.value("slideBackground").toString(), QString("#801020"));
            QCOMPARE(styled.value("slideTextColor").toString(), QString("#ffd9a0"));
            QCOMPARE(styled.value("slideScale").toInt(), 150);
            QCOMPARE(styled.value("slideLayout").toString(), QString("lower-third"));
        }
        QCOMPARE(backend.lastSlideBackground(), QString("#801020"));

        // Restyling is per item: the styled slides keep theirs, and the
        // restyle is now the last style used.
        backend.setItemSlideStyle(0, "#102040", "#ffffff", 75, "center");
        const QVariantMap restyled = backend.items().first().toMap();
        QCOMPARE(restyled.value("slideBackground").toString(), QString("#102040"));
        QCOMPARE(restyled.value("slideScale").toInt(), 75);
        QCOMPARE(backend.items().at(1).toMap().value("slideBackground").toString(), QString("#801020"));
        QCOMPARE(backend.lastSlideBackground(), QString("#102040"));

        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QCOMPARE(reloaded.items().size(), 4);
        QCOMPARE(reloaded.items().at(1).toMap().value("slideScale").toInt(), 150);
        QCOMPARE(reloaded.items().at(1).toMap().value("slideLayout").toString(), QString("lower-third"));
        // The last style survives the restart with its profile, so a slide
        // added now starts from it, not from the defaults.
        QCOMPARE(reloaded.lastSlideBackground(), QString("#102040"));
        reloaded.addTextSlide("After restart", "Still that style", 5);
        QCOMPARE(reloaded.items().last().toMap().value("slideBackground").toString(), QString("#102040"));

        // Editing a slide in place replaces its words and its style, and
        // only a slide of the right kind.
        reloaded.setTextSlide(1, "Promo edited", "Edited body", 9, "#204080", "#ffffff", 125, "center");
        const QVariantMap edited = reloaded.items().at(1).toMap();
        QCOMPARE(edited.value("rawTitle").toString(), QString("Promo edited"));
        QCOMPARE(edited.value("rawText").toString(), QString("Edited body"));
        QCOMPARE(edited.value("duration").toInt(), 9);
        QCOMPARE(edited.value("slideBackground").toString(), QString("#204080"));
        QCOMPARE(edited.value("slideScale").toInt(), 125);
        reloaded.setTextSlide(3, "Nope", "A clock is not text", 5, "#000000", "#ffffff", 100, "center");
        QCOMPARE(reloaded.items().at(3).toMap().value("kind").toString(), QString("clock"));
        QCOMPARE(reloaded.items().at(3).toMap().value("slideBackground").toString(), QString("#801020"));
        reloaded.setClockSlide(1, "HH:mm", "", 5, 0, "#000000", "#ffffff", 100, "center");
        QCOMPARE(reloaded.items().at(1).toMap().value("slideBackground").toString(), QString("#204080"));
        reloaded.setClockSlide(3, "HH:mm:ss", "dddd", 7, 30, "#083020", "#ffffff", 100, "lower-third");
        const QVariantMap clock = reloaded.items().at(3).toMap();
        QCOMPARE(clock.value("timeFormat").toString(), QString("HH:mm:ss"));
        QCOMPARE(clock.value("refresh").toInt(), 30);
        QCOMPARE(clock.value("slideBackground").toString(), QString("#083020"));
        QCOMPARE(clock.value("slideLayout").toString(), QString("lower-third"));

        Backend again(nullptr, dir.path());
        again.loadPlaylist();
        QCOMPARE(again.items().at(1).toMap().value("slideBackground").toString(), QString("#204080"));
        QCOMPARE(again.items().at(3).toMap().value("slideBackground").toString(), QString("#083020"));
        QCOMPARE(again.lastSlideBackground(), QString("#083020"));

        // Bogus values normalize on the way in, to the defaults.
        again.setItemSlideStyle(1, "bogus", "also-bogus", 10, "sideways");
        const QVariantMap bogus = again.items().at(1).toMap();
        QCOMPARE(bogus.value("slideBackground").toString(), QString("#14171d"));
        QCOMPARE(bogus.value("slideTextColor").toString(), QString("#ffffff"));
        QCOMPARE(bogus.value("slideScale").toInt(), 50);
        QCOMPARE(bogus.value("slideLayout").toString(), QString("center"));

        // A playlist with no styles at all loads with the defaults, and a
        // hand-written one with styled slides but no saved last style
        // inherits from its last slide.
        QTemporaryDir oldDir;
        QVERIFY(write(oldDir.filePath("playlist.json"),
                      R"({"items":[{"kind":"text","title":"Old","text":"Body","duration":5}]})"));
        Backend old(nullptr, oldDir.path());
        old.loadPlaylist();
        QCOMPARE(old.items().first().toMap().value("slideBackground").toString(), QString("#14171d"));
        QCOMPARE(old.lastSlideLayout(), QString("center"));

        QTemporaryDir styledDir;
        QVERIFY(write(styledDir.filePath("playlist.json"),
                      R"({"items":[{"kind":"text","title":"A","text":"One","duration":5,"slideBackground":"#111111","slideTextColor":"#eeeeee","slideScale":80,"slideLayout":"center"},{"kind":"text","title":"B","text":"Two","duration":5,"slideBackground":"#222222","slideTextColor":"#dddddd","slideScale":120,"slideLayout":"lower-third"}]})"));
        Backend styled(nullptr, styledDir.path());
        styled.loadPlaylist();
        QCOMPARE(styled.lastSlideBackground(), QString("#222222"));
        QCOMPARE(styled.lastSlideScale(), 120);
        QCOMPARE(styled.lastSlideLayout(), QString("lower-third"));
    }

    void styledSlideRendersItsColorsInALowerThird() {
        QTemporaryDir dir;
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.addTextSlide("Sale", "Half price\ntoday only", 2, "#204080", "#ffffff", 100, "lower-third");
        backend.render();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.rendering() && QFileInfo::exists(dir.filePath("loop.mp4")), 60000);

        // The frame a TV would show: pull it out of the rendered loop the
        // way a manual check would, and read its pixels.
        const QString ffmpeg = QStandardPaths::findExecutable("ffmpeg");
        QVERIFY(!ffmpeg.isEmpty());
        const QString frame = dir.filePath("frame.png");
        QProcess extract;
        extract.setProgram(ffmpeg);
        extract.setArguments({"-y", "-i", dir.filePath("loop.mp4"), "-frames:v", "1", frame});
        extract.start();
        QVERIFY(extract.waitForFinished(30000));
        QCOMPARE(extract.exitCode(), 0);
        const QImage image(frame);
        QVERIFY(!image.isNull());
        QVERIFY(image.width() > 100 && image.height() > 100);
        const auto near = [](const QColor &pixel, const QColor &want) {
            return qAbs(pixel.red() - want.red()) <= 24 && qAbs(pixel.green() - want.green()) <= 24
                   && qAbs(pixel.blue() - want.blue()) <= 24;
        };
        const QColor ground("#204080");
        const QColor words("#ffffff");
        // The ground is the slide's own, at a corner and in the middle —
        // the middle is ground here, which a centered slide would cover
        // with words.
        QVERIFY(near(image.pixelColor(8, 8), ground));
        QVERIFY(near(image.pixelColor(image.width() / 2, image.height() / 2), ground));
        // The words sit in the lower band, centered: some near-white pixel
        // in the bottom stretch, and none in the top half. Both body lines
        // are in that stretch, and the band's bottom margin keeps every
        // glyph off the frame's last rows (a top-anchored band would run
        // the second line off the edge).
        bool wordsLow = false;
        bool wordsHigh = false;
        bool wordsNearBottom = false;
        bool wordsAtEdge = false;
        for (int y = 0; y < image.height(); ++y) {
            for (int x = image.width() / 4; x < image.width() * 3 / 4; ++x) {
                if (!near(image.pixelColor(x, y), words))
                    continue;
                if (y > image.height() * 2 / 3)
                    wordsLow = true;
                else if (y < image.height() / 2)
                    wordsHigh = true;
                if (y > image.height() - 100 && y < image.height() - 40)
                    wordsNearBottom = true;
                if (y > image.height() - 24)
                    wordsAtEdge = true;
            }
        }
        QVERIFY(wordsLow);
        QVERIFY(!wordsHigh);
        QVERIFY(wordsNearBottom);
        QVERIFY(!wordsAtEdge);
    }

    void kenBurnsAndFadeShapeFfmpegArgs() {
        // Zooming in drifts 12% over the item; each direction moves the crop
        // window its own way, and an unknown direction is a zoom in.
        const QString zoomIn = Backend::kenBurnsFilter(1280, 720, 8, "in");
        QVERIFY(zoomIn.contains("scale=2560:1440:force_original_aspect_ratio=decrease"));
        QVERIFY(zoomIn.contains("pad=2560:1440:(ow-iw)/2:(oh-ih)/2"));
        QVERIFY(zoomIn.contains("zoompan=z='1+0.12*on/239':x='(iw-iw/zoom)/2'"));
        QVERIFY(zoomIn.contains(":d=240:fps=30:s=1280x720,format=yuv420p[v]"));
        QVERIFY(Backend::kenBurnsFilter(1280, 720, 8, "out")
                    .contains("zoompan=z='1.12-0.12*on/239':x='(iw-iw/zoom)/2'"));
        QVERIFY(Backend::kenBurnsFilter(1280, 720, 8, "left")
                    .contains("zoompan=z='1.12':x='(iw-iw/zoom)*(1-on/239)'"));
        QVERIFY(Backend::kenBurnsFilter(1280, 720, 8, "right")
                    .contains("zoompan=z='1.12':x='(iw-iw/zoom)*on/239'"));
        QCOMPARE(Backend::kenBurnsFilter(1280, 720, 8, "sideways"), zoomIn);

        const QStringList drift = Backend::imageSegmentArgs("/x/a.jpg", "/c/seg-0.mp4", 8, 1280, 720, true, "out");
        QVERIFY(drift.join(' ').contains("zoompan="));
        QVERIFY(!drift.contains("-loop"));
        QVERIFY(drift.join(' ').contains("anullsrc"));
        QVERIFY(drift.contains("-shortest"));
        const QStringList still = Backend::imageSegmentArgs("/x/a.jpg", "/c/seg-0.mp4", 8, 1280, 720, false, "out");
        QVERIFY(still.contains("-loop"));
        QVERIFY(!still.join(' ').contains("zoompan="));

        // The fade is capped by the shortest item it has to fit inside: the
        // ends give a whole fade, the middle items only half of one each.
        QCOMPARE(Backend::effectiveFadeSeconds({8, 6, 10}, 1.0), 1.0);
        QCOMPARE(Backend::effectiveFadeSeconds({8, 6, 10}, 0.0), 0.0);
        QCOMPARE(Backend::effectiveFadeSeconds({8, 2, 8}, 2.0), 1.0);
        QCOMPARE(Backend::effectiveFadeSeconds({2, 8}, 5.0), 2.0);
        QCOMPARE(Backend::effectiveFadeSeconds({8}, 1.0), 0.0);
        QCOMPARE(Backend::plannedLoopDuration({8, 6, 10}, 1.0), 22.0);
        QCOMPARE(Backend::plannedLoopDuration({8, 6, 10}, 0.0), 24.0);
        QCOMPARE(Backend::plannedLoopDuration({8, 2, 8}, 2.0), 16.0);
        QCOMPARE(Backend::plannedLoopDuration({8}, 1.0), 8.0);

        // Video fades and audio fades land on the same boundaries; offsets
        // walk the chained durations, and the pixel format is forced again
        // after the chain for the Main-profile encoder.
        const QStringList join = Backend::xfadeJoinArgs({"/c/seg-0.mp4", "/c/seg-1.mp4", "/c/seg-2.mp4"},
                                                        {8, 6, 10}, 1.0, "/c/loop.mp4", 1280, 720);
        const QString joined = join.join(' ');
        QVERIFY(join.contains("/c/seg-0.mp4"));
        QVERIFY(join.contains("/c/seg-2.mp4"));
        QVERIFY(joined.contains("xfade=transition=fade:duration=1.000:offset=7.000"));
        QVERIFY(joined.contains("xfade=transition=fade:duration=1.000:offset=12.000"));
        QCOMPARE(joined.count("acrossfade=d=1.000"), 2);
        QCOMPARE(joined.count("aformat=sample_fmts=fltp:channel_layouts=stereo"), 3);
        QVERIFY(joined.contains("[0:v]scale=1280:720:flags=bicubic,fps=30,settb=AVTB,format=yuv420p[v0]"));
        QVERIFY(joined.contains("[xv2]format=yuv420p[v]"));
        QVERIFY(join.contains("[v]"));
        QVERIFY(join.contains("[xa2]"));
        QVERIFY(join.contains("libx264"));
        QVERIFY(join.contains("+faststart"));
        // No second item, no fade requested, or mismatched lists: no join.
        QVERIFY(Backend::xfadeJoinArgs({"/c/seg-0.mp4"}, {8}, 1.0, "/c/loop.mp4", 1280, 720).isEmpty());
        QVERIFY(Backend::xfadeJoinArgs({"/c/a.mp4", "/c/b.mp4"}, {8, 6}, 0.0, "/c/loop.mp4", 1280, 720).isEmpty());
        QVERIFY(Backend::xfadeJoinArgs({"/c/a.mp4", "/c/b.mp4"}, {8}, 1.0, "/c/loop.mp4", 1280, 720).isEmpty());
    }

    void backgroundMixShapesFfmpegArgs() {
        // One second of fade at each edge, halved when the loop is too
        // short for a whole second at both ends.
        QCOMPARE(Backend::backgroundFadeSeconds(20.0), 1.0);
        QCOMPARE(Backend::backgroundFadeSeconds(3.0), 1.0);
        QCOMPARE(Backend::backgroundFadeSeconds(1.2), 0.6);
        QCOMPARE(Backend::backgroundFadeSeconds(0.0), 0.0);
        QCOMPARE(Backend::backgroundFadeSeconds(-4.0), 0.0);

        const QStringList mix = Backend::backgroundMixArgs("/c/joined.mp4", "/m/store music.mp3", 20.0, "/c/out.mp4");
        const QString mixed = mix.join(' ');
        // The track loops until it covers the loop and is trimmed to it,
        // faded at both edges so the wrap never clicks, then mixed under
        // a limiter over the loop's own sound; the video is copied.
        QVERIFY(mix.contains("-stream_loop"));
        QVERIFY(mix.contains("-1"));
        QVERIFY(mix.contains("/m/store music.mp3"));
        QVERIFY(mixed.contains("atrim=0:20.000"));
        QVERIFY(mixed.contains("afade=t=in:st=0:d=1.000"));
        QVERIFY(mixed.contains("afade=t=out:st=19.000:d=1.000"));
        QVERIFY(mixed.contains("amix=inputs=2:duration=first:normalize=0"));
        QVERIFY(mixed.contains("alimiter=limit=0.95"));
        QVERIFY(mix.contains("0:v"));
        QVERIFY(mixed.contains("-c:v copy"));
        QVERIFY(mix.contains("+faststart"));

        const QStringList shortMix = Backend::backgroundMixArgs("/c/joined.mp4", "/m/t.wav", 1.2, "/c/out.mp4");
        QVERIFY(shortMix.join(' ').contains("afade=t=in:st=0:d=0.600"));
        QVERIFY(shortMix.join(' ').contains("afade=t=out:st=0.600:d=0.600"));

        // No track, no loop, or no length: no mix job at all, so a render
        // without a track keeps the old join (and its audio) untouched.
        QVERIFY(Backend::backgroundMixArgs("/c/joined.mp4", "", 20.0, "/c/out.mp4").isEmpty());
        QVERIFY(Backend::backgroundMixArgs("", "/m/t.mp3", 20.0, "/c/out.mp4").isEmpty());
        QVERIFY(Backend::backgroundMixArgs("/c/joined.mp4", "/m/t.mp3", 0.0, "/c/out.mp4").isEmpty());

        QVERIFY(Backend::isAudioPath("/media/store.MP3"));
        QVERIFY(Backend::isAudioPath("/media/store.wav"));
        QVERIFY(Backend::isAudioPath("/media/store.flac"));
        QVERIFY(!Backend::isAudioPath("/media/clip.mp4"));
        QVERIFY(!Backend::isAudioPath("/media/photo.jpg"));
        QVERIFY(!Backend::isAudioPath(""));
        // A video is not a track, and kindForPath still says so: dropping
        // an mp3 in a watch folder must not make it a playlist item.
        QCOMPARE(Backend::kindForPath("/media/store.mp3"), QString());
    }

    void splitLayoutShapesTheFilterGraph() {
        // Geometry: main two thirds (even widths), side the rest, both sizes.
        QCOMPARE(Backend::splitMainWidth(1280), 852);
        QCOMPARE(Backend::splitSideWidth(1280), 428);
        QCOMPARE(Backend::splitMainWidth(1920), 1280);
        QCOMPARE(Backend::splitSideWidth(1920), 640);
        QCOMPARE(Backend::splitMainWidth(0), 0);
        QCOMPARE(Backend::splitSideWidth(-4), 0);

        // Pairing: k-th side with k-th main; the last side stays; none = -1.
        QCOMPARE(Backend::splitSideItemIndex(0, 0), -1);
        QCOMPARE(Backend::splitSideItemIndex(0, 3), 0);
        QCOMPARE(Backend::splitSideItemIndex(2, 3), 2);
        QCOMPARE(Backend::splitSideItemIndex(5, 3), 2);
        QCOMPARE(Backend::splitSideItemIndex(-1, 3), -1);

        // The composite graph: both halves normalised, hstacked, trimmed
        // to the main item's duration, carrying the main's sound.
        const QStringList composite = Backend::splitCompositeArgs("/c/main.mp4", "/c/side.mp4", "/c/split-0.mp4",
                                                                  8.0, 852, 428, 720);
        const QString graph = composite.join(' ');
        QVERIFY(composite.contains("/c/main.mp4"));
        QVERIFY(composite.contains("/c/side.mp4"));
        QVERIFY(graph.contains("[0:v]fps=30,format=yuv420p[left]"));
        QVERIFY(graph.contains("[1:v]fps=30,format=yuv420p[right]"));
        QVERIFY(graph.contains("[left][right]hstack=inputs=2,format=yuv420p[v]"));
        QVERIFY(graph.contains("[0:a]aresample=48000"));
        QVERIFY(composite.contains("-t"));
        QVERIFY(composite.contains("8.000"));
        QVERIFY(graph.contains("libx264"));
        QVERIFY(Backend::splitCompositeArgs("", "/c/side.mp4", "/c/o.mp4", 8, 852, 428, 720).isEmpty());
        QVERIFY(Backend::splitCompositeArgs("/c/main.mp4", "/c/side.mp4", "/c/o.mp4", 0, 852, 428, 720).isEmpty());
        QVERIFY(Backend::splitCompositeArgs("/c/main.mp4", "/c/side.mp4", "/c/o.mp4", 8, 852, 0, 720).isEmpty());

        // Blank strip and side slide share the dark slide background at
        // strip size; full-frame builders are tested above, unchanged.
        const QStringList blank = Backend::sideBlankSegmentArgs("/c/side.mp4", 8, 428, 720);
        QVERIFY(blank.join(' ').contains("color=c=0x14171d:s=428x720:r=30"));
        QVERIFY(blank.join(' ').contains("anullsrc"));
        QVERIFY(Backend::sideBlankSegmentArgs("", 8, 428, 720).isEmpty());
        QVERIFY(Backend::sideBlankSegmentArgs("/c/side.mp4", 0, 428, 720).isEmpty());
        const QStringList side =
            Backend::textSegmentArgs("/c/side.mp4", "/c/t.txt", "/c/b.txt", "/f/Bold.ttf", "/f/Regular.ttf", 8,
                                     Backend::splitSideWidth(1280), 720);
        QVERIFY(side.join(' ').contains("color=c=0x14171d:s=428x720:r=30"));
        QVERIFY(side.join(' ').contains("drawtext=fontfile=/f/Bold.ttf"));
    }

    void splitLayoutAndSideZonesPersistPerProfile() {
        QTemporaryDir dir;
        const QByteArray png = QByteArray::fromBase64(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNgYGD4DwABBAEAX+XDSwAAAABJRU5ErkJggg==");
        QVERIFY(!png.isEmpty());
        FakePicker picker;
        {
            Backend backend(&picker, dir.path());
            backend.loadPlaylist();
            QVERIFY(!backend.splitLayout());
            QVERIFY(write(dir.filePath("a.png"), png));
            picker.select({QUrl::fromLocalFile(dir.filePath("a.png"))});
            QCOMPARE(backend.items().size(), 1);
            backend.addTextSlide("Headline", "Main text", 6);
            backend.addClockSlide("HH:mm", QString(), 8, 0);
            backend.setItemSide(2, true);
            // Media can never leave the main sequence for the strip.
            backend.setItemSide(0, true);
            QCOMPARE(backend.items().at(0).toMap().value("zone").toString(), QStringLiteral("main"));
            QCOMPARE(backend.items().at(1).toMap().value("zone").toString(), QStringLiteral("main"));
            QCOMPARE(backend.items().at(2).toMap().value("zone").toString(), QStringLiteral("side"));
            backend.setSplitLayout(true);
            QVERIFY(backend.splitLayout());
        }
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        QVERIFY(backend.splitLayout());
        QCOMPARE(backend.items().at(2).toMap().value("zone").toString(), QStringLiteral("side"));
        backend.setSplitLayout(false);
        QVERIFY(!backend.splitLayout());
    }

    void splitLayoutRendersMainBesideSideStrip() {
        QVERIFY2(!QStandardPaths::findExecutable("ffmpeg").isEmpty(), "ffmpeg not found");
        QVERIFY2(!QStandardPaths::findExecutable("ffprobe").isEmpty(), "ffprobe not found");
        QTemporaryDir dir;
        const QByteArray png = QByteArray::fromBase64(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNgYGD4DwABBAEAX+XDSwAAAABJRU5ErkJggg==");
        QVERIFY(!png.isEmpty());
        FakePicker picker;
        Backend backend(&picker, dir.path());
        backend.loadPlaylist();
        QVERIFY(write(dir.filePath("a.png"), png));
        picker.select({QUrl::fromLocalFile(dir.filePath("a.png"))});
        QCOMPARE(backend.items().size(), 1);
        backend.setItemDuration(0, 2);
        backend.setSplitLayout(true);
        backend.render();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.rendering() && QFileInfo::exists(dir.filePath("loop.mp4")), 60000);

        QProcess probe;
        probe.setProgram(QStandardPaths::findExecutable("ffprobe"));
        probe.setArguments({"-v", "error", "-show_entries", "stream=width,height", "-show_entries",
                            "format=duration", "-of", "default=noprint_wrappers=1", dir.filePath("loop.mp4")});
        probe.start();
        QVERIFY(probe.waitForFinished(30000));
        QCOMPARE(probe.exitCode(), 0);
        const QString info = QString::fromUtf8(probe.readAllStandardOutput());
        QVERIFY(info.contains("width=1280"));
        QVERIFY(info.contains("height=720"));
        const auto match = QRegularExpression(R"(duration=([\d.]+))").match(info);
        QVERIFY(match.hasMatch());
        const double seconds = match.captured(1).toDouble();
        QVERIFY(seconds > 1.5 && seconds < 2.5);
    }

    void backgroundTrackPersistsPerProfile() {
        QTemporaryDir dir;
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        QVERIFY(backend.backgroundTrack().isEmpty());
        backend.setBackgroundTrack("/media/store.mp3");
        QCOMPARE(backend.backgroundTrack(), QString("/media/store.mp3"));
        // A non-audio path is refused, leaving the track as it was.
        backend.setBackgroundTrack("/media/notes.txt");
        QCOMPARE(backend.backgroundTrack(), QString("/media/store.mp3"));

        const QString counterId = backend.addProfile("Counter");
        QVERIFY(!counterId.isEmpty());
        QVERIFY(backend.backgroundTrack().isEmpty());
        backend.setBackgroundTrack("/media/counter.wav");
        backend.setCurrentProfile("default");
        QCOMPARE(backend.backgroundTrack(), QString("/media/store.mp3"));
        backend.setCurrentProfile(counterId);
        QCOMPARE(backend.backgroundTrack(), QString("/media/counter.wav"));

        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QCOMPARE(reloaded.currentProfileId(), counterId);
        QCOMPARE(reloaded.backgroundTrack(), QString("/media/counter.wav"));
        reloaded.setCurrentProfile("default");
        QCOMPARE(reloaded.backgroundTrack(), QString("/media/store.mp3"));
        // Clearing one profile's track leaves the other's alone.
        reloaded.setCurrentProfile(counterId);
        reloaded.setBackgroundTrack("");
        QVERIFY(reloaded.backgroundTrack().isEmpty());

        Backend again(nullptr, dir.path());
        again.loadPlaylist();
        again.setCurrentProfile(counterId);
        QVERIFY(again.backgroundTrack().isEmpty());
        again.setCurrentProfile("default");
        QCOMPARE(again.backgroundTrack(), QString("/media/store.mp3"));

        // A playlist saved before background tracks existed has none.
        QTemporaryDir oldDir;
        QVERIFY(write(oldDir.filePath("playlist.json"),
                      R"({"items":[{"kind":"text","title":"Old","text":"Body","duration":5}]})"));
        Backend old(nullptr, oldDir.path());
        old.loadPlaylist();
        QVERIFY(old.backgroundTrack().isEmpty());
    }

    void backgroundTrackRendersOverTheLoop() {
        QVERIFY2(!QStandardPaths::findExecutable("ffmpeg").isEmpty(), "ffmpeg not found");
        QVERIFY2(!QStandardPaths::findExecutable("ffprobe").isEmpty(), "ffprobe not found");
        auto run = [](const QString &program, const QStringList &args) {
            QProcess process;
            process.setProgram(QStandardPaths::findExecutable(program));
            process.setArguments(args);
            process.start();
            process.waitForFinished(60000);
            return QString::fromUtf8(process.readAllStandardError())
                   + QString::fromUtf8(process.readAllStandardOutput());
        };
        QTemporaryDir dir;
        const QByteArray png = QByteArray::fromBase64(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNgYGD4DwABBAEAX+XDSwAAAABJRU5ErkJggg==");
        QVERIFY(!png.isEmpty());
        // A one-second tone: shorter than the three-second loop, so the
        // render only covers the loop if the track really loops.
        const QString track = dir.filePath("store-tone.wav");
        run("ffmpeg", {"-y", "-f", "lavfi", "-i", "sine=frequency=440:duration=1", "-c:a", "pcm_s16le", track});
        QVERIFY(QFileInfo::exists(track));

        FakePicker picker;
        Backend backend(&picker, dir.path());
        backend.loadPlaylist();
        QVERIFY(write(dir.filePath("photo.png"), png));
        picker.select({QUrl::fromLocalFile(dir.filePath("photo.png"))});
        QCOMPARE(backend.items().size(), 1);
        backend.setItemDuration(0, 3);
        backend.setBackgroundTrack(track);
        QCOMPARE(backend.backgroundTrack(), track);

        backend.render();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.rendering() && QFileInfo::exists(dir.filePath("loop.mp4")), 60000);
        QVERIFY(backend.statusText() != QString("Rendering failed. Check the files can be read by ffmpeg."));

        const QString loop = dir.filePath("loop.mp4");
        // Still the loop's length, with an audio stream in it.
        const double duration = run("ffprobe", {"-v", "error", "-show_entries", "format=duration", "-of",
                                                "default=noprint_wrappers=1:nokey=1", loop})
                                    .trimmed()
                                    .toDouble();
        QVERIFY2(duration > 2.5 && duration < 3.5, qPrintable(QString("duration %1").arg(duration)));
        const QString probe = run("ffprobe", Backend::probeArgs(loop));
        QVERIFY(probe.contains("codec_type=audio"));
        // And it is no longer the silent track a photo segment carries:
        // the mixed tone measures well above silence.
        const QString measured = run("ffmpeg", {"-i", loop, "-af", "volumedetect", "-f", "null", "-"});
        static const QRegularExpression meanPattern(R"(mean_volume: ([-\d.]+) dB)");
        const auto mean = meanPattern.match(measured);
        QVERIFY2(mean.hasMatch(), qPrintable(measured.right(600)));
        QVERIFY2(mean.captured(1).toDouble() > -50.0, qPrintable(measured.right(600)));
    }

    void transitionSettingsPersistPerPlaylist() {
        QTemporaryDir dir;
        FakePicker picker;
        Backend backend(&picker, dir.path());
        backend.loadPlaylist();
        QCOMPARE(backend.fadeSeconds(), 1.0);
        QVERIFY(backend.kenBurns());
        QVERIFY(write(dir.filePath("photo.jpg"), "not really a jpeg"));
        backend.addMedia();
        picker.select({QUrl::fromLocalFile(dir.filePath("photo.jpg"))});
        backend.addTextSlide("Info", "Welcome", 10);
        QCOMPARE(backend.items().size(), 2);
        QVERIFY(backend.items().first().toMap().value("kenBurns").toBool());
        QCOMPARE(backend.items().first().toMap().value("kenBurnsDirection").toString(), QString("in"));

        backend.setFadeSeconds(2);
        backend.setKenBurns(false);
        backend.setItemKenBurns(0, false);
        backend.setItemKenBurnsDirection(0, "out");
        // A text slide has no photo to move, so its switches are ignored.
        backend.setItemKenBurns(1, false);
        backend.setItemKenBurnsDirection(1, "right");
        QVERIFY(backend.items().at(1).toMap().value("kenBurns").toBool());
        QCOMPARE(backend.items().at(1).toMap().value("kenBurnsDirection").toString(), QString("in"));

        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QCOMPARE(reloaded.fadeSeconds(), 2.0);
        QVERIFY(!reloaded.kenBurns());
        QVERIFY(!reloaded.items().first().toMap().value("kenBurns").toBool());
        QCOMPARE(reloaded.items().first().toMap().value("kenBurnsDirection").toString(), QString("out"));

        reloaded.setFadeSeconds(99);
        QCOMPARE(reloaded.fadeSeconds(), 5.0);
        reloaded.setFadeSeconds(-1);
        QCOMPARE(reloaded.fadeSeconds(), 0.0);
        reloaded.setItemKenBurnsDirection(0, "sideways");
        QCOMPARE(reloaded.items().first().toMap().value("kenBurnsDirection").toString(), QString("in"));
        reloaded.cycleItemKenBurnsDirection(0);
        QCOMPARE(reloaded.items().first().toMap().value("kenBurnsDirection").toString(), QString("out"));

        // A playlist saved before transitions existed loads with the defaults.
        QTemporaryDir oldDir;
        QVERIFY(write(oldDir.filePath("playlist.json"),
                      R"({"items":[{"kind":"text","title":"Old","text":"Body","duration":5}]})"));
        Backend old(nullptr, oldDir.path());
        old.loadPlaylist();
        QCOMPARE(old.fadeSeconds(), 1.0);
        QVERIFY(old.kenBurns());
        QVERIFY(old.items().first().toMap().value("kenBurns").toBool());
        QCOMPARE(old.items().first().toMap().value("kenBurnsDirection").toString(), QString("in"));
    }

    void serverServesRangesAndDlnaHeaders() {
        QTemporaryDir dir;
        const QString path = dir.filePath("loop.mp4");
        QVERIFY(write(path, "0123456789abcdef"));
        LoopServer server;
        QVERIFY(server.start(path, "127.0.0.1"));
        const QUrl url(server.url());
        QVERIFY(url.isValid());

        auto exchange = [&](const QByteArray &request) {
            QTcpSocket socket;
            socket.connectToHost(url.host(), quint16(url.port()));
            if (!socket.waitForConnected(3000))
                return QByteArray();
            QEventLoop loop;
            QTimer::singleShot(8000, &loop, &QEventLoop::quit);
            QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
            socket.write(request);
            loop.exec();
            return socket.readAll();
        };
        const QByteArray ranged = exchange("GET /loop.mp4 HTTP/1.1\r\nHost: x\r\nRange: bytes=4-9\r\n\r\n");
        QVERIFY(ranged.startsWith("HTTP/1.1 206"));
        QVERIFY(ranged.contains("Content-Range: bytes 4-9/16"));
        QVERIFY(ranged.endsWith("456789"));
        const QByteArray head = exchange("HEAD /loop.mp4 HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(head.startsWith("HTTP/1.1 200"));
        QVERIFY(head.contains("contentFeatures.dlna.org: DLNA.ORG_OP=01"));
        QVERIFY(head.contains("Content-Length: 16"));
        const QByteArray missing = exchange("GET /other.mp4 HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(missing.startsWith("HTTP/1.1 404"));
    }

    void loopServerServesEachProfileRoute() {
        QTemporaryDir dir;
        const QString windowPath = dir.filePath("loop.mp4");
        const QString counterPath = dir.filePath("loop-profile-2.mp4");
        QVERIFY(write(windowPath, "0123456789abcdef"));
        QVERIFY(write(counterPath, "ABCDEFGHIJ"));
        LoopServer server;
        QVERIFY(server.serveFile("/loop.mp4", windowPath, "127.0.0.1"));
        QVERIFY(server.serveFile("/loop-profile-2.mp4", counterPath, "127.0.0.1"));
        QVERIFY(server.urlForRoute("/loop.mp4").endsWith("/loop.mp4"));
        QVERIFY(server.urlForRoute("/loop-profile-2.mp4").endsWith("/loop-profile-2.mp4"));
        QVERIFY(server.url().endsWith("/loop.mp4"));

        auto exchange = [&](const QUrl &url, const QByteArray &request) {
            QTcpSocket socket;
            socket.connectToHost(url.host(), quint16(url.port()));
            if (!socket.waitForConnected(3000))
                return QByteArray();
            QEventLoop loop;
            QTimer::singleShot(8000, &loop, &QEventLoop::quit);
            QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
            socket.write(request);
            loop.exec();
            return socket.readAll();
        };

        // Both loops are served at once, each at its own route, with ranges.
        const QUrl windowUrl(server.urlForRoute("/loop.mp4"));
        const QUrl counterUrl(server.urlForRoute("/loop-profile-2.mp4"));
        const QByteArray window = exchange(windowUrl, "GET /loop.mp4 HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(window.startsWith("HTTP/1.1 200"));
        QVERIFY(window.endsWith("0123456789abcdef"));
        const QByteArray counter =
            exchange(counterUrl, "GET /loop-profile-2.mp4 HTTP/1.1\r\nHost: x\r\nRange: bytes=2-5\r\n\r\n");
        QVERIFY(counter.startsWith("HTTP/1.1 206"));
        QVERIFY(counter.contains("Content-Range: bytes 2-5/10"));
        QVERIFY(counter.endsWith("CDEF"));
        const QByteArray missing =
            exchange(counterUrl, "GET /loop-profile-9.mp4 HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(missing.startsWith("HTTP/1.1 404"));

        // Removing one route leaves the other profile serving.
        server.removeRoute("/loop-profile-2.mp4");
        const QByteArray removed =
            exchange(counterUrl, "GET /loop-profile-2.mp4 HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(removed.startsWith("HTTP/1.1 404"));
        const QByteArray still = exchange(windowUrl, "GET /loop.mp4 HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(still.startsWith("HTTP/1.1 200"));

        server.clearRoutes();
        QVERIFY(server.urlForRoute("/loop.mp4").isEmpty());
        const QByteArray gone = exchange(windowUrl, "GET /loop.mp4 HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(gone.startsWith("HTTP/1.1 404"));
    }

    void tvVolumeStateParsesAndPersists() {
        // The wire shapes: volume clamped to 0..100, mute as 1/0.
        QCOMPARE(Backend::normalizedVolume(-5), 0);
        QCOMPARE(Backend::normalizedVolume(42), 42);
        QCOMPARE(Backend::normalizedVolume(150), 100);
        QVERIFY(Backend::setVolumeInner(42).contains("<DesiredVolume>42</DesiredVolume>"));
        QVERIFY(Backend::setVolumeInner(999).contains("<DesiredVolume>100</DesiredVolume>"));
        QVERIFY(Backend::setMuteInner(true).contains("<DesiredMute>1</DesiredMute>"));
        QVERIFY(Backend::setMuteInner(false).contains("<DesiredMute>0</DesiredMute>"));
        QCOMPARE(Backend::volumeFromXml("<CurrentVolume>73</CurrentVolume>"), 73);
        QCOMPARE(Backend::volumeFromXml("<CurrentVolume>140</CurrentVolume>"), 100);
        QCOMPARE(Backend::volumeFromXml("<somethingElse>1</somethingElse>"), -1);
        QVERIFY(Backend::muteFromXml("<CurrentMute>1</CurrentMute>"));
        QVERIFY(Backend::muteFromXml("<CurrentMute>true</CurrentMute>"));
        QVERIFY(!Backend::muteFromXml("<CurrentMute>0</CurrentMute>"));
        QVERIFY(!Backend::muteFromXml("<CurrentMute>false</CurrentMute>"));
        QVERIFY(!Backend::muteFromXml("<CurrentVolume>73</CurrentVolume>"));

        // The envelope names the service it is really talking to.
        const QString envelope = QString::fromUtf8(Backend::soapEnvelope(
            "SetVolume", Backend::setVolumeInner(42), QStringLiteral("urn:schemas-upnp-org:service:RenderingControl:1")));
        QVERIFY(envelope.contains("xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\""));
        QVERIFY(!envelope.contains("AVTransport"));

        // A description offers both control URLs, each under its own path.
        const QByteArray description =
            "<?xml version=\"1.0\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\"><device>"
            "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
            "<friendlyName>Living Room</friendlyName><modelName>UN43NU7100</modelName>"
            "<serviceList><service>"
            "<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
            "<controlURL>/upnp/control/AVTransport1</controlURL></service><service>"
            "<serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>"
            "<controlURL>/upnp/control/RenderingControl1</controlURL>"
            "</service></serviceList></device></root>";
        QString name, model, control, renderingControl;
        QVERIFY(Backend::parseDescription(description, &name, &model, &control, &renderingControl));
        QCOMPARE(name, QString("Living Room"));
        QCOMPARE(control, QString("/upnp/control/AVTransport1"));
        QCOMPARE(renderingControl, QString("/upnp/control/RenderingControl1"));
        // The old three-out form still extracts the transport control.
        QVERIFY(Backend::parseDescription(description, &name, &model, &control));
        QCOMPARE(control, QString("/upnp/control/AVTransport1"));

        // The state itself: set, clamped, saved by description URL, and
        // restored on the next load for the same TV only.
        QTemporaryDir dir;
        const QString url = "http://127.0.0.1:9197/dmr";
        {
            Backend backend(nullptr, dir.path());
            backend.loadPlaylist();
            backend.addTvDescriptionUrl(url);
            QCOMPARE(backend.tvs().first().toMap().value("volume").toInt(), -1);
            backend.setTvVolume(0, 150);
            QCOMPARE(backend.tvs().first().toMap().value("volume").toInt(), 100);
            backend.setTvVolume(0, 42);
            backend.setTvMuted(0, true);
            QCOMPARE(backend.tvs().first().toMap().value("volume").toInt(), 42);
            QVERIFY(backend.tvs().first().toMap().value("muted").toBool());
            backend.setTvMuted(0, false);
            QVERIFY(!backend.tvs().first().toMap().value("muted").toBool());
            backend.setTvMuted(0, true);
        }
        {
            Backend reloaded(nullptr, dir.path());
            reloaded.loadPlaylist();
            reloaded.addTvDescriptionUrl(url);
            QCOMPARE(reloaded.tvs().first().toMap().value("volume").toInt(), 42);
            QVERIFY(reloaded.tvs().first().toMap().value("muted").toBool());
            // A different TV has no saved volume of its own.
            reloaded.addTvDescriptionUrl("http://127.0.0.1:9198/dmr");
            QCOMPARE(reloaded.tvs().at(1).toMap().value("volume").toInt(), -1);
            QVERIFY(!reloaded.tvs().at(1).toMap().value("muted").toBool());
            // Out-of-range rows change nothing.
            reloaded.setTvVolume(9, 10);
            reloaded.setTvMuted(-1, true);
            QCOMPARE(reloaded.tvs().first().toMap().value("volume").toInt(), 42);
        }
    }

    void tvVolumeIsRestoredWhenTheTvReconnects() {
        QTemporaryDir dir;
        {
            Backend setup(nullptr, dir.path());
            setup.loadPlaylist();
            setup.addTextSlide("Sale", "Half price today", 6);
        }
        QVERIFY(write(dir.filePath("loop.mp4"), "rendered-loop-bytes"));
        FakeTv tv;
        QVERIFY(tv.start());
        QCOMPARE(tv.volume, 30);

        // First visit: the TV reports its own volume, the user chooses
        // another, and the choice is heard (and saved) at once.
        {
            Backend backend(nullptr, dir.path());
            backend.loadPlaylist();
            backend.setTvDescriptionUrl(tv.descriptionUrl());
            QTRY_COMPARE_WITH_TIMEOUT(backend.tvs().first().toMap().value("volume").toInt(), 30, 8000);
            backend.setTvVolume(0, 35);
            backend.setTvMuted(0, true);
            QTRY_VERIFY_WITH_TIMEOUT(tv.volume == 35 && tv.muted, 8000);
        }

        // The TV is turned up by hand while Loop is away…
        tv.volume = 77;
        tv.muted = false;
        tv.actions.clear();

        // …and reconnecting puts the saved volume and mute back, before
        // the loop starts.
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.setTvDescriptionUrl(tv.descriptionUrl());
        QCOMPARE(backend.tvs().first().toMap().value("volume").toInt(), 35);
        QVERIFY(backend.tvs().first().toMap().value("muted").toBool());
        backend.startSignage();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.signageActive(), 8000);
        QCOMPARE(tv.volume, 35);
        QVERIFY(tv.muted);
        const int playAt = tv.actions.indexOf("Play");
        QVERIFY(tv.actions.indexOf("SetVolume") >= 0 && tv.actions.indexOf("SetVolume") < playAt);
        QVERIFY(tv.actions.indexOf("SetMute") >= 0 && tv.actions.indexOf("SetMute") < playAt);

        // Moving the slider while signage plays is heard on the TV now.
        backend.setTvVolume(0, 60);
        backend.setTvMuted(0, false);
        QTRY_VERIFY_WITH_TIMEOUT(tv.volume == 60 && !tv.muted, 8000);

        backend.stopSignage();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.signageActive(), 8000);
    }

    void signageCastsToFakeTvAndStops() {
        QTemporaryDir dir;
        {
            Backend backend(nullptr, dir.path());
            backend.loadPlaylist();
            backend.addTextSlide("Sale", "Half price today", 6);
        }
        QVERIFY(write(dir.filePath("loop.mp4"), "rendered-loop-bytes"));
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.setTvDescriptionUrl(tv.descriptionUrl());
        QCOMPARE(backend.chosenCount(), 1);
        backend.startSignage();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.signageActive(), 8000);
        QVERIFY(tv.lastSetBody.contains("&lt;DIDL-Lite"));
        QVERIFY(tv.lastSetBody.contains("/loop.mp4"));

        // A poll while playing remembers the position…
        backend.pollNow();
        QTRY_COMPARE_WITH_TIMEOUT(backend.resumePosition(), 83.0, 8000);
        // …and after a failure the watchdog replays (the served file already
        // starts at the resume offset, so no Seek is ever sent).
        tv.transportState = "STOPPED";
        backend.pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.count("Play") >= 2, 8000);
        QVERIFY(tv.lastSeekTarget.isEmpty());
        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QCOMPARE(reloaded.resumePosition(), 83.0);

        backend.stopSignage();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Stop"), 8000);
        QTRY_VERIFY(!backend.signageActive());
        // A deliberate stop forgets the position: next start is from the top.
        QCOMPARE(backend.resumePosition(), 0.0);

        QString state;
        backend.rendererState(QUrl(tv.descriptionUrl()), [&state](const QString &result) { state = result; });
        QTRY_COMPARE(state, QString("STOPPED"));
        bool stopped = false;
        backend.stopRenderer(QUrl(tv.descriptionUrl()), [&stopped](bool ok) { stopped = ok; });
        QTRY_VERIFY(stopped);
    }

    void profilesMigrateLegacyPlaylistWithoutLoss() {
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("loop.mp4"), "rendered-loop-bytes"));
        const QFileInfo loopInfo(dir.filePath("loop.mp4"));
        QVERIFY(write(dir.filePath("positions.json"),
                      QString("{\"sec\":42,\"duration\":200,\"size\":%1,\"mtime\":%2}")
                          .arg(loopInfo.size())
                          .arg(loopInfo.lastModified().toSecsSinceEpoch())
                          .toUtf8()));
        QVERIFY(write(dir.filePath("playlist.json"),
                      R"({"items":[{"kind":"text","title":"Old","text":"Body","duration":5}],)"
                      R"("fadeSeconds":2,"kenBurns":false})"));

        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        // The one saved playlist becomes Default: items, transition,
        // photo motion, loop file, and saved position all carry over.
        QCOMPARE(backend.profiles().size(), 1);
        QCOMPARE(backend.profiles().first().toMap().value("id").toString(), QString("default"));
        QCOMPARE(backend.profiles().first().toMap().value("name").toString(), QString("Default"));
        QCOMPARE(backend.items().size(), 1);
        QCOMPARE(backend.items().first().toMap().value("title").toString(), QString("Old"));
        QCOMPARE(backend.fadeSeconds(), 2.0);
        QVERIFY(!backend.kenBurns());
        QCOMPARE(backend.profileOutputPath("default"), dir.filePath("loop.mp4"));
        QCOMPARE(backend.renderedPath(), dir.filePath("loop.mp4"));
        QCOMPARE(backend.resumePosition(), 42.0);
        QCOMPARE(backend.resumePositionFor("default"), 42.0);

        // The next save writes the profiles form, and reloads unchanged.
        backend.addTextSlide("New", "Added after migration", 4);
        QFile saved(dir.filePath("playlist.json"));
        QVERIFY(saved.open(QIODevice::ReadOnly));
        const QJsonObject root = QJsonDocument::fromJson(saved.readAll()).object();
        QVERIFY(root.contains("profiles"));
        QVERIFY(!root.contains("items"));
        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QCOMPARE(reloaded.items().size(), 2);
        QCOMPARE(reloaded.resumePositionFor("default"), 42.0);
    }

    void profilesKeepSeparatePlaylistsAndSettings() {
        QTemporaryDir dir;
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.addTextSlide("Window", "Storefront", 6);
        backend.setFadeSeconds(2);

        // Creating a profile switches to it, with fresh settings.
        const QString counterId = backend.addProfile("Counter");
        QVERIFY(!counterId.isEmpty());
        QVERIFY(counterId != "default");
        QCOMPARE(backend.currentProfileId(), counterId);
        QCOMPARE(backend.items().size(), 0);
        QCOMPARE(backend.fadeSeconds(), 1.0);
        QVERIFY(backend.kenBurns());
        backend.addTextSlide("Counter", "Balcony", 4);
        backend.setFadeSeconds(0.5);
        backend.setKenBurns(false);

        // Each profile keeps its own items and its own settings.
        backend.setCurrentProfile("default");
        QCOMPARE(backend.items().size(), 1);
        QCOMPARE(backend.items().first().toMap().value("title").toString(), QString("Window"));
        QCOMPARE(backend.fadeSeconds(), 2.0);
        QVERIFY(backend.kenBurns());
        backend.setCurrentProfile(counterId);
        QCOMPARE(backend.items().first().toMap().value("title").toString(), QString("Counter"));
        QCOMPARE(backend.fadeSeconds(), 0.5);
        QVERIFY(!backend.kenBurns());

        backend.renameProfile(counterId, "Balcony");
        QCOMPARE(backend.currentProfileName(), QString("Balcony"));
        QVERIFY(backend.profileNames().contains("Balcony"));
        QVERIFY(!backend.profileNames().contains("Counter"));

        // A duplicate name is made unique rather than two profiles sharing it.
        const QString duplicateId = backend.addProfile("Balcony");
        QCOMPARE(backend.currentProfileName(), QString("Balcony (2)"));
        backend.removeProfile(duplicateId);
        QCOMPARE(backend.profiles().size(), 2);
        QCOMPARE(backend.currentProfileId(), QString("default"));

        // Names, items, and the current profile persist across a reload.
        backend.setCurrentProfile(counterId);
        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QCOMPARE(reloaded.currentProfileId(), counterId);
        QCOMPARE(reloaded.currentProfileName(), QString("Balcony"));
        QCOMPARE(reloaded.items().first().toMap().value("text").toString(), QString("Balcony"));

        // Deleting a profile leaves the others; the last one cannot go.
        reloaded.removeProfile(counterId);
        QCOMPARE(reloaded.profiles().size(), 1);
        QCOMPARE(reloaded.currentProfileId(), QString("default"));
        QCOMPARE(reloaded.items().first().toMap().value("title").toString(), QString("Window"));
        reloaded.removeProfile("default");
        QCOMPARE(reloaded.profiles().size(), 1);
    }

    void tvProfileAssignmentPersistsByDescriptionUrl() {
        QTemporaryDir dir;
        const QString url = "http://127.0.0.1:9197/dmr";
        QString counterId;
        {
            Backend backend(nullptr, dir.path());
            backend.loadPlaylist();
            counterId = backend.addProfile("Counter");
            backend.addTvDescriptionUrl(url);
            backend.setTvChosen(0, true);
            backend.setTvProfile(0, "default");
            QCOMPARE(backend.tvs().first().toMap().value("profileId").toString(), QString("default"));
            backend.setTvProfile(0, counterId);
            QCOMPARE(backend.tvs().first().toMap().value("profileName").toString(), QString("Counter"));
            // An unknown profile id changes nothing.
            backend.setTvProfile(0, "no-such-profile");
            QCOMPARE(backend.tvs().first().toMap().value("profileId").toString(), counterId);
        }

        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        reloaded.addTvDescriptionUrl(url);
        QCOMPARE(reloaded.tvs().first().toMap().value("profileId").toString(), counterId);
        QCOMPARE(reloaded.tvs().first().toMap().value("profileName").toString(), QString("Counter"));

        // Deleting the assigned profile moves the TV to Default.
        reloaded.removeProfile(counterId);
        QCOMPARE(reloaded.tvs().first().toMap().value("profileId").toString(), QString("default"));
    }

    void signageCastsEachTvItsOwnProfileAndResumesIndependently() {
        QTemporaryDir dir;
        QString counterId;
        QString counterPath;
        {
            Backend setup(nullptr, dir.path());
            setup.loadPlaylist();
            setup.addTextSlide("Window", "Storefront loop", 6);
            counterId = setup.addProfile("Counter");
            setup.addTextSlide("Counter", "Balcony loop", 6);
            counterPath = setup.profileOutputPath(counterId);
        }
        QVERIFY(write(dir.filePath("loop.mp4"), "window-loop-bytes-0123"));
        QVERIFY(write(counterPath, "counter-loop-bytes-0123"));

        FakeTv windowTv;
        FakeTv counterTv;
        QVERIFY(windowTv.start());
        QVERIFY(counterTv.start());
        windowTv.positionSec = 83;
        counterTv.positionSec = 41;

        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.addTvDescriptionUrl(windowTv.descriptionUrl());
        backend.addTvDescriptionUrl(counterTv.descriptionUrl());
        backend.setTvProfile(0, "default");
        backend.setTvProfile(1, counterId);
        QCOMPARE(backend.chosenCount(), 2);

        backend.startSignage();
        QTRY_VERIFY_WITH_TIMEOUT(windowTv.actions.contains("Play"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(counterTv.actions.contains("Play"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.signageActive(), 8000);

        // Each TV was handed its own profile's URL, at the same time.
        QVERIFY(windowTv.lastSetBody.contains("/loop.mp4"));
        QVERIFY(!windowTv.lastSetBody.contains(Backend::routeForProfile(counterId)));
        QVERIFY(counterTv.lastSetBody.contains(Backend::routeForProfile(counterId)));
        QVERIFY(windowTv.lastSetBody != counterTv.lastSetBody);
        QVERIFY(backend.profileServerUrl("default").endsWith("/loop.mp4"));
        QVERIFY(backend.profileServerUrl(counterId).endsWith(Backend::routeForProfile(counterId)));

        // A poll while playing saves each profile's position separately.
        backend.pollNow();
        QTRY_COMPARE_WITH_TIMEOUT(backend.resumePositionFor("default"), 83.0, 8000);
        QTRY_COMPARE_WITH_TIMEOUT(backend.resumePositionFor(counterId), 41.0, 8000);
        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QCOMPARE(reloaded.resumePositionFor("default"), 83.0);
        QCOMPARE(reloaded.resumePositionFor(counterId), 41.0);

        backend.stopSignage();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.signageActive(), 8000);
        QCOMPARE(backend.resumePositionFor("default"), 0.0);
        QCOMPARE(backend.resumePositionFor(counterId), 0.0);
    }

    void profileRendersItsOwnLoopAndCastsIt() {
        QVERIFY2(!QStandardPaths::findExecutable("ffmpeg").isEmpty(), "ffmpeg not found");
        QVERIFY2(!QStandardPaths::findExecutable("ffprobe").isEmpty(), "ffprobe not found");
        QTemporaryDir dir;
        const QByteArray png = QByteArray::fromBase64(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNgYGD4DwABBAEAX+XDSwAAAABJRU5ErkJggg==");
        QVERIFY(!png.isEmpty());
        const QByteArray sentinel = "default-loop-sentinel-bytes";
        QVERIFY(write(dir.filePath("loop.mp4"), sentinel));
        FakePicker picker;
        QString counterId;
        QString counterPath;
        {
            Backend setup(&picker, dir.path());
            setup.loadPlaylist();
            setup.addTextSlide("Window", "Storefront loop", 6);
            counterId = setup.addProfile("Counter");
            QVERIFY(write(dir.filePath("counter.png"), png));
            picker.select({QUrl::fromLocalFile(dir.filePath("counter.png"))});
            QCOMPARE(setup.items().size(), 1);
            setup.setItemDuration(0, 2);
            counterPath = setup.profileOutputPath(counterId);
        }
        QVERIFY(!QFileInfo::exists(counterPath));

        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend(&picker, dir.path());
        backend.loadPlaylist();
        backend.addTvDescriptionUrl(tv.descriptionUrl());
        QCOMPARE(backend.tvs().first().toMap().value("profileId").toString(), counterId);

        // Start renders the assigned profile's loop, leaves Default's
        // alone, and casts the new file at that profile's own route.
        backend.startSignage();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 60000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.signageActive(), 8000);
        QVERIFY(QFileInfo::exists(counterPath));
        QVERIFY(QFileInfo(counterPath).size() > 1000);
        QFile sentinelFile(dir.filePath("loop.mp4"));
        QVERIFY(sentinelFile.open(QIODevice::ReadOnly));
        QCOMPARE(sentinelFile.readAll(), sentinel);
        QVERIFY(tv.lastSetBody.contains(Backend::routeForProfile(counterId)));

        backend.stopSignage();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.signageActive(), 8000);
    }

    void windowProfilesDriveTheUi() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.addTextSlide("Sale", "Half price today", 6);
        FakeTv tv;
        QVERIFY(tv.start());
        backend.addTvDescriptionUrl(tv.descriptionUrl());

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto *profileCombo = item(window->contentItem(), "profileCombo");
        QVERIFY(profileCombo);
        QCOMPARE(profileCombo->property("currentIndex").toInt(), 0);
        QCOMPARE(backend.currentProfileName(), QString("Default"));

        // New profile: the dialog names it, and the window switches to it.
        auto *newButton = item(window->contentItem(), "newProfileButton");
        QVERIFY(newButton);
        QVERIFY(QMetaObject::invokeMethod(newButton, "clicked"));
        auto *dialog = window->findChild<QObject *>("profileDialog");
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *nameField = qobject_cast<QQuickItem *>(window->findChild<QObject *>("profileNameField"));
        QVERIFY(nameField);
        nameField->forceActiveFocus();
        nameField->setProperty("text", "Counter");
        QCOMPARE(backend.profiles().size(), 1);
        QMetaObject::invokeMethod(dialog, "accept");
        QTRY_COMPARE(backend.profiles().size(), 2);
        QTRY_COMPARE(backend.currentProfileName(), QString("Counter"));
        QTRY_COMPARE(profileCombo->property("currentIndex").toInt(), 1);

        // The TV row's profile combo follows the backend assignment and
        // drives it back when its activated signal fires.
        auto *tvCombo = item(window->contentItem(), "tvProfileCombo");
        QVERIFY(tvCombo);
        backend.setTvProfile(0, "default");
        QTRY_COMPARE(tvCombo->property("currentIndex").toInt(), 0);
        QVERIFY(QMetaObject::invokeMethod(tvCombo, "activated", Q_ARG(int, 1)));
        QTRY_COMPARE(backend.tvs().first().toMap().value("profileId").toString(),
                     backend.currentProfileId());

        // Rename through the same dialog, prefilled with the current name.
        auto *renameButton = item(window->contentItem(), "renameProfileButton");
        QVERIFY(renameButton);
        QVERIFY(QMetaObject::invokeMethod(renameButton, "clicked"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_COMPARE(nameField->property("text").toString(), QString("Counter"));
        nameField->setProperty("text", "Balcony");
        QMetaObject::invokeMethod(dialog, "accept");
        QTRY_COMPARE(backend.currentProfileName(), QString("Balcony"));

        // Delete through its confirmation dialog; Default remains.
        auto *deleteButton = item(window->contentItem(), "deleteProfileButton");
        QVERIFY(deleteButton);
        QVERIFY(QMetaObject::invokeMethod(deleteButton, "clicked"));
        auto *deleteDialog = window->findChild<QObject *>("deleteProfileDialog");
        QVERIFY(deleteDialog);
        QTRY_VERIFY(deleteDialog->property("opened").toBool());
        QMetaObject::invokeMethod(deleteDialog, "accept");
        QTRY_COMPARE(backend.profiles().size(), 1);
        QTRY_COMPARE(backend.currentProfileName(), QString("Default"));

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void clockFormatterFormatsTimeDateAndWeekday() {
        const QDateTime when(QDate(2026, 12, 27), QTime(14, 5, 9));
        const QLocale en("en_US");
        const QLocale pt("pt-BR");
        QCOMPARE(Backend::formatClockLine("HH:mm", when, en), QString("14:05"));
        QCOMPARE(Backend::formatClockLine("", when, en), QString());
        QCOMPARE(Backend::formatClockLine("HH:mm 'hours'", when, en), QString("14:05 hours"));
        QCOMPARE(Backend::clockSlideLines("HH:mm", "dddd, d MMMM yyyy", when, en),
                 QStringList({"14:05", "Sunday, 27 December 2026"}));
        QCOMPARE(Backend::clockSlideLines("HH:mm", "dddd, d MMMM yyyy", when, pt),
                 QStringList({"14:05", "domingo, 27 dezembro 2026"}));
        // No formats at all falls back to a plain time; a date-only clock
        // puts the date on the big line.
        QCOMPARE(Backend::clockSlideLines("", "", when, en), QStringList({"14:05", ""}));
        QCOMPARE(Backend::clockSlideLines("", "dddd, d MMMM yyyy", when, en),
                 QStringList({"Sunday, 27 December 2026", ""}));
        QCOMPARE(Backend::expandClockPlaceholders("Open at {time}, {weekday} ({other})", when, en),
                 QString("Open at 14:05, Sunday ({other})"));
        QVERIFY(Backend::containsClockPlaceholder("It is {date}"));
        QVERIFY(!Backend::containsClockPlaceholder("It is today"));
        QCOMPARE(Backend::secondsUntilClockChange("HH:mm", "", when), 51);
        QCOMPARE(Backend::secondsUntilClockChange("HH:mm:ss", "", when), 1);
        QCOMPARE(Backend::secondsUntilClockChange("", "d MMMM yyyy", when), 35691);
        QCOMPARE(Backend::secondsUntilClockChange("'HH:mm'", "", when), -1);
        QCOMPARE(Backend::secondsUntilClockChange("", "", when), -1);
    }

    void clockRefreshDecisionNeedsAChangeAndTheInterval() {
        const QDateTime renderedAt(QDate(2026, 12, 27), QTime(14, 5, 0));
        QVERIFY(!Backend::clockRefreshDue({"14:05"}, {"14:05"}, renderedAt, renderedAt.addSecs(120), 0));
        QVERIFY(Backend::clockRefreshDue({"14:05"}, {"14:06"}, renderedAt, renderedAt.addSecs(30), 0));
        QVERIFY(!Backend::clockRefreshDue({"14:05"}, {"14:06"}, renderedAt, renderedAt.addSecs(30), 60));
        QVERIFY(Backend::clockRefreshDue({"14:05"}, {"14:06"}, renderedAt, renderedAt.addSecs(60), 60));
        // Nothing rendered yet in this session is always due.
        QVERIFY(Backend::clockRefreshDue({}, {"14:06"}, {}, renderedAt, 3600));
    }

    void clockSlidePersistsFormatsAndRefresh() {
        QTemporaryDir dir;
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.addClockSlide("HH:mm", "dddd, d MMMM yyyy", 6, 60);
        backend.addTextSlide("Open", "Today is {weekday}", 8);
        QCOMPARE(backend.items().size(), 2);
        const QVariantMap clock = backend.items().first().toMap();
        QCOMPARE(clock.value("kind").toString(), QString("clock"));
        QCOMPARE(clock.value("timeFormat").toString(), QString("HH:mm"));
        QCOMPARE(clock.value("dateFormat").toString(), QString("dddd, d MMMM yyyy"));
        QCOMPARE(clock.value("refresh").toInt(), 60);
        QCOMPARE(clock.value("duration").toInt(), 6);
        QVERIFY(!clock.value("missing").toBool());
        QVERIFY(!clock.value("title").toString().isEmpty());

        Backend reloaded(nullptr, dir.path());
        reloaded.loadPlaylist();
        QCOMPARE(reloaded.items().size(), 2);
        QCOMPARE(reloaded.items().first().toMap().value("refresh").toInt(), 60);
        QCOMPARE(reloaded.items().at(1).toMap().value("text").toString(), QString("Today is {weekday}"));
    }

    void clockRefreshStagedThenPromotedAtReplay() {
        QTemporaryDir dir;
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        // A seconds clock changes every second, so it is due again as soon
        // as it is rendered — the refresh pipeline's worst case.
        backend.addClockSlide("HH:mm:ss", "", 2, 0);
        backend.render();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.rendering() && QFileInfo::exists(dir.filePath("loop.mp4")), 60000);

        FakeTv tv;
        QVERIFY(tv.start());
        backend.setTvDescriptionUrl(tv.descriptionUrl());
        backend.startSignage();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 60000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.signageActive(), 60000);
        const int playsAfterStart = tv.actions.count("Play");
        // Whatever is serving now is the baseline: startSignage may have
        // re-rendered first because the seconds clock had already ticked.
        QFile beforeFile(dir.filePath("loop.mp4"));
        QVERIFY(beforeFile.open(QIODevice::ReadOnly));
        const QByteArray before = beforeFile.readAll();
        QVERIFY(before.size() > 1000);

        // The refresh renders beside the playing loop: the TV is not
        // interrupted and the served file is still the old one.
        backend.checkClockRefresh();
        QTRY_VERIFY_WITH_TIMEOUT(backend.pendingClockRefresh(), 60000);
        QCOMPARE(tv.actions.count("Play"), playsAfterStart);
        QVERIFY(backend.signageActive());
        QFile currentFile(dir.filePath("loop.mp4"));
        QVERIFY(currentFile.open(QIODevice::ReadOnly));
        QCOMPARE(currentFile.readAll(), before);

        // At the natural replay the staged loop takes over, under a new
        // versioned URL, and the server serves the new file.
        tv.transportState = "STOPPED";
        backend.pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.count("Play") > playsAfterStart, 8000);
        QVERIFY(!backend.pendingClockRefresh());
        QVERIFY(backend.serverUrl().contains(QStringLiteral("?v=")));
        QFile afterFile(dir.filePath("loop.mp4"));
        QVERIFY(afterFile.open(QIODevice::ReadOnly));
        const QByteArray after = afterFile.readAll();
        QVERIFY(after != before);

        const QUrl url(backend.serverUrl());
        QTcpSocket socket;
        socket.connectToHost(url.host(), quint16(url.port()));
        QVERIFY(socket.waitForConnected(3000));
        QEventLoop loop;
        QTimer::singleShot(8000, &loop, &QEventLoop::quit);
        QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
        socket.write("GET " + url.path().toUtf8() + "?" + url.query().toUtf8() + " HTTP/1.1\r\nHost: x\r\n\r\n");
        loop.exec();
        QVERIFY(socket.readAll().endsWith(after));

        backend.stopSignage();
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        // The fake Hyprland lives outside the theme directory, whose changes
        // the Theme also follows.
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        // Once on start, and once more when the event socket connects.
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        // Events arrive in pieces; only a whole configreloaded line counts.
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        // Before the first pick there is no ~/.config/omarchy to watch.
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        // An untranslated counted string falls back to English, with English rules.
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        // en.json is what translators work from: every text the sources
        // translate is in it, as itself or, when counted, as its English
        // plural forms, and nothing else is.
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        // A catalog may lack a string (it shows in English meanwhile), but what
        // it has translates something in en.json, with the same placeholders,
        // and a counted string has every form its language uses.
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            // Some languages reach a form only at a million ("many" in French).
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    // A form other than "other" may say its number in words.
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowLoadsAndAnswersTheKeyboard() {
        // A temp language and theme, so the test never depends on the desktop's.
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        FakePicker picker;
        Backend backend(&picker, dir.path());
        backend.loadPlaylist();
        backend.addTextSlide("Sale", "Half price today", 6);
        QVERIFY(renderTinyLoop(dir.filePath("loop.mp4")));
        backend.loadPlaylist();
        FakeTv tv;
        QVERIFY(tv.start());
        backend.setTvDescriptionUrl(tv.descriptionUrl());

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        // Space starts signage on the fake TV; the caption reads on the accent.
        auto *startButton = item(window->contentItem(), "startButton");
        QVERIFY(startButton);
        QTRY_VERIFY(startButton->property("enabled").toBool());
        QCOMPARE(startButton->property("contentItem").value<QQuickItem *>()->property("color").value<QColor>(),
                 theme.accentForeground());

        // The transition controls follow the backend's playlist settings.
        auto *fadeCombo = item(window->contentItem(), "fadeCombo");
        QVERIFY(fadeCombo);
        QCOMPARE(fadeCombo->property("currentIndex").toInt(), 2);
        auto *kenBurnsCheck = item(window->contentItem(), "kenBurnsCheck");
        QVERIFY(kenBurnsCheck);
        QVERIFY(kenBurnsCheck->property("checked").toBool());
        backend.setFadeSeconds(0);
        QTRY_COMPARE(fadeCombo->property("currentIndex").toInt(), 0);
        backend.setKenBurns(false);
        QTRY_VERIFY(!kenBurnsCheck->property("checked").toBool());
        backend.setFadeSeconds(1);
        backend.setKenBurns(true);

        // The schedule row: the switch lands on the backend, the spins
        // follow it both ways. It goes back off before Space below,
        // because a showing window nobody is inside would wait instead
        // of playing, whatever the clock says when the test runs.
        auto *scheduleCheck = item(window->contentItem(), "scheduleCheck");
        QVERIFY(scheduleCheck);
        QVERIFY(!scheduleCheck->property("checked").toBool());
        QVERIFY(QMetaObject::invokeMethod(scheduleCheck, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(scheduleCheck, "toggled"));
        QTRY_VERIFY(backend.scheduleEnabled());
        auto *startHourCombo = item(window->contentItem(), "scheduleStartHourCombo");
        QVERIFY(startHourCombo);
        QCOMPARE(startHourCombo->property("currentIndex").toInt(), 8);
        backend.setScheduleStartHour(7);
        QTRY_COMPARE(startHourCombo->property("currentIndex").toInt(), 7);
        QVERIFY(QMetaObject::invokeMethod(scheduleCheck, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(scheduleCheck, "toggled"));
        QTRY_VERIFY(!backend.scheduleEnabled());

        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.signageActive(), 8000);

        // Ctrl+T opens the slide dialog; typing into it and accepting adds an item.
        QTest::keyClick(window, Qt::Key_T, Qt::ControlModifier);
        auto *dialog = window->findChild<QObject *>("slideDialog");
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *titleField = qobject_cast<QQuickItem *>(window->findChild<QObject *>("slideTitleField"));
        auto *bodyField = qobject_cast<QQuickItem *>(window->findChild<QObject *>("slideBodyField"));
        QVERIFY(titleField && bodyField);
        titleField->forceActiveFocus();
        for (const QChar c : QString("Hello"))
            QTest::keyClick(window, static_cast<Qt::Key>(c.toUpper().unicode()));
        bodyField->forceActiveFocus();
        for (const QChar c : QString("World"))
            QTest::keyClick(window, static_cast<Qt::Key>(c.toUpper().unicode()));
        QCOMPARE(backend.items().size(), 1);
        QMetaObject::invokeMethod(dialog, "accept");
        QTRY_COMPARE(backend.items().size(), 2);

        // The watch row: Choose folder goes through the picker, and the
        // checkbox turns watching off.
        QVERIFY(QDir(dir.path()).mkpath("watch"));
        auto *watchButton = item(window->contentItem(), "watchFolderButton");
        QVERIFY(watchButton);
        QVERIFY(QMetaObject::invokeMethod(watchButton, "clicked"));
        QTRY_VERIFY(picker.folderOpened);
        picker.selectFolder(dir.filePath("watch"));
        QTRY_COMPARE(backend.watchFolder(), dir.filePath("watch"));
        auto *watchCheck = item(window->contentItem(), "watchFolderCheck");
        QVERIFY(watchCheck);
        QTRY_VERIFY(watchCheck->property("checked").toBool());
        // toggle() alone would not fire `toggled` (that is for real clicks,
        // which offscreen mouse events do not reach): drive both halves.
        QVERIFY(QMetaObject::invokeMethod(watchCheck, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(watchCheck, "toggled"));
        QTRY_VERIFY(!backend.watchFolderEnabled());

        // The background track row: choosing goes through the picker, the
        // label names the file, and Remove clears it again.
        auto *trackButton = item(window->contentItem(), "backgroundTrackButton");
        QVERIFY(trackButton);
        QVERIFY(QMetaObject::invokeMethod(trackButton, "clicked"));
        QTRY_VERIFY(picker.audioOpened);
        picker.selectAudio(dir.filePath("store.mp3"));
        QTRY_COMPARE(backend.backgroundTrack(), dir.filePath("store.mp3"));
        auto *trackLabel = item(window->contentItem(), "backgroundTrackLabel");
        QVERIFY(trackLabel);
        QTRY_VERIFY(trackLabel->property("text").toString().contains("store.mp3"));
        auto *clearTrackButton = item(window->contentItem(), "clearBackgroundTrackButton");
        QVERIFY(clearTrackButton);
        QVERIFY(QMetaObject::invokeMethod(clearTrackButton, "clicked"));
        QTRY_VERIFY(backend.backgroundTrack().isEmpty());

        // The TV's volume slider shows what the TV reported, moving it is
        // heard on the TV, and Mute follows the same way.
        auto *volumeSlider = item(window->contentItem(), "tvVolumeSlider");
        QVERIFY(volumeSlider);
        QTRY_COMPARE(volumeSlider->property("value").toInt(), 30);
        volumeSlider->setProperty("value", 55.0);
        QVERIFY(QMetaObject::invokeMethod(volumeSlider, "moved"));
        QTRY_COMPARE(backend.tvs().first().toMap().value("volume").toInt(), 55);
        QTRY_COMPARE(tv.volume, 55);
        auto *muteCheck = item(window->contentItem(), "tvMuteCheck");
        QVERIFY(muteCheck);
        QVERIFY(QMetaObject::invokeMethod(muteCheck, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(muteCheck, "toggled"));
        QTRY_VERIFY(backend.tvs().first().toMap().value("muted").toBool());
        QTRY_VERIFY(tv.muted);

        auto *stopButton = item(window->contentItem(), "stopButton");
        QVERIFY(stopButton);
        QVERIFY(QMetaObject::invokeMethod(stopButton, "clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(!backend.signageActive(), 8000);

        // Ctrl+Shift+T opens the clock dialog; accepting it adds a clock item
        // carrying the formats as typed. As with '?', the synthetic key
        // event is swallowed by a focus item, so activate the shortcut.
        for (QObject *candidate : window->findChildren<QObject *>()) {
            if (qstrcmp(candidate->metaObject()->className(), "QQuickShortcut") == 0
                && candidate->property("sequence").toString() == "Ctrl+Shift+T")
                QMetaObject::invokeMethod(candidate, "activated");
        }
        auto *clockDialog = window->findChild<QObject *>("clockDialog");
        QVERIFY(clockDialog);
        QTRY_VERIFY(clockDialog->property("opened").toBool());
        auto *timeField = qobject_cast<QQuickItem *>(window->findChild<QObject *>("clockTimeField"));
        auto *dateField = qobject_cast<QQuickItem *>(window->findChild<QObject *>("clockDateField"));
        QVERIFY(timeField && dateField);
        timeField->setProperty("text", "HH:mm:ss");
        dateField->setProperty("text", "dddd");
        QMetaObject::invokeMethod(clockDialog, "accept");
        QTRY_COMPARE(backend.items().size(), 3);
        QCOMPARE(backend.items().last().toMap().value("kind").toString(), QString("clock"));
        QCOMPARE(backend.items().last().toMap().value("timeFormat").toString(), QString("HH:mm:ss"));

        // Slide style: the dialog offers the last style used for the next
        // slide, and accepting it carries the picked style onto the slide.
        backend.addTextSlide("Styled", "Promo", 5, "#204080", "#ffe040", 125, "lower-third");
        QCOMPARE(backend.items().size(), 4);
        for (QObject *candidate : window->findChildren<QObject *>()) {
            if (qstrcmp(candidate->metaObject()->className(), "QQuickShortcut") == 0
                && candidate->property("sequence").toString() == "Ctrl+T")
                QMetaObject::invokeMethod(candidate, "activated");
        }
        auto *styleDialog = window->findChild<QObject *>("slideDialog");
        QVERIFY(styleDialog);
        QTRY_VERIFY(styleDialog->property("opened").toBool());
        auto *styleBackground =
            qobject_cast<QQuickItem *>(window->findChild<QObject *>("slideBackgroundField"));
        auto *styleTextColor =
            qobject_cast<QQuickItem *>(window->findChild<QObject *>("slideTextColorField"));
        auto *styleScale = window->findChild<QObject *>("slideScaleSpin");
        auto *styleLayout = window->findChild<QObject *>("slideLayoutCombo");
        QVERIFY(styleBackground && styleTextColor && styleScale && styleLayout);
        QTRY_COMPARE(styleBackground->property("text").toString(), QString("#204080"));
        QCOMPARE(styleTextColor->property("text").toString(), QString("#ffe040"));
        QCOMPARE(styleScale->property("value").toInt(), 125);
        QCOMPARE(styleLayout->property("currentIndex").toInt(), 1);
        styleBackground->setProperty("text", "#123456");
        styleScale->setProperty("value", 75);
        styleLayout->setProperty("currentIndex", 0);
        titleField->setProperty("text", "Dialog styled");
        bodyField->setProperty("text", "From the dialog");
        QMetaObject::invokeMethod(styleDialog, "accept");
        QTRY_COMPARE(backend.items().size(), 5);
        const QVariantMap styledNew = backend.items().last().toMap();
        QCOMPARE(styledNew.value("slideBackground").toString(), QString("#123456"));
        QCOMPARE(styledNew.value("slideTextColor").toString(), QString("#ffe040"));
        QCOMPARE(styledNew.value("slideScale").toInt(), 75);
        QCOMPARE(styledNew.value("slideLayout").toString(), QString("center"));

        // Edit opens the same dialog on the slide as stored (its title
        // field shows the stored title, not the list's first line), and
        // accepting restyles it in place.
        styleDialog->setProperty("editingIndex", 0);
        QMetaObject::invokeMethod(styleDialog, "open");
        QTRY_VERIFY(styleDialog->property("opened").toBool());
        QTRY_COMPARE(styleBackground->property("text").toString(), QString("#14171d"));
        QCOMPARE(titleField->property("text").toString(), QString("Sale"));
        QCOMPARE(bodyField->property("text").toString(), QString("Half price today"));
        styleBackground->setProperty("text", "#654321");
        styleLayout->setProperty("currentIndex", 1);
        QMetaObject::invokeMethod(styleDialog, "accept");
        QTRY_COMPARE(backend.items().first().toMap().value("slideBackground").toString(), QString("#654321"));
        QCOMPARE(backend.items().first().toMap().value("slideLayout").toString(), QString("lower-third"));
        QCOMPARE(backend.items().first().toMap().value("rawTitle").toString(), QString("Sale"));
        QCOMPARE(backend.items().first().toMap().value("rawText").toString(), QString("Half price today"));

        auto *help = window->findChild<QObject *>("help");
        // The '?' key event is swallowed by a focus item in this window, so
        // activate the shortcut the way `omarchy agent look --keys` does.
        for (QObject *candidate : window->findChildren<QObject *>()) {
            if (qstrcmp(candidate->metaObject()->className(), "QQuickShortcut") == 0
                && candidate->property("sequence").toString() == "?")
                QMetaObject::invokeMethod(candidate, "activated");
        }
        QTRY_VERIFY(help->property("opened").toBool());
        // A Material popup animates out: `opened` drops at once, `visible` after.
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void previewSwapsBetweenEmptyStateAndPlayer() {
        // MediaPlayer.PlaybackState, as an int: stopped, playing, paused.
        const int playingState = 1, pausedState = 2;
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        Backend backend(nullptr, dir.path());
        backend.loadPlaylist();
        backend.addTextSlide("Sale", "Half price today", 6);
        QVERIFY(!backend.previewAvailable());
        QVERIFY(backend.previewUrl().isEmpty());

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));

        // No rendered loop yet: the empty state, and the player is not even
        // created — the Loader only mounts Preview.qml for a current loop.
        auto *empty = item(window->contentItem(), "previewEmpty");
        auto *loader = item(window->contentItem(), "previewLoader");
        QVERIFY(empty && loader);
        QTRY_VERIFY(empty->property("visible").toBool());
        QVERIFY(!loader->property("active").toBool());
        QVERIFY(loader->property("item").isNull());
        QVERIFY(item(window->contentItem(), "previewPlayButton") == nullptr);

        // A real rendered loop, left where render() leaves loop.mp4.
        QVERIFY(renderTinyLoop(dir.filePath("loop.mp4")));
        backend.loadPlaylist();
        QVERIFY(backend.previewAvailable());
        QVERIFY(backend.previewUrl() == QUrl::fromLocalFile(dir.filePath("loop.mp4")));

        QTRY_VERIFY_WITH_TIMEOUT(!empty->property("visible").toBool(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(loader->property("active").toBool() && !loader->property("item").isNull(), 8000);
        auto *playButton = item(window->contentItem(), "previewPlayButton");
        QVERIFY(playButton);
        auto *player = window->findChild<QObject *>("previewPlayer");
        QVERIFY(player);
        QTRY_COMPARE_WITH_TIMEOUT(player->property("playbackState").toInt(), playingState, 8000);
        QTRY_VERIFY(player->property("duration").toLongLong() > 2000);
        QTRY_COMPARE(playButton->property("text").toString(), QString("Pause"));

        // Pause stops it where it is; the button offers Play again.
        QVERIFY(QMetaObject::invokeMethod(playButton, "clicked"));
        QTRY_COMPARE_WITH_TIMEOUT(player->property("playbackState").toInt(), pausedState, 8000);
        QTRY_COMPARE(playButton->property("text").toString(), QString("Play"));

        // Scrubbing the slider seeks the player.
        auto *scrub = item(window->contentItem(), "previewScrub");
        QVERIFY(scrub);
        QTRY_VERIFY(scrub->property("to").toDouble() > 2000);
        scrub->setProperty("value", 2000.0);
        QVERIFY(QMetaObject::invokeMethod(scrub, "moved"));
        QTRY_VERIFY(player->property("position").toLongLong() >= 1500);

        // Play resumes from there.
        QVERIFY(QMetaObject::invokeMethod(playButton, "clicked"));
        QTRY_COMPARE_WITH_TIMEOUT(player->property("playbackState").toInt(), playingState, 8000);

        // Editing the playlist makes the rendered loop stale: the preview
        // goes back to the empty state and the player is unloaded.
        backend.addTextSlide("New", "Changed after rendering", 4);
        QTRY_VERIFY(!backend.previewAvailable());
        QTRY_VERIFY(empty->property("visible").toBool());
        QTRY_VERIFY(loader->property("item").isNull());
        QTRY_VERIFY_WITH_TIMEOUT(item(window->contentItem(), "previewPlayButton") == nullptr, 8000);

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
};

QTEST_MAIN(LoopTests)
#include "loop_tests.moc"
