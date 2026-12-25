#ifndef VPSERVER_DB_H
#define VPSERVER_DB_H

#include <QSqlDatabase>
#include <QString>
#include <QVariant>

/**
 * @brief MySQL 连接持有者
 *
 * 服务端是单线程事件循环，所有 handler 都在主线程跑，所以只维护一条连接。
 * 将来要上线程池，必须改成"每线程一条连接"（QSqlDatabase 不能跨线程共享）。
 */
class Db
{
public:
    static Db &instance();

    /// iniPath 指向 config.ini，失败时把原因写进 error
    bool open(const QString &iniPath, QString *error);

    /// config.ini 路径（URL 助手用它做配置缓存失效判断）
    QString iniPath() const { return m_iniPath; }

    QSqlDatabase database() const { return m_db; }

    /// 工作线程专用连接（按线程复用；QSqlDatabase 不能跨线程共享）。
    /// 只给线程池里需要写库的任务用（如登录：建 token / 推流凭据），避免主线程被写事务卡住。
    QSqlDatabase workerDatabase();

    bool isOpen() const;
    QString lastError() const { return m_error; }

    /// 读配置项（server/port 等），没配就用 fallback
    QVariant configValue(const QString &key, const QVariant &fallback = QVariant()) const;

private:
    Db() = default;

    QSqlDatabase m_db;
    QString      m_error;
    QString      m_iniPath;
    QString      m_host;
    int          m_port = 3306;
    QString      m_dbName;
    QString      m_user;
    QString      m_pass;
};

#endif // VPSERVER_DB_H
