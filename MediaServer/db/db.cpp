#include "db.h"

#include <QDebug>
#include <QFileInfo>
#include <QSettings>
#include <QSqlError>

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

    m_db.setHostName(ini.value(QStringLiteral("mysql/host"), QStringLiteral("127.0.0.1")).toString());
    m_db.setPort(ini.value(QStringLiteral("mysql/port"), 3306).toInt());
    m_db.setDatabaseName(ini.value(QStringLiteral("mysql/database"), QStringLiteral("videopro")).toString());
    m_db.setUserName(ini.value(QStringLiteral("mysql/user")).toString());
    m_db.setPassword(ini.value(QStringLiteral("mysql/password")).toString());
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
