#include "db.h"

#include <QDebug>
#include <QFileInfo>
#include <QSettings>
#include <QSqlError>
#include <QThread>

namespace {
const char *kConnectionName = "videopro_main";
}

Db &Db::instance()
{
    static Db instance;
    return instance;
}

bool Db::open(const QString &iniPath, QString *error)
{
    m_iniPath = iniPath;

    if (!QFileInfo::exists(iniPath))
    {
        m_error = QStringLiteral("配置文件不存在: %1").arg(iniPath);
        if (error != nullptr)
            *error = m_error;
        return false;
    }

    QSettings ini(iniPath, QSettings::IniFormat);
    if (ini.status() != QSettings::NoError)
    {
        m_error = QStringLiteral("配置解析失败: %1").arg(iniPath);
        if (error != nullptr)
            *error = m_error;
        return false;
    }

    if (QSqlDatabase::contains(QString::fromLatin1(kConnectionName)))
        m_db = QSqlDatabase::database(QString::fromLatin1(kConnectionName));
    else
        m_db = QSqlDatabase::addDatabase(QStringLiteral("QMYSQL"),
                                         QString::fromLatin1(kConnectionName));

    m_host = ini.value(QStringLiteral("mysql/host"), QStringLiteral("127.0.0.1")).toString();
    m_port = ini.value(QStringLiteral("mysql/port"), 3306).toInt();
    m_dbName = ini.value(QStringLiteral("mysql/database"), QStringLiteral("videopro")).toString();
    m_user = ini.value(QStringLiteral("mysql/user")).toString();
    m_pass = ini.value(QStringLiteral("mysql/password")).toString();
    m_db.setHostName(m_host);
    m_db.setPort(m_port);
    m_db.setDatabaseName(m_dbName);
    m_db.setUserName(m_user);
    m_db.setPassword(m_pass);
    // 长时间空闲后 MySQL 会主动断开会话，自动重连省掉一次人工重启
    m_db.setConnectOptions(QStringLiteral("MYSQL_OPT_RECONNECT=1"));

    if (!m_db.open())
    {
        m_error = QStringLiteral("连接 MySQL 失败: %1").arg(m_db.lastError().text());
        if (error != nullptr)
            *error = m_error;
        return false;
    }

    qInfo("[db] connected %s@%s:%d",
          qPrintable(m_db.databaseName()),
          qPrintable(m_db.hostName()),
          m_db.port());
    return true;
}

QSqlDatabase Db::workerDatabase()
{
    // 连接名带线程 id：同一个工作线程复用一条连接，不同线程互不共享
    const QString name = QStringLiteral("videopro_worker_%1")
            .arg(reinterpret_cast<quintptr>(QThread::currentThreadId()));
    if (QSqlDatabase::contains(name))
    {
        QSqlDatabase db = QSqlDatabase::database(name);
        if (!db.isOpen() && !db.open())
            qCritical("[db] worker reopen failed: %s", qPrintable(db.lastError().text()));
        return db;
    }

    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QMYSQL"), name);
    db.setHostName(m_host);
    db.setPort(m_port);
    db.setDatabaseName(m_dbName);
    db.setUserName(m_user);
    db.setPassword(m_pass);
    db.setConnectOptions(QStringLiteral("MYSQL_OPT_RECONNECT=1"));
    if (!db.open())
        qCritical("[db] worker connect failed: %s", qPrintable(db.lastError().text()));
    return db;
}

bool Db::isOpen() const
{
    return m_db.isOpen() && m_db.isValid();
}

QVariant Db::configValue(const QString &key, const QVariant &fallback) const
{
    if (m_iniPath.isEmpty())
        return fallback;
    QSettings ini(m_iniPath, QSettings::IniFormat);
    return ini.value(key, fallback);
}
