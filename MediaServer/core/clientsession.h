#ifndef VPSERVER_CLIENTSESSION_H
#define VPSERVER_CLIENTSESSION_H

#include <QObject>
#include <QString>

#include "protocol.h"

class QTcpSocket;

/**
 * @brief 一条 TCP 连接
 *
 * 只负责三件事：收字节、解帧、把整帧交给 router。
 * 不碰 SQL，也不关心业务——这样以后换协议或换传输层时这里不用改。
 */
class ClientSession : public QObject
{
    Q_OBJECT

public:
    explicit ClientSession(QTcpSocket *socket, QObject *parent = nullptr);

    void send(quint16 cmd, const QJsonObject &body);
    void sendRaw(quint16 cmd, const QByteArray &body);

    bool isAuthed() const { return m_uid > 0 && !m_token.isEmpty(); }
    qint64 uid() const { return m_uid; }
    QString token() const { return m_token; }
    void setAuth(qint64 uid, const QString &token);
    void clearAuth();

    /// "ip:port"，日志用
    QString peer() const;

private slots:
    void onReadyRead();
    void onDisconnected();

private:
    QTcpSocket    *m_sock;
    vp::FrameDecoder m_decoder;
    qint64         m_uid;
    QString        m_token;
};

#endif // VPSERVER_CLIENTSESSION_H
