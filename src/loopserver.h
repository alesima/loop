#pragma once

#include <QByteArray>
#include <QFile>
#include <QMap>
#include <QTcpServer>

class QTcpSocket;

// Serves the one rendered loop file over HTTP with byte ranges, the way the
// Stremio streaming server does — DLNA players ask for ranges and for the
// DLNA content-features header before they will play a remote file.
class LoopServer : public QTcpServer {
    Q_OBJECT

public:
    explicit LoopServer(QObject *parent = nullptr);

    bool start(const QString &filePath, const QString &hostIp);
    void stop();
    bool isServing() const { return isListening(); }
    QString url() const;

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
    QString m_hostIp;
    QMap<QTcpSocket *, Session *> m_sessions;
};
