#include "loopserver.h"

#include <QFileInfo>
#include <QHostAddress>
#include <QRegularExpression>
#include <QTcpSocket>

LoopServer::LoopServer(QObject *parent) : QTcpServer(parent) {}

namespace {

QString normalizedRoute(const QString &route) {
    return route.startsWith('/') ? route : '/' + route;
}

bool ensureListening(LoopServer *server, QString *hostIp, const QString &requestedHostIp) {
    if (!requestedHostIp.isEmpty())
        *hostIp = requestedHostIp;
    if (server->isListening())
        return true;
    // A stable port, so the one firewall rule the TV needs stays stable too.
    if (server->listen(QHostAddress::AnyIPv4, 18080))
        return true;
    return server->listen(QHostAddress::AnyIPv4, 0);
}

} // namespace

bool LoopServer::start(const QString &filePath, const QString &hostIp) {
    return serveFile(QStringLiteral("/loop.mp4"), filePath, hostIp);
}

bool LoopServer::start(const QString &hostIp) {
    return ensureListening(this, &m_hostIp, hostIp);
}

bool LoopServer::serveFile(const QString &route, const QString &filePath, const QString &hostIp) {
    if (!QFileInfo::exists(filePath))
        return false;
    const QString normalized = normalizedRoute(route);
    m_routes.insert(normalized, filePath);
    if (normalized == QStringLiteral("/loop.mp4"))
        m_filePath = filePath;
    return ensureListening(this, &m_hostIp, hostIp);
}

void LoopServer::removeRoute(const QString &route) {
    // Only the map entry goes: a session already streaming keeps the file
    // it opened, so dropping a stale profile never cuts a playing TV off
    // mid-refresh.
    const QString normalized = normalizedRoute(route);
    m_routes.remove(normalized);
    if (normalized == QStringLiteral("/loop.mp4"))
        m_filePath.clear();
}

void LoopServer::clearRoutes() {
    m_routes.clear();
    m_filePath.clear();
    for (auto it = m_sessions.begin(); it != m_sessions.end(); ++it) {
        it.key()->disconnectFromHost();
        delete it.value();
    }
    m_sessions.clear();
}

void LoopServer::stop() {
    close();
    clearRoutes();
}

QString LoopServer::urlForRoute(const QString &route) const {
    const QString normalized = normalizedRoute(route);
    if (!isListening() || m_hostIp.isEmpty() || !m_routes.contains(normalized))
        return {};
    return "http://" + m_hostIp + ':' + QString::number(serverPort()) + normalized;
}

QString LoopServer::url() const {
    if (m_routes.contains(QStringLiteral("/loop.mp4")))
        return urlForRoute(QStringLiteral("/loop.mp4"));
    if (!m_routes.isEmpty())
        return urlForRoute(m_routes.firstKey());
    return {};
}

void LoopServer::incomingConnection(qintptr socketDescriptor) {
    auto *socket = new QTcpSocket(this);
    if (!socket->setSocketDescriptor(socketDescriptor)) {
        socket->deleteLater();
        return;
    }
    auto *session = new Session();
    m_sessions.insert(socket, session);
    connect(socket, &QTcpSocket::readyRead, this, [this, socket] { onReadyRead(socket); });
    connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
        delete m_sessions.take(socket);
        socket->deleteLater();
    });
    connect(socket, &QTcpSocket::bytesWritten, this, [this, socket] {
        if (auto *session = m_sessions.value(socket))
            pump(socket, session);
    });
}

void LoopServer::onReadyRead(QTcpSocket *socket) {
    Session *session = m_sessions.value(socket);
    if (!session)
        return;
    session->buffer += socket->readAll();
    const int headerEnd = session->buffer.indexOf("\r\n\r\n");
    if (headerEnd < 0)
        return;
    const QString headers = QString::fromUtf8(session->buffer.left(headerEnd));
    session->buffer.clear();
    respond(socket, session, headers);
}

void LoopServer::respond(QTcpSocket *socket, Session *session, const QString &headers) {
    const QStringList lines = headers.split("\r\n");
    const QStringList requestLine = lines.value(0).split(' ');
    const QString method = requestLine.value(0);
    const QString path = requestLine.value(1).split('?').value(0);
    const QString dlnaFeatures = "DLNA.ORG_OP=01;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000";

    auto writeHeaders = [&](int status, const QString &statusText, qint64 length, qint64 rangeStart = 0,
                            qint64 rangeEnd = -1, qint64 total = 0) {
        QString response = "HTTP/1.1 " + QString::number(status) + ' ' + statusText + "\r\n"
                           + "Content-Type: video/mp4\r\n"
                           + "contentFeatures.dlna.org: " + dlnaFeatures + "\r\n"
                           + "Accept-Ranges: bytes\r\n"
                           + "transferMode.dlna.org: Streaming\r\n";
        if (rangeEnd >= 0)
            response += "Content-Range: bytes " + QString::number(rangeStart) + '-'
                        + QString::number(rangeEnd) + '/' + QString::number(total) + "\r\n";
        response += "Content-Length: " + QString::number(length) + "\r\n"
                    + "Connection: close\r\n\r\n";
        socket->write(response.toUtf8());
    };

    const QString filePath = m_routes.value(path, path == "/loop.mp4" ? m_filePath : QString());
    if (filePath.isEmpty() || (method != "GET" && method != "HEAD")) {
        writeHeaders(404, "Not Found", 0);
        socket->disconnectFromHost();
        return;
    }

    session->file.setFileName(filePath);
    if (!session->file.open(QIODevice::ReadOnly)) {
        writeHeaders(500, "Internal Server Error", 0);
        socket->disconnectFromHost();
        return;
    }
    const qint64 total = session->file.size();

    qint64 start = 0;
    qint64 end = total - 1;
    bool partial = false;
    static const QRegularExpression rangePattern(R"(Range:\s*bytes=(\d*)-(\d*))");
    const auto rangeMatch = rangePattern.match(headers);
    if (rangeMatch.hasMatch()) {
        partial = true;
        if (!rangeMatch.captured(1).isEmpty())
            start = rangeMatch.captured(1).toLongLong();
        if (!rangeMatch.captured(2).isEmpty())
            end = rangeMatch.captured(2).toLongLong();
        end = qMin(end, total - 1);
    }
    const qint64 length = qMax<qint64>(0, end - start + 1);
    if (method == "HEAD") {
        writeHeaders(200, "OK", total);
        socket->disconnectFromHost();
        return;
    }
    writeHeaders(partial ? 206 : 200, partial ? "Partial Content" : "OK", length,
                 partial ? start : 0, partial ? end : -1, total);
    session->file.seek(start);
    session->remaining = length;
    pump(socket, session);
}

void LoopServer::pump(QTcpSocket *socket, Session *session) {
    if (session->remaining <= 0) {
        if (session->file.isOpen())
            socket->disconnectFromHost();
        return;
    }
    // Keep the socket buffer shallow; bytesWritten drives the next chunk.
    if (socket->bytesToWrite() > 1 << 20)
        return;
    const QByteArray chunk = session->file.read(qMin<qint64>(65536, session->remaining));
    if (chunk.isEmpty()) {
        socket->disconnectFromHost();
        return;
    }
    session->remaining -= chunk.size();
    socket->write(chunk);
    if (session->remaining == 0)
        socket->disconnectFromHost();
}
