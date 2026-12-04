#include "livepushserver.h"

#include "db/db.h"

#include <QUrlQuery>
#include <QDebug>
#include <QJsonDocument>
#include <QSqlQuery>
#include <QTimer>
#include <QWebSocket>
#include <QWebSocketCorsAuthenticator>
#include <QWebSocketServer>

namespace {
/// 与客户端约定的路径；别的路径一律拒绝，避免别人把这条连接当通用 WS 用
const char *kLivePath = "/ws/live";

/// 复用现有 session_token 表校验（不新增表/字段）。
/// 每次连接只查一次，属于"握手期一次性成本"，不在消息路径上。
bool tokenValid(const QString &token)
{
    if (token.isEmpty())
        return false;

    QSqlQuery query(Db::instance().database());
    query.prepare(QStringLiteral(
                      "SELECT 1 FROM session_token WHERE token = ? AND expire_at > NOW()"));
    query.addBindValue(token);
    return query.exec() && query.next();
}
}

LivePushServer::LivePushServer(QObject *parent)
    : QObject(parent)
    , m_server(new QWebSocketServer(QStringLiteral("videopro-live"),
                                    QWebSocketServer::NonSecureMode, this))
{
    connect(m_server, &QWebSocketServer::newConnection,
            this, &LivePushServer::onNewConnection);

    // 25 秒一次心跳：保活 + 顺手清理半死连接（QtWebSockets 自己会回 pong）
    m_heartbeat = new QTimer(this);
    m_heartbeat->setInterval(25000);
    connect(m_heartbeat, &QTimer::timeout, this, [this]() {
        for (int i = m_clients.size() - 1; i >= 0; --i)
        {
            QWebSocket *client = m_clients.at(i);
            if (client->state() != QAbstractSocket::ConnectedState)
            {
                m_clients.removeAt(i);
                client->deleteLater();
                continue;
            }
            client->ping();
        }
    });
    m_heartbeat->start();
}

bool LivePushServer::start(quint16 port)
{
    if (!m_server->listen(QHostAddress::Any, port))
    {
        qCritical("[push] listen %d failed: %s", int(port),
                  qPrintable(m_server->errorString()));
        return false;
    }
    qInfo("[push] websocket listening on %d (path %s)", int(port), kLivePath);
    return true;
}

void LivePushServer::onNewConnection()
{
    while (QWebSocket *client = m_server->nextPendingConnection())
    {
        // 路径不对直接断开：这条服务只给直播推送用
        if (client->requestUrl().path() != QLatin1String(kLivePath))
        {
            qInfo("[push] reject path %s", qPrintable(client->requestUrl().path()));
            client->close(QWebSocketProtocol::CloseCodePolicyViolated,
                          QStringLiteral("unknown path"));
            client->deleteLater();
            continue;
        }

        // 握手期校验 token：推送内容含他人 uid 与推流凭证，不能匿名订阅
        const QString token = QUrlQuery(client->requestUrl())
                .queryItemValue(QStringLiteral("token"));
        if (!tokenValid(token))
        {
            qInfo("[push] reject unauthenticated connection");
            client->close(QWebSocketProtocol::CloseCodePolicyViolated,
                          QStringLiteral("invalid token"));
            client->deleteLater();
            continue;
        }

        m_clients.append(client);
        qInfo("[push] client connected (%d total)", int(m_clients.size()));

        connect(client, &QWebSocket::disconnected, this, [this, client]() {
            m_clients.removeAll(client);
            client->deleteLater();
            qInfo("[push] client disconnected (%d left)", int(m_clients.size()));
        });

        // 只做服务端推送，客户端上行内容忽略（保留连接即可）
        connect(client, &QWebSocket::textMessageReceived, this,
                [](const QString &) {});

        // 连上立刻给一份快照：客户端不必再发请求就能画出直播广场
        QJsonObject hello;
        hello.insert(QStringLiteral("event"), QStringLiteral("snapshot"));
        hello.insert(QStringLiteral("items"), m_snapshot ? m_snapshot() : QJsonArray());
        client->sendTextMessage(QString::fromUtf8(
                    QJsonDocument(hello).toJson(QJsonDocument::Compact)));
    }
}

void LivePushServer::broadcast(const QJsonObject &event)
{
    if (m_clients.isEmpty())
        return;

    const QString json = QString::fromUtf8(
                QJsonDocument(event).toJson(QJsonDocument::Compact));

    // 遍历副本：sendTextMessage 可能同步触发 disconnected，
    // 那个回调会从 m_clients 里 removeAll 并 deleteLater，直接迭代会踩空。
    const QList<QWebSocket *> targets = m_clients;

    int sent = 0;
    for (QWebSocket *client : targets)
    {
        if (!m_clients.contains(client))
            continue;
        if (client->state() != QAbstractSocket::ConnectedState)
            continue;
        client->sendTextMessage(json);
        ++sent;
    }
    if (sent > 0)
        qInfo("[push] %s -> %d client(s)",
              qPrintable(event.value(QStringLiteral("event")).toString()), sent);
}

void LivePushServer::onRoomStarted(const QString &name, qint64 uid, const QString &title)
{
    QString nick;
    {
        QSqlQuery query(Db::instance().database());
        query.prepare(QStringLiteral("SELECT nick FROM user WHERE id = ?"));
        query.addBindValue(uid);
        if (query.exec() && query.next())
            nick = query.value(0).toString();
    }

    QJsonObject event;
    event.insert(QStringLiteral("event"), QStringLiteral("live_started"));
    event.insert(QStringLiteral("name"), name);
    event.insert(QStringLiteral("uid"), static_cast<double>(uid));
    event.insert(QStringLiteral("title"),
                 title.isEmpty() ? QStringLiteral("%1的直播间").arg(nick.isEmpty() ? QStringLiteral("主播") : nick)
                                 : title);
    event.insert(QStringLiteral("author"), nick.isEmpty() ? QStringLiteral("主播") : nick);
    event.insert(QStringLiteral("viewers"), 0);
    event.insert(QStringLiteral("hlsUrl"),
                 m_publicBase + QStringLiteral("/live-hls/") + name + QStringLiteral(".m3u8"));
    broadcast(event);
}

void LivePushServer::onRoomStopped(const QString &name)
{
    QJsonObject event;
    event.insert(QStringLiteral("event"), QStringLiteral("live_stopped"));
    event.insert(QStringLiteral("name"), name);
    broadcast(event);
}

void LivePushServer::onViewersChanged(const QString &name, int viewers)
{
    QJsonObject event;
    event.insert(QStringLiteral("event"), QStringLiteral("viewers"));
    event.insert(QStringLiteral("name"), name);
    event.insert(QStringLiteral("viewers"), viewers);
    broadcast(event);
}
