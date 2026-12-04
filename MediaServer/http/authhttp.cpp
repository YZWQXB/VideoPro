#include "authhttp.h"
#include <QSqlQuery>
#include "service/crypto.h"
#include "../service/liveregistry.h"

#include "../db/db.h"

#include <QDateTime>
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
            // 一次性凭证校验：流名形如 "<stream>__<token>"（token 由服务端下发，
            // 嵌在流名里是因为本机 nginx-rtmp 不转发客户端的 args）。
            const int sep = name.lastIndexOf(QStringLiteral("__"));
            if (sep <= 0 || sep + 2 >= name.size())
            {
                qWarning("[authhttp] publish denied (bad name format): %s", qPrintable(name));
                writeAndClose(socket, 403, "Forbidden");
                return;
            }
            const QString streamName = name.left(sep);
            const QString token = name.mid(sep + 2);

            QSqlQuery ticket(Db::instance().database());
            ticket.prepare(QStringLiteral(
                               "SELECT uid, push_token, expire_at > NOW() AS alive, used, last_publish_at "
                               "FROM push_ticket WHERE stream_name = ?"));
            ticket.addBindValue(streamName);

            if (!ticket.exec() || !ticket.next())
            {
                qWarning("[authhttp] publish denied (unknown stream): %s", qPrintable(streamName));
                writeAndClose(socket, 403, "Forbidden");
                return;
            }

            const qint64 uid = ticket.value(0).toLongLong();
            const QString storedToken = ticket.value(1).toString();
            const bool alive = ticket.value(2).toInt() != 0;
            const bool used = ticket.value(3).toInt() != 0;
            const QDateTime lastPublish = ticket.value(4).toDateTime();

            if (!alive)
            {
                qWarning("[authhttp] publish denied (ticket expired): %s", qPrintable(streamName));
                writeAndClose(socket, 403, "Forbidden");
                return;
            }
            if (!crypto::safeEquals(token, storedToken))
            {
                qWarning("[authhttp] publish denied (token mismatch): %s", qPrintable(streamName));
                writeAndClose(socket, 403, "Forbidden");
                return;
            }

            // 同流名已有推流在进行时，第二路一律拒绝（防止抢占同一房间）
            if (LiveRegistry::instance().contains(name))
            {
                // 具体原因看日志；对外统一 403，nginx 只关心是不是 2xx
                qWarning("[authhttp] publish denied (stream already publishing): %s",
                         qPrintable(streamName));
                writeAndClose(socket, 403, "Forbidden");
                return;
            }

            if (used)
            {
                // 断流重连：凭证已用过，但仍在宽限期内则允许恢复
                const int graceMinutes = Db::instance()
                        .configValue(QStringLiteral("live/reconnectGraceMinutes"), 5).toInt();
                const bool inGrace = lastPublish.isValid()
                        && graceMinutes > 0
                        && lastPublish.secsTo(QDateTime::currentDateTime()) <= graceMinutes * 60;

                if (!inGrace)
                {
                    qWarning("[authhttp] publish denied (ticket used, grace expired): %s",
                             qPrintable(streamName));
                    writeAndClose(socket, 403, "Forbidden");
                    return;
                }

                QSqlQuery touch(Db::instance().database());
                touch.prepare(QStringLiteral(
                                  "UPDATE push_ticket SET last_publish_at = NOW() "
                                  "WHERE stream_name = ?"));
                touch.addBindValue(streamName);
                touch.exec();
                qInfo("[authhttp] publish resumed within grace: %s", qPrintable(streamName));
            }
            else
            {
                // 首次使用：原子占位，并发两次 on_publish 只有一条能成功
                QSqlQuery mark(Db::instance().database());
                mark.prepare(QStringLiteral(
                                 "UPDATE push_ticket SET used = 1, used_at = NOW(), "
                                 "last_publish_at = NOW() WHERE stream_name = ? AND used = 0"));
                mark.addBindValue(streamName);
                if (!mark.exec() || mark.numRowsAffected() != 1)
                {
                    qWarning("[authhttp] publish denied (race/used): %s", qPrintable(streamName));
                    writeAndClose(socket, 403, "Forbidden");
                    return;
                }
            }

            qInfo("[authhttp] publish allowed uid=%lld stream=%s",
                  static_cast<long long>(uid), qPrintable(name));
            // 注意：HLS 切片是按"完整发布名"落盘的，房间表必须存完整名，
            // 否则列表里拼出来的 /live-hls/<name>.m3u8 会 404。
            // 展示层的标题/主播由 handleLiveList 从 uid 解析，不依赖这个名字。
            LiveRegistry::instance().publishStarted(name);
            writeAndClose(socket, 200, "OK");
            return;
        }

        if (path == QStringLiteral("/unpublish"))
        {
            // 房间是按"完整发布名"登记的（含 __token），下线必须用同一个名字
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
