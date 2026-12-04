#ifndef VPSERVER_LIVEPUSHSERVER_H
#define VPSERVER_LIVEPUSHSERVER_H

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>

#include <functional>

class QWebSocket;
class QWebSocketServer;
class QTimer;

/**
 * @brief 直播状态推送（WebSocket 服务端，基于 QtWebSockets）
 *
 * 之前是手写 RFC6455（握手/帧/ping-pong 约 300 行）。虽然已通过标准库交叉验证，
 * 但分片帧、扩展协商、close 握手这些边界长期要靠自己维护，收益不划算。
 * 现在改成 Qt 官方模块：同样的事件协议，代码量降到 ~110 行。
 *
 * 事件（JSON 文本帧）：
 *   {"event":"snapshot","items":[...]}          连上即发
 *   {"event":"live_started","name","uid","title","author","viewers","hlsUrl"}
 *   {"event":"live_stopped","name"}
 *   {"event":"viewers","name","viewers"}
 */
class LivePushServer : public QObject
{
    Q_OBJECT

public:
    explicit LivePushServer(QObject *parent = nullptr);

    /// 快照由调用方提供（需要查库拿昵称，放在 main 层更合适）
    using SnapshotProvider = std::function<QJsonArray()>;
    void setSnapshotProvider(SnapshotProvider provider) { m_snapshot = std::move(provider); }

    /// 对外地址前缀，用于拼 hlsUrl（与 handleLiveList 保持一致）
    void setPublicBase(const QString &base) { m_publicBase = base; }

    bool start(quint16 port);
    int  clientCount() const { return m_clients.size(); }

public slots:
    void onRoomStarted(const QString &name, qint64 uid, const QString &title);
    void onRoomStopped(const QString &name);
    void onViewersChanged(const QString &name, int viewers);
    void broadcast(const QJsonObject &event);

private:
    void onNewConnection();

    QWebSocketServer *m_server = nullptr;
    QList<QWebSocket *> m_clients;
    QTimer           *m_heartbeat = nullptr;
    QString           m_publicBase;
    SnapshotProvider  m_snapshot;
};

#endif // VPSERVER_LIVEPUSHSERVER_H
