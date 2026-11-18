#include "server.h"
#include "clientsession.h"

#include <QDebug>
#include <QHostAddress>
#include <QTcpSocket>

Server::Server(QObject *parent) :
    QTcpServer(parent)
{
}

bool Server::start(quint16 port)
{
    if (!listen(QHostAddress::Any, port))
    {
        qCritical("[server] listen 0.0.0.0:%d failed: %s", port, qPrintable(errorString()));
        // 最常见的原因是同机已有一个实例在跑（systemd 的常驻服务）。
        // 直接给出两条能照做的出路，省得对着"地址已占用"去猜。
        if (errorString().contains(QStringLiteral("in use"), Qt::CaseInsensitive))
        {
            qCritical("[server] 端口 %d 已被占用。二选一：\n"
                      "  1) 停掉常驻服务：sudo systemctl stop mediaserver\n"
                      "  2) 换端口跑这一份：VP_PORT=9100 VP_AUTH_PORT=8181 ./videopro",
                      port);
        }
        return false;
    }

    qInfo("[server] listening on 0.0.0.0:%d", port);
    return true;
}

void Server::incomingConnection(qintptr socketDescriptor)
{
    QTcpSocket *socket = new QTcpSocket(this);
    if (!socket->setSocketDescriptor(socketDescriptor))
    {
        qWarning("[server] setSocketDescriptor failed: %s",
                 qPrintable(socket->errorString()));
        socket->deleteLater();
        return;
    }

    // 会话接管 socket 的生命周期（构造里会 setParent），这里不再持有指针
    new ClientSession(socket, this);
}
