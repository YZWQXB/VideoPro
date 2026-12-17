#ifndef NETCLIENT_H
#define NETCLIENT_H

#include <QJsonObject>
#include <QTimer>
#include <QList>
#include <QObject>
#include <QString>

#include "apicontract.h"
#include "protocol.h"

class QTcpSocket;

/**
 * @brief 业务长连接（全局单例）
 *
 * 设计取舍：
 *  - 全应用共用一条 TCP，登录后所有请求复用，避免反复握手；
 *  - socket 是异步的，读回调不阻塞 UI，所以暂时不搬工作线程；
 *  - 连接建立前的请求先进 m_pending，onConnected 时统一 flush，
 *    这样"点登录时服务端刚起来"也能成功，不需要用户再点一次。
 */
class NetClient : public QObject
{
    Q_OBJECT

public:
    static NetClient *instance();

    void setEndpoint(const QString &host, quint16 port);
    QString host() const { return m_host; }
    quint16 port() const { return m_port; }
    QString endpointText() const;

    bool isOnline() const;
    bool isLoggedIn() const { return m_user.uid > 0 && !m_user.token.isEmpty(); }
    vp::UserInfo user() const { return m_user; }
    void clearSession();

    /// 退出登录：在线时先通知服务端吊销 token（C2S_LOGOUT 会删 session_token），
    /// 随后清空本地会话。离线时只清本地，服务端 token 交给过期时间兜底。
    void logout();

    void login(const QString &phone, const QString &password);

    /// 换一张一次性推流凭证（开播过一次后旧凭证已作废，再播前必须调用）
    void refreshPushTicket();
    /// nick 为自定义用户名（2-16 字），注册时一并提交
    void registerAccount(const QString &phone, const QString &password,
                         const QString &nick = QString());

    /// 列表：keyword/category 传空表示不过滤
    void fetchVideoList(int page, int size,
                        const QString &keyword = QString(),
                        const QString &category = QString());

    /// 首页推荐：跨全部分类随机取 size 条，exclude 传上一批 id 保证刷新换一批
    void fetchRecommend(const QList<qint64> &exclude = QList<qint64>(), int size = 6);

    /// 编辑视频：空字符串表示该字段不改；status < 0 表示不改上下架状态
    void updateVideo(qint64 vid, const QString &title, const QString &category,
                     const QString &description, int status = -1);
    /// 删除视频（服务端会连切片/源文件/封面一起清掉）
    void deleteVideo(qint64 vid);
    /// 查转码失败的任务（status=2），用于上传管理页的"失败任务"
    void fetchFailedTasks(int size = 50);
    /// 重试转码（失败任务重新入队）
    /// precise=true 时重编码并强制 2 秒关键帧，跳转更精确（慢）
    void retryVideo(qint64 vid, bool precise = false);
    /// 播放开始时上报观看（服务端 5 分钟内同人同片去重）
    void reportView(qint64 vid);

    // ---- 上传（分片，串行，一片一个 ACK）----
    void uploadInit(const QString &fileName, qint64 size, int chunkSize,
                    const QString &title, const QString &category);
    void uploadChunk(const QString &uploadId, int index, const QByteArray &data);
    void uploadFinish(const QString &uploadId);

    // ---- 收藏与历史 ----
    void fetchFavList(int page, int size);
    void toggleFav(qint64 vid);
    void reportHistory(qint64 vid, int position);
    void fetchHistoryList(int page, int size);
    /// 删除一条观看历史（vid>0）或清空（vid=0）
    void deleteHistory(qint64 vid);

    /// 直播房间列表
    void fetchLiveList();

    /// 进入直播间（观看人数 +1）；name 是流名，可从 hlsUrl 取文件名
    void liveJoin(const QString &name);
    /// 离开直播间（观看人数 -1）
    void liveLeave(const QString &name);

signals:
    void loginSucceeded(const vp::UserInfo &user);
    void pushTicketRefreshed(const vp::UserInfo &user);
    void loginFailed(int code, const QString &message);
    void registerSucceeded(qint64 uid);
    void registerFailed(int code, const QString &message);
    void netStateChanged(bool online, const QString &detail);
    void videoListReceived(int page, int total, const vp::VideoList &items);
    void videoListFailed(int code, const QString &message);
    void recommendReceived(const vp::VideoList &items);
    void videoUpdated(const vp::VideoList &items);   // 复用列表结构，只带 1 条
    void videoDeleted(qint64 vid);
    void videoRetried(qint64 vid);
    /// 观看次数回包：views 是最新值（含未计数的情况）
    void viewReported(qint64 vid, int views);
    void videoOpFailed(int code, const QString &message);

    void uploadInited(const QString &uploadId, int chunkTotal, int chunkDone);
    void uploadChunkAcked(int index, int chunkDone);
    void uploadFinished(qint64 vid);
    void uploadFailed(int code, const QString &message);

    /// kind: 0 = 收藏列表，1 = 观看历史
    void socialListReceived(int kind, const vp::VideoList &items);
    void socialFailed(int code, const QString &message);
    void liveListReceived(const vp::VideoList &items);
    void liveViewersChanged(const QString &name, int viewers);
    void historyDeleted(qint64 vid);

private slots:
    void onConnected();
    void onDisconnected();
    void onReadyRead();
    void onSocketError();

private:
    explicit NetClient(QObject *parent = nullptr);

    void ensureConnected();
    void sendFrame(quint16 cmd, const QJsonObject &body);
    /// body 已经是完整二进制（上传分片用），不再走 JSON 序列化
    void sendRawFrame(quint16 cmd, const QByteArray &body);
    void flushPending();
    void sendHeartbeat();
    void scheduleReconnect();

    static QString authKeyOf(const QString &phone, const QString &password);
    static QString humanMessage(int code);

    QTcpSocket       *m_socket;
    vp::FrameDecoder  m_decoder;
    QList<QByteArray> m_pending;      // 未连上时报文先排队
    QString           m_host;
    quint16           m_port;
    bool              m_manualClose;
    int               m_retry;
    QTimer            m_heartbeat;
    QTimer            m_reconnect;
    vp::UserInfo      m_user;
};

#endif // NETCLIENT_H
