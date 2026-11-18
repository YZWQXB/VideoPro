#ifndef VPSERVER_SERVER_H
#define VPSERVER_SERVER_H

#include <QTcpServer>

/**
 * @brief 只负责接连接：accept 之后把 socket 交给 ClientSession，自己不处理业务
 *
 * 单线程事件驱动，配合每连接独立缓冲，单机几十个子连接足够。
 * 将来要换 epoll/Reactor 时，替换本类即可，ClientSession 与 handler 不用动。
 */
class Server : public QTcpServer
{
    Q_OBJECT

public:
    explicit Server(QObject *parent = nullptr);

    bool start(quint16 port);

protected:
    void incomingConnection(qintptr socketDescriptor) override;
};

#endif // VPSERVER_SERVER_H
