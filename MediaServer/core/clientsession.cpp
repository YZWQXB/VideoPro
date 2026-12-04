#include "clientsession.h"

#include <QDateTime>
#include "router.h"

#include <QDebug>
#include <QHostAddress>
#include <QJsonDocument>
#include <QTcpSocket>

ClientSession::ClientSession(QTcpSocket *socket, QObject *parent) :
    QObject(parent),
    m_sock(socket),
    m_uid(0)
{
    m_sock->setParent(this);
    connect(m_sock, &QTcpSocket::readyRead, this, &ClientSession::onReadyRead);
    connect(m_sock, &QTcpSocket::disconnected, this, &ClientSession::onDisconnected);
    qInfo("[conn] accepted %s", qPrintable(peer()));
}

QString ClientSession::peer() const
{
    return QStringLiteral("%1:%2")
            .arg(m_sock->peerAddress().toString())
            .arg(m_sock->peerPort());
}

qint64 ClientSession::authAgeMs() const
{
    if (m_authAtMs <= 0)
        return -1;
    return QDateTime::currentMSecsSinceEpoch() - m_authAtMs;
}

void ClientSession::setAuth(qint64 uid, const QString &token)
{
    m_uid = uid;
    m_token = token;
    m_authAtMs = QDateTime::currentMSecsSinceEpoch();
}

void ClientSession::clearAuth()
{
    m_uid = 0;
    m_token.clear();
}

void ClientSession::onReadyRead()
{
    const QList<vp::Frame> frames = m_decoder.feed(m_sock->readAll());

    for (const vp::Frame &frame : frames)
        router::dispatch(frame, this);

    // 帧长度非法说明这条连接已经不可信（可能是别的东西连上来了），直接断开
    if (m_decoder.hasError())
    {
        qWarning("[conn] %s protocol error: %s",
                 qPrintable(peer()), qPrintable(m_decoder.errorString()));
        m_sock->disconnectFromHost();
    }
}

void ClientSession::onDisconnected()
{
    qInfo("[conn] closed %s uid=%lld", qPrintable(peer()), static_cast<long long>(m_uid));
    deleteLater();
}

void ClientSession::send(quint16 cmd, const QJsonObject &body)
{
    sendRaw(cmd, QJsonDocument(body).toJson(QJsonDocument::Compact));
}

void ClientSession::sendRaw(quint16 cmd, const QByteArray &body)
{
    if (m_sock->state() != QAbstractSocket::ConnectedState)
        return;
    m_sock->write(vp::encodeRawFrame(cmd, body));
}
