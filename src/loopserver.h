#pragma once

#include <QByteArray>
#include <QFile>
#include <QMap>
#include <QTcpServer>

class QTcpSocket;

// Serves the rendered loop files over HTTP with byte ranges, the way the
// Stremio streaming server does — DLNA players ask for ranges and for the
// DLNA content-features header before they will play a remote file. Each
// playlist profile is served at its own route, so TVs showing different
// loops are all served by this one listener at the same time.
class LoopServer : public QTcpServer {
    Q_OBJECT

public:
    explicit LoopServer(QObject *parent = nullptr);

    // The original single-file form: serves filePath at /loop.mp4.
    bool start(const QString &filePath, const QString &hostIp);
    // Listen without serving anything yet; serveFile() adds the routes.
    bool start(const QString &hostIp);
    bool serveFile(const QString &route, const QString &filePath, const QString &hostIp);
    void removeRoute(const QString &route);
    void clearRoutes();
    void stop();
    bool isServing() const { return isListening(); }
    QString url() const;
    QString urlForRoute(const QString &route) const;

protected:
    void incomingConnection(qintptr socketDescriptor) override;

private:
    struct Session {
        QByteArray buffer;
        QFile file;
        qint64 remaining = 0;
    };
    void onReadyRead(QTcpSocket *socket);
    void pump(QTcpSocket *socket, Session *session);
    void respond(QTcpSocket *socket, Session *session, const QString &headers);

    QString m_filePath;
    QMap<QString, QString> m_routes; // route ("/loop.mp4", ...) to the file it serves
    QString m_hostIp;
    QMap<QTcpSocket *, Session *> m_sessions;
};
