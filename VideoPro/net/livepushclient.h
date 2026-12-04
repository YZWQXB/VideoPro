#ifndef LIVEPUSHCLIENT_H
#define LIVEPUSHCLIENT_H

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>

class QWebSocket;
class QTimer;

/**
 * @brief 直播状态推送客户端（WebSocket）
 *
 * 连上后服务端会先发 snapshot，之后主动推 live_started / live_stopped / viewers。
 * 断线自动重连（5 秒），重连成功后又会收到新快照，所以客户端不需要自己补状态。
 */
class LivePushClient : public QObject
{
    Q_OBJECT

public:
    explicit LivePushClient(QObject *parent = nullptr);
    ~LivePushClient() override;

    /// token 为空时不做任何事（未登录也能看广场，但推送需要身份，避免匿名连接堆积）
    void connectToServer(const QString &host, quint16 port, const QString &token);
    void disconnectFromServer();
    bool isConnected() const;

signals:
    void snapshotReceived(const QJsonArray &rooms);
    void roomStarted(const QJsonObject &room);
    void roomStopped(const QString &name);
    void viewersChanged(const QString &name, int viewers);
    void connectionChanged(bool online);
    /// 服务端以 1008（Policy Violated）关闭：token 失效，别再自动重连了
    void authRejected();

private:
    void handleMessage(const QString &text);
    void scheduleReconnect();

    QWebSocket *m_socket = nullptr;
    QTimer     *m_reconnect = nullptr;
    QString     m_host;
    quint16     m_port = 0;
    QString     m_token;
    bool        m_online = false;
    bool        m_authRejected = false;   ///< 被 1008 拒绝后置位，阻止重连风暴
    QString     m_lastUrl;
    qint64      m_lastAttemptMs = 0;
};

#endif // LIVEPUSHCLIENT_H
