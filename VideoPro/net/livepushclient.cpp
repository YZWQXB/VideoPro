#include "livepushclient.h"

#include <QDateTime>
#include <QDebug>
#include <QJsonDocument>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>

LivePushClient::LivePushClient(QObject *parent)
    : QObject(parent)
    , m_socket(new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this))
    , m_reconnect(new QTimer(this))
{
    m_reconnect->setSingleShot(true);
    m_reconnect->setInterval(5000);
    connect(m_reconnect, &QTimer::timeout, this, [this]() {
        if (!m_host.isEmpty() && !m_token.isEmpty() && !m_authRejected)
            connectToServer(m_host, m_port, m_token);
    });

    connect(m_socket, &QWebSocket::connected, this, [this]() {
        m_online = true;
        emit connectionChanged(true);
        qInfo("[push] ws connected");
    });

    connect(m_socket, &QWebSocket::disconnected, this, [this]() {
        const bool was = m_online;
        m_online = false;
        if (was)
            emit connectionChanged(false);

        const auto code = m_socket->closeCode();
        qInfo("[push] ws disconnected code=%d reason=%s",
              int(code), qPrintable(m_socket->closeReason()));

        // 1008 = 服务端主动拒绝（token 失效）。此时重连只会无限撞墙，
        // 每 5 秒一次查库，必须停下来等用户重新登录。
        if (code == QWebSocketProtocol::CloseCodePolicyViolated)
        {
            m_authRejected = true;
            m_reconnect->stop();
            qWarning("[push] auth rejected by server, auto-reconnect disabled");
            emit authRejected();
            return;
        }

        scheduleReconnect();
    });

    connect(m_socket, &QWebSocket::textMessageReceived, this, &LivePushClient::handleMessage);

    // 握手失败/网络异常都会走这里；统一按"5 秒后重连"处理，不打搅用户
    connect(m_socket, QOverload<QAbstractSocket::SocketError>::of(&QWebSocket::error),
            this, [this](QAbstractSocket::SocketError) {
                qInfo("[push] ws error: %s", qPrintable(m_socket->errorString()));
                if (!m_authRejected)
                    scheduleReconnect();
            });
}

LivePushClient::~LivePushClient()
{
    m_reconnect->stop();
    m_socket->abort();
}

void LivePushClient::connectToServer(const QString &host, quint16 port, const QString &token)
{
    m_host = host;
    m_port = port;
    m_token = token;
    m_authRejected = false;

    if (host.isEmpty() || port == 0 || token.isEmpty())
        return;
    const QUrl url(QStringLiteral("ws://%1:%2/ws/live?token=%3")
                   .arg(host).arg(port).arg(token));
    // 正在连或已连上就不要再 abort 重开：登录成功可能触发多次，
    // 反复 abort 会出现"连上又断、快照收两遍"的抖动
    if (m_socket->state() == QAbstractSocket::ConnectedState)
        return;
    if (m_socket->state() == QAbstractSocket::ConnectingState && url.toString() == m_lastUrl)
        return;

    // 1 秒内重复调用直接忽略：登录成功可能触发多次回调，
    // 每次 open() 都会发起一次握手，服务端就会看到 2 个连接、事件重复推送。
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - m_lastAttemptMs < 1000 && url.toString() == m_lastUrl)
        return;
    m_lastAttemptMs = now;
    m_lastUrl = url.toString();
    qInfo("[push] connecting %s", qPrintable(m_lastUrl));
    m_socket->open(url);
}

void LivePushClient::disconnectFromServer()
{
    m_reconnect->stop();
    m_token.clear();
    m_socket->close();
}

bool LivePushClient::isConnected() const
{
    return m_online;
}

void LivePushClient::scheduleReconnect()
{
    if (!m_host.isEmpty() && !m_token.isEmpty() && !m_reconnect->isActive())
        m_reconnect->start();
}

void LivePushClient::handleMessage(const QString &text)
{
    const QJsonObject event = QJsonDocument::fromJson(text.toUtf8()).object();
    const QString name = event.value(QStringLiteral("event")).toString();

    qInfo("[push] event=%s", qPrintable(name));
    if (name == QLatin1String("snapshot"))
    {
        emit snapshotReceived(event.value(QStringLiteral("items")).toArray());
    }
    else if (name == QLatin1String("live_started"))
    {
        emit roomStarted(event);
    }
    else if (name == QLatin1String("live_stopped"))
    {
        emit roomStopped(event.value(QStringLiteral("name")).toString());
    }
    else if (name == QLatin1String("viewers"))
    {
        emit viewersChanged(event.value(QStringLiteral("name")).toString(),
                            event.value(QStringLiteral("viewers")).toInt());
    }
}
