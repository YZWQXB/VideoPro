#ifndef VPSERVER_AUTHHTTP_H
#define VPSERVER_AUTHHTTP_H

#include <QObject>
#include <QTcpServer>

/**
 * @brief 给 nginx-rtmp 用的极简 HTTP 回调服务
 *
 * nginx 的 on_publish 只认 HTTP 状态码：2xx 放行，其它断开推流。
 * 所以这里不实现通用 HTTP，只处理 "GET /publish?name=xxx" 这一种请求：
 * 读到 \r\n\r\n 就判断，回 200 或 403，然后关连接。不支持 keep-alive、不解析 body。
 *
 * 绑定 127.0.0.1：它只服务本机的 nginx，不该对外暴露。
 */
class AuthHttp : public QObject
{
    Q_OBJECT

public:
    explicit AuthHttp(QObject *parent = nullptr);

    bool start(quint16 port);

private slots:
    void onNewConnection();

private:
    void handleSocket(QTcpSocket *socket);

    QTcpServer m_server;
};

#endif // VPSERVER_AUTHHTTP_H
