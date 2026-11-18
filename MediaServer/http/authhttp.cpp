#include "authhttp.h"
#include "liveregistry.h"

#include "../db/db.h"

#include <QDebug>
#include <QHostAddress>
#include <QTimer>
#include <QTcpSocket>
#include <QUrl>
#include <QUrlQuery>

namespace {

void writeAndClose(QTcpSocket *socket, int status, const QByteArray &reason)
{
    QByteArray response = "HTTP/1.0 " + QByteArray::number(status) + " " + reason + "\r\n";
    response += "Content-Length: 0\r\n";
    response += "Connection: close\r\n\r\n";
    socket->write(response);
    socket->flush();
    socket->disconnectFromHost();
}

} // namespace

AuthHttp::AuthHttp(QObject *parent) :
    QObject(parent)
{
    connect(&m_server, &QTcpServer::newConnection, this, &AuthHttp::onNewConnection);
}

bool AuthHttp::start(quint16 port)
{
    // 只监听回环地址：这是 nginx 与本机服务之间的内部接口
    if (!m_server.listen(QHostAddress::LocalHost, port))
    {
        qCritical("[authhttp] listen 127.0.0.1:%d failed: %s",
                  port, qPrintable(m_server.errorString()));
        return false;
    }
    qInfo("[authhttp] listening on 127.0.0.1:%d", port);
    return true;
}

void AuthHttp::onNewConnection()
{
    while (m_server.hasPendingConnections())
        handleSocket(m_server.nextPendingConnection());
}

void AuthHttp::handleSocket(QTcpSocket *socket)
{
    auto *buffer = new QByteArray;
    connect(socket, &QTcpSocket::destroyed, socket, [buffer]() { delete buffer; });

    // nginx 的回调：GET 参数在 URL 上，POST 参数在 form body 里（nginx-rtmp 默认用 POST）
    connect(socket, &QTcpSocket::readyRead, socket, [this, socket, buffer]() {
        buffer->append(socket->readAll());

        const int headerEnd = buffer->indexOf("\r\n\r\n");
        if (headerEnd < 0)
            return;

        // POST 要等 body 收全，按 Content-Length 判断
        QByteArray header = buffer->left(headerEnd);
        int contentLength = 0;
        for (const QByteArray &line : header.split('\n'))
        {
            if (line.toLower().startsWith("content-length:"))
                contentLength = line.mid(15).trimmed().toInt();
        }
        const QByteArray body = buffer->mid(headerEnd + 4);
        if (body.size() < contentLength)
            return;   // body 还没收全，等下一次 readyRead

        const QByteArray requestLine = header.left(header.indexOf("\r\n"));
        const QList<QByteArray> parts = requestLine.split(' ');
        if (parts.size() < 2)
        {
            writeAndClose(socket, 400, "Bad Request");
            return;
        }

        const QByteArray method = parts.at(0);
        const QUrl url(QString::fromUtf8(parts.at(1)));
        const QString path = url.path();

        // 先看 URL，再看 form body：两种方式 nginx 都可能用
        QUrlQuery query(url);
        QString name = query.queryItemValue(QStringLiteral("name"));
        if (name.isEmpty() && !body.isEmpty())
        {
            QUrlQuery form(QString::fromUtf8(body));
            name = form.queryItemValue(QStringLiteral("name"));
        }

        if (method != "GET" && method != "POST")
        {
            writeAndClose(socket, 400, "Bad Request");
            return;
        }

        if (path == QStringLiteral("/publish"))
        {
            const QString expected = Db::instance()
                    .configValue(QStringLiteral("live/publishKey"), QString())
                    .toString();

            // 流名约定为 "<uid>_<key>"，只校验最后一段
            const int underscore = name.lastIndexOf(QLatin1Char('_'));
            const QString key = underscore >= 0 ? name.mid(underscore + 1) : name;

            if (expected.isEmpty() || name.isEmpty() || key != expected)
            {
                qWarning("[authhttp] publish denied: %s", qPrintable(name));
                writeAndClose(socket, 403, "Forbidden");
                return;
            }

            LiveRegistry::instance().publishStarted(name);
            writeAndClose(socket, 200, "OK");
            return;
        }

        if (path == QStringLiteral("/unpublish"))
        {
            LiveRegistry::instance().publishStopped(name);
            writeAndClose(socket, 200, "OK");
            return;
        }

        writeAndClose(socket, 200, "OK");
    });

    // nginx 很快连上就发请求；5 秒收不到就丢掉，避免半开连接堆积
    QTimer::singleShot(5000, socket, [socket]() {
        if (socket->state() != QAbstractSocket::UnconnectedState)
            socket->disconnectFromHost();
    });
}
