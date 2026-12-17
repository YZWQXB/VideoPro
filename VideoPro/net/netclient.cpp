#include "netclient.h"

#include <QAbstractSocket>
#include <QCryptographicHash>
#include <QDebug>
#include <QJsonArray>
#include <QSettings>
#include <QJsonDocument>
#include <QTcpSocket>

namespace {

/// items 数组 → VideoList；列表/推荐/直播三处回包结构一致，抽出来避免三份拷贝
vp::VideoList parseVideoItems(const QJsonArray &array)
{
    vp::VideoList items;
    items.reserve(array.size());
    for (const QJsonValue &value : array)
    {
        const QJsonObject obj = value.toObject();
        vp::VideoItem item;
        item.id        = static_cast<qint64>(obj.value(QStringLiteral("id")).toDouble());
        item.title     = obj.value(QStringLiteral("title")).toString();
        item.cover     = obj.value(QStringLiteral("cover")).toString();
        item.category  = obj.value(QStringLiteral("category")).toString();
        item.duration  = obj.value(QStringLiteral("duration")).toInt();
        item.views     = obj.value(QStringLiteral("views")).toInt();
        item.author    = obj.value(QStringLiteral("author")).toString();
        item.hlsUrl    = obj.value(QStringLiteral("hlsUrl")).toString();
        item.createdAt = obj.value(QStringLiteral("createdAt")).toString();
        item.live      = obj.value(QStringLiteral("live")).toBool();
        item.description = obj.value(QStringLiteral("description")).toString();
        item.downloadUrl = obj.value(QStringLiteral("downloadUrl")).toString();
        item.status    = obj.value(QStringLiteral("status")).toInt(1);
        item.ownerUid  = static_cast<qint64>(obj.value(QStringLiteral("ownerUid")).toDouble());
        items.append(item);
    }
    return items;
}

} // namespace

NetClient *NetClient::instance()
{
    static NetClient instance;
    return &instance;
}

NetClient::NetClient(QObject *parent) :
    QObject(parent),
    m_socket(new QTcpSocket(this)),
    m_host(QStringLiteral("127.0.0.1")),
    m_port(9000),
    m_manualClose(false),
    m_retry(0)
{
    connect(m_socket, &QTcpSocket::connected, this, &NetClient::onConnected);
    connect(m_socket, &QTcpSocket::disconnected, this, &NetClient::onDisconnected);
    connect(m_socket, &QTcpSocket::readyRead, this, &NetClient::onReadyRead);
    connect(m_socket, QOverload<QAbstractSocket::SocketError>::of(&QTcpSocket::error),
            this, &NetClient::onSocketError);

    // 15 秒一次心跳：登录后保持会话，也能尽早发现服务端挂了
    m_heartbeat.setInterval(15000);
    connect(&m_heartbeat, &QTimer::timeout, this, &NetClient::sendHeartbeat);
    m_heartbeat.start();

    m_reconnect.setSingleShot(true);
    connect(&m_reconnect, &QTimer::timeout, this, [this]() { ensureConnected(); });
}

void NetClient::sendHeartbeat()
{
    if (m_user.token.isEmpty() || !isOnline())
        return;
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    sendFrame(vp::C2S_HEARTBEAT, body);
}

void NetClient::scheduleReconnect()
{
    if (m_manualClose)
        return;

    // 1s → 2s → 4s → 8s → 16s 封顶，避免服务端刚起来就被打爆
    const int delay = qMin(1000 << qMin(m_retry, 4), 16000);
    ++m_retry;
    m_reconnect.start(delay);
    emit netStateChanged(false, QStringLiteral("已断开，%1 秒后重连").arg(delay / 1000));
}

void NetClient::setEndpoint(const QString &host, quint16 port)
{
    if (host == m_host && port == m_port)
        return;

    m_host = host;
    m_port = port;

    // 换地址就断掉旧连接，下次请求会按新地址重连
    if (m_socket->state() != QAbstractSocket::UnconnectedState)
    {
        m_manualClose = true;
        m_socket->abort();
        m_manualClose = false;
    }
    m_pending.clear();
}

QString NetClient::endpointText() const
{
    return QStringLiteral("%1:%2").arg(m_host).arg(m_port);
}

bool NetClient::isOnline() const
{
    return m_socket->state() == QAbstractSocket::ConnectedState;
}

void NetClient::clearSession()
{
    m_user = vp::UserInfo();
}

void NetClient::logout()
{
    // 只发不等回包：登出要"立刻生效"，不能因为网络慢把用户卡在已登录界面。
    // 服务端 handleLogout 删掉 session_token 并 clearAuth，旧 token 随即失效。
    if (!m_user.token.isEmpty() && isOnline())
    {
        QJsonObject body;
        body.insert(QStringLiteral("token"), m_user.token);
        sendFrame(vp::C2S_LOGOUT, body);
        m_socket->flush();
    }
    clearSession();
}

QString NetClient::authKeyOf(const QString &phone, const QString &password)
{
    // 明文密码只在本函数里出现一次，出去的就是摘要
    const QByteArray raw = (phone + QStringLiteral(":") + password).toUtf8();
    return QString::fromLatin1(QCryptographicHash::hash(raw, QCryptographicHash::Sha256).toHex());
}

void NetClient::ensureConnected()
{
    // 正在连接时不要重复 connectToHost，否则会 AbortSocket 掉前一次
    if (m_socket->state() != QAbstractSocket::UnconnectedState)
        return;
    m_socket->connectToHost(m_host, m_port);
}

void NetClient::sendFrame(quint16 cmd, const QJsonObject &body)
{
    const QByteArray frame = vp::encodeFrame(cmd, body);

    if (m_socket->state() == QAbstractSocket::ConnectedState)
    {
        m_socket->write(frame);
        return;
    }

    m_pending.append(frame);
    ensureConnected();
}

void NetClient::sendRawFrame(quint16 cmd, const QByteArray &body)
{
    const QByteArray frame = vp::encodeRawFrame(cmd, body);
    if (m_socket->state() == QAbstractSocket::ConnectedState)
    {
        m_socket->write(frame);
        return;
    }
    m_pending.append(frame);
    ensureConnected();
}

void NetClient::flushPending()
{
    for (const QByteArray &frame : m_pending)
        m_socket->write(frame);
    m_pending.clear();
}

void NetClient::refreshPushTicket()
{
    if (m_user.token.isEmpty())
        return;
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    sendFrame(vp::C2S_PUSH_TICKET, body);
}

void NetClient::login(const QString &phone, const QString &password)
{
    QJsonObject body;
    body.insert(QStringLiteral("phone"), phone);
    body.insert(QStringLiteral("authKey"), authKeyOf(phone, password));
    sendFrame(vp::C2S_LOGIN, body);
}

void NetClient::registerAccount(const QString &phone, const QString &password,
                                const QString &nick)
{
    QJsonObject body;
    body.insert(QStringLiteral("phone"), phone);
    body.insert(QStringLiteral("authKey"), authKeyOf(phone, password));
    if (!nick.isEmpty())
        body.insert(QStringLiteral("nick"), nick);
    sendFrame(vp::C2S_REGISTER, body);
}

void NetClient::fetchVideoList(int page, int size, const QString &keyword,
                               const QString &category)
{
    QJsonObject body;
    body.insert(QStringLiteral("page"), page);
    body.insert(QStringLiteral("size"), size);
    if (!keyword.isEmpty())
        body.insert(QStringLiteral("keyword"), keyword);
    if (!category.isEmpty())
        body.insert(QStringLiteral("category"), category);
    sendFrame(vp::C2S_VIDEO_LIST, body);
}

void NetClient::fetchFailedTasks(int size)
{
    QJsonObject body;
    body.insert(QStringLiteral("page"), 1);
    body.insert(QStringLiteral("size"), size);
    body.insert(QStringLiteral("status"), 2);   // 只看转码失败的
    sendFrame(vp::C2S_VIDEO_LIST, body);
}

void NetClient::retryVideo(qint64 vid, bool precise)
{
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("vid"), static_cast<double>(vid));
    if (precise)
        body.insert(QStringLiteral("precise"), true);
    sendFrame(vp::C2S_VIDEO_RETRY, body);
}

void NetClient::reportView(qint64 vid)
{
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("vid"), static_cast<double>(vid));
    sendFrame(vp::C2S_VIEW_REPORT, body);
}

void NetClient::updateVideo(qint64 vid, const QString &title, const QString &category,
                            const QString &description, int status)
{
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("vid"), static_cast<double>(vid));
    if (!title.isEmpty())
        body.insert(QStringLiteral("title"), title);
    if (!category.isEmpty())
        body.insert(QStringLiteral("category"), category);
    body.insert(QStringLiteral("description"), description);
    if (status >= 0)
        body.insert(QStringLiteral("status"), status);
    sendFrame(vp::C2S_VIDEO_UPDATE, body);
}

void NetClient::deleteVideo(qint64 vid)
{
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("vid"), static_cast<double>(vid));
    sendFrame(vp::C2S_VIDEO_DELETE, body);
}

void NetClient::fetchRecommend(const QList<qint64> &exclude, int size)
{
    QJsonObject body;
    body.insert(QStringLiteral("size"), size);
    if (!exclude.isEmpty())
    {
        QJsonArray array;
        for (qint64 id : exclude)
            array.append(static_cast<double>(id));
        body.insert(QStringLiteral("exclude"), array);
    }
    sendFrame(vp::C2S_RECOMMEND, body);
}

void NetClient::uploadInit(const QString &fileName, qint64 size, int chunkSize,
                           const QString &title, const QString &category)
{
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("file"), fileName);
    body.insert(QStringLiteral("size"), static_cast<double>(size));
    body.insert(QStringLiteral("chunkSize"), chunkSize);
    body.insert(QStringLiteral("title"), title);
    body.insert(QStringLiteral("category"), category);
    sendFrame(vp::C2S_UPLOAD_INIT, body);
}

void NetClient::uploadChunk(const QString &uploadId, int index, const QByteArray &data)
{
    // body = JSON头 + '\n' + 二进制，服务端按第一个换行切分
    QJsonObject head;
    head.insert(QStringLiteral("uploadId"), uploadId);
    head.insert(QStringLiteral("index"), index);
    head.insert(QStringLiteral("size"), data.size());

    QByteArray body = QJsonDocument(head).toJson(QJsonDocument::Compact);
    body.append('\n');
    body.append(data);
    sendRawFrame(vp::C2S_UPLOAD_CHUNK, body);
}

void NetClient::uploadFinish(const QString &uploadId)
{
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("uploadId"), uploadId);
    // 设置里的"精确跳转"开关：开启后服务端会重编码并每 2 秒打关键帧
    QSettings settings(QStringLiteral("VideoPro"), QStringLiteral("client"));
    body.insert(QStringLiteral("precise"),
                settings.value(QStringLiteral("live/precise"), false).toBool());
    sendFrame(vp::C2S_UPLOAD_FINISH, body);
}

void NetClient::fetchFavList(int page, int size)
{
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("page"), page);
    body.insert(QStringLiteral("size"), size);
    sendFrame(vp::C2S_FAV_LIST, body);
}

void NetClient::toggleFav(qint64 vid)
{
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("vid"), static_cast<double>(vid));
    sendFrame(vp::C2S_FAV_TOGGLE, body);
}

void NetClient::reportHistory(qint64 vid, int position)
{
    if (m_user.token.isEmpty() || vid <= 0)
        return;
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("vid"), static_cast<double>(vid));
    body.insert(QStringLiteral("position"), position);
    sendFrame(vp::C2S_HISTORY_REPORT, body);
}

void NetClient::fetchHistoryList(int page, int size)
{
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("page"), page);
    body.insert(QStringLiteral("size"), size);
    sendFrame(vp::C2S_HISTORY_LIST, body);
}

void NetClient::deleteHistory(qint64 vid)
{
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("vid"), static_cast<double>(vid));
    sendFrame(vp::C2S_HISTORY_DELETE, body);
}

void NetClient::liveJoin(const QString &name)
{
    if (m_user.token.isEmpty() || name.isEmpty())
        return;
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("name"), name);
    sendFrame(vp::C2S_LIVE_JOIN, body);
}

void NetClient::liveLeave(const QString &name)
{
    if (m_user.token.isEmpty() || name.isEmpty())
        return;
    QJsonObject body;
    body.insert(QStringLiteral("token"), m_user.token);
    body.insert(QStringLiteral("name"), name);
    sendFrame(vp::C2S_LIVE_LEAVE, body);
}

void NetClient::fetchLiveList()
{
    sendFrame(vp::C2S_LIVE_LIST, QJsonObject());
}

void NetClient::onConnected()
{
    qInfo("[net] connected to %s", qPrintable(endpointText()));
    m_retry = 0;
    m_reconnect.stop();
    flushPending();
    emit netStateChanged(true, QStringLiteral("在线"));
}

void NetClient::onDisconnected()
{
    // 排队中的请求不能在下次重连时"重放"——用户可能已经改了密码或换了账号
    m_pending.clear();

    if (m_manualClose)
        return;

    qWarning("[net] disconnected from %s", qPrintable(endpointText()));
    scheduleReconnect();
}

void NetClient::onSocketError()
{
    if (m_manualClose)
        return;

    qWarning("[net] socket error: %s", qPrintable(m_socket->errorString()));
    emit netStateChanged(false, QStringLiteral("无法连接服务器 %1").arg(endpointText()));
    scheduleReconnect();
}

void NetClient::onReadyRead()
{
    const QList<vp::Frame> frames = m_decoder.feed(m_socket->readAll());

    for (const vp::Frame &frame : frames)
    {
        const QJsonObject body = QJsonDocument::fromJson(frame.body).object();
        const int code = body.value(QStringLiteral("code")).toInt(-1);

        switch (frame.cmd)
        {
        case vp::S2C_LOGIN:
            if (code == vp::ERR_OK)
            {
                m_user.uid   = qint64(body.value(QStringLiteral("uid")).toDouble());
                m_user.nick  = body.value(QStringLiteral("nick")).toString();
                m_user.token = body.value(QStringLiteral("token")).toString();
                m_user.pushStream   = body.value(QStringLiteral("pushStream")).toString();
                m_user.pushToken    = body.value(QStringLiteral("pushToken")).toString();
                m_user.pushUrl      = body.value(QStringLiteral("pushUrl")).toString();
                m_user.pushExpireAt = body.value(QStringLiteral("pushExpireAt")).toString();
                emit loginSucceeded(m_user);
            }
            else
            {
                emit loginFailed(code, humanMessage(code));
            }
            break;

        case vp::S2C_PUSH_TICKET:
            if (code == vp::ERR_OK)
            {
                m_user.pushStream   = body.value(QStringLiteral("pushStream")).toString();
                m_user.pushToken    = body.value(QStringLiteral("pushToken")).toString();
                m_user.pushUrl      = body.value(QStringLiteral("pushUrl")).toString();
                m_user.pushExpireAt = body.value(QStringLiteral("pushExpireAt")).toString();
                emit pushTicketRefreshed(m_user);
            }
            else
            {
                emit socialFailed(code, humanMessage(code));
            }
            break;

        case vp::S2C_VIDEO_LIST:
            if (code == vp::ERR_OK)
            {
                emit videoListReceived(body.value(QStringLiteral("page")).toInt(1),
                                       body.value(QStringLiteral("total")).toInt(0),
                                       parseVideoItems(body.value(QStringLiteral("items")).toArray()));
            }
            else
            {
                emit videoListFailed(code, humanMessage(code));
            }
            break;

        case vp::S2C_VIDEO_UPDATE:
            if (code == vp::ERR_OK)
                emit videoUpdated(parseVideoItems(QJsonArray{body}));
            else
                emit videoOpFailed(code, humanMessage(code));
            break;

        case vp::S2C_VIEW_REPORT:
            if (code == vp::ERR_OK)
                emit viewReported(static_cast<qint64>(body.value(QStringLiteral("vid")).toDouble()),
                                  body.value(QStringLiteral("views")).toInt());
            break;

        case vp::S2C_VIDEO_RETRY:
            if (code == vp::ERR_OK)
                emit videoRetried(static_cast<qint64>(body.value(QStringLiteral("vid")).toDouble()));
            else
                emit videoOpFailed(code, humanMessage(code));
            break;

        case vp::S2C_VIDEO_DELETE:
            if (code == vp::ERR_OK)
                emit videoDeleted(static_cast<qint64>(body.value(QStringLiteral("vid")).toDouble()));
            else
                emit videoOpFailed(code, humanMessage(code));
            break;

        case vp::S2C_RECOMMEND:
            if (code == vp::ERR_OK)
                emit recommendReceived(parseVideoItems(body.value(QStringLiteral("items")).toArray()));
            else
                emit videoListFailed(code, humanMessage(code));
            break;

        case vp::S2C_VIDEO_DETAIL:
            break;

        case vp::S2C_UPLOAD_INIT:
            if (code == vp::ERR_OK)
                emit uploadInited(body.value(QStringLiteral("uploadId")).toString(),
                                  body.value(QStringLiteral("chunkTotal")).toInt(),
                                  body.value(QStringLiteral("chunkDone")).toInt());
            else
                emit uploadFailed(code, humanMessage(code));
            break;

        case vp::S2C_UPLOAD_CHUNK:
            if (code == vp::ERR_OK)
                emit uploadChunkAcked(body.value(QStringLiteral("index")).toInt(),
                                      body.value(QStringLiteral("chunkDone")).toInt());
            else
                emit uploadFailed(code, humanMessage(code));
            break;

        case vp::S2C_UPLOAD_FINISH:
            if (code == vp::ERR_OK)
                emit uploadFinished(static_cast<qint64>(body.value(QStringLiteral("vid")).toDouble()));
            else
                emit uploadFailed(code, humanMessage(code));
            break;

        case vp::S2C_LIVE_JOIN:
        case vp::S2C_LIVE_LEAVE:
            if (code == vp::ERR_OK)
                emit liveViewersChanged(body.value(QStringLiteral("name")).toString(),
                                        body.value(QStringLiteral("viewers")).toInt());
            else if (code != vp::ERR_NOT_FOUND)     // 房间刚好结束不算错误
                emit socialFailed(code, humanMessage(code));
            break;

        case vp::S2C_LIVE_LIST:
        {
            vp::VideoList items;
            const QJsonArray array = body.value(QStringLiteral("items")).toArray();
            for (const QJsonValue &value : array)
            {
                const QJsonObject obj = value.toObject();
                vp::VideoItem item;
                item.title  = obj.value(QStringLiteral("title")).toString();
                item.author = obj.value(QStringLiteral("author")).toString();
                item.hlsUrl = obj.value(QStringLiteral("hlsUrl")).toString();
                item.live   = obj.value(QStringLiteral("live")).toBool();
                items.append(item);
            }
            emit liveListReceived(items);
            break;
        }

        case vp::S2C_HISTORY_DELETE:
            if (code == vp::ERR_OK)
                emit historyDeleted(static_cast<qint64>(body.value(QStringLiteral("vid")).toDouble()));
            else
                emit socialFailed(code, humanMessage(code));
            break;

        case vp::S2C_FAV_LIST:      // 收藏与历史共用同一段解析，靠 cmd 区分
        case vp::S2C_HISTORY_LIST:
        {
            if (code != vp::ERR_OK)
            {
                emit socialFailed(code, humanMessage(code));
                break;
            }
            vp::VideoList items;
            const QJsonArray array = body.value(QStringLiteral("items")).toArray();
            for (const QJsonValue &value : array)
            {
                const QJsonObject obj = value.toObject();
                vp::VideoItem item;
                item.id       = static_cast<qint64>(obj.value(QStringLiteral("id")).toDouble());
                item.title    = obj.value(QStringLiteral("title")).toString();
                item.cover    = obj.value(QStringLiteral("cover")).toString();
                item.duration = obj.value(QStringLiteral("duration")).toInt();
                item.views    = obj.value(QStringLiteral("views")).toInt();
                item.author   = obj.value(QStringLiteral("author")).toString();
                item.hlsUrl   = obj.value(QStringLiteral("hlsUrl")).toString();
                item.position = obj.value(QStringLiteral("position")).toInt();
                // 历史列表带的是 updatedAt，收藏列表没有时间；统一落到 createdAt 字段
                item.createdAt = obj.contains(QStringLiteral("updatedAt"))
                        ? obj.value(QStringLiteral("updatedAt")).toString()
                        : obj.value(QStringLiteral("createdAt")).toString();
                items.append(item);
            }
            emit socialListReceived(frame.cmd == vp::S2C_FAV_LIST ? 0 : 1, items);
            break;
        }

        case vp::S2C_FAV_TOGGLE:
            break;

        case vp::S2C_REGISTER:
            if (code == vp::ERR_OK)
                emit registerSucceeded(qint64(body.value(QStringLiteral("uid")).toDouble()));
            else
                emit registerFailed(code, humanMessage(code));
            break;

        default:
            break;
        }
    }

    if (m_decoder.hasError())
    {
        qWarning("[net] protocol error: %s", qPrintable(m_decoder.errorString()));
        m_socket->abort();
    }
}

QString NetClient::humanMessage(int code)
{
    switch (code)
    {
    case vp::ERR_BAD_PARAM:      return QStringLiteral("请求参数有误");
    case vp::ERR_PHONE_TAKEN:    return QStringLiteral("该手机号已注册");
    case vp::ERR_BAD_CREDENTIAL: return QStringLiteral("账号或密码错误");
    case vp::ERR_TOKEN_INVALID:  return QStringLiteral("登录已过期，请重新登录");
    case vp::ERR_NOT_FOUND:      return QStringLiteral("内容不存在或已下架");
    case vp::ERR_UPLOAD_STATE:   return QStringLiteral("上传状态异常，请重新上传");
    default:                     return QStringLiteral("服务异常（%1），请稍后重试").arg(code);
    }
}
