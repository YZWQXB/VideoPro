#include "locallibrary.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>

LocalLibrary::LocalLibrary(QObject *parent) :
    QObject(parent)
{
}

bool LocalLibrary::open(QString *error)
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dir);

    m_connection = QStringLiteral("local_library");
    if (QSqlDatabase::contains(m_connection))
        m_db = QSqlDatabase::database(m_connection);
    else
        m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connection);

    m_db.setDatabaseName(dir + QStringLiteral("/library.db"));
    if (!m_db.open())
    {
        if (error != nullptr)
            *error = m_db.lastError().text();
        return false;
    }

    QSqlQuery query(m_db);
    const bool ok = query.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS local_video ("
            " path TEXT PRIMARY KEY,"
            " title TEXT NOT NULL,"
            " duration INTEGER NOT NULL DEFAULT 0,"
            " size INTEGER NOT NULL DEFAULT 0,"
            " mtime INTEGER NOT NULL DEFAULT 0,"
            " progress INTEGER NOT NULL DEFAULT 0)"));
    if (!ok && error != nullptr)
        *error = query.lastError().text();
    return ok;
}

QList<LocalVideo> LocalLibrary::list() const
{
    QList<LocalVideo> result;

    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral(
                        "SELECT path, title, duration, size, mtime, progress "
                        "FROM local_video ORDER BY mtime DESC")))
        return result;

    while (query.next())
    {
        LocalVideo video;
        video.path = query.value(0).toString();
        video.title = query.value(1).toString();
        video.duration = query.value(2).toInt();
        video.size = query.value(3).toLongLong();
        video.mtime = query.value(4).toLongLong();
        video.progress = query.value(5).toInt();
        result.append(video);
    }
    return result;
}

bool LocalLibrary::contains(const QString &path) const
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT 1 FROM local_video WHERE path = ?"));
    query.addBindValue(path);
    return query.exec() && query.next();
}

bool LocalLibrary::upsert(const LocalVideo &video)
{
    const bool isNew = !contains(video.path);

    // 不用 ON CONFLICT DO UPDATE：Qt 5.12 自带的 SQLite 版本偏老，UPSERT 语法可能不认。
    // 先 UPDATE，影响 0 行再 INSERT，兼容性最好。
    if (!isNew)
    {
        QSqlQuery update(m_db);
        update.prepare(QStringLiteral(
                           "UPDATE local_video SET title = ?, duration = ?, size = ?, mtime = ? "
                           "WHERE path = ?"));
        update.addBindValue(video.title);
        update.addBindValue(video.duration);
        update.addBindValue(video.size);
        update.addBindValue(video.mtime);
        update.addBindValue(video.path);
        if (!update.exec())
        {
            qWarning("[library] update failed: %s", qPrintable(update.lastError().text()));
            return false;
        }
        return false;
    }

    QSqlQuery insert(m_db);
    insert.prepare(QStringLiteral(
                       "INSERT INTO local_video (path, title, duration, size, mtime, progress) "
                       "VALUES (?, ?, ?, ?, ?, ?)"));
    insert.addBindValue(video.path);
    insert.addBindValue(video.title);
    insert.addBindValue(video.duration);
    insert.addBindValue(video.size);
    insert.addBindValue(video.mtime);
    insert.addBindValue(video.progress);

    if (!insert.exec())
    {
        qWarning("[library] insert failed: %s", qPrintable(insert.lastError().text()));
        return false;
    }
    return true;
}

void LocalLibrary::upsertProgress(const QString &path, int seconds)
{
    QSqlQuery query(m_db);
    // 和大盘一样的规则：进度只前进不回退
    query.prepare(QStringLiteral(
                      "UPDATE local_video SET progress = MAX(progress, ?) WHERE path = ?"));
    query.addBindValue(qMax(0, seconds));
    query.addBindValue(path);
    query.exec();
}

int LocalLibrary::progressOf(const QString &path) const
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT progress FROM local_video WHERE path = ?"));
    query.addBindValue(path);
    if (query.exec() && query.next())
        return query.value(0).toInt();
    return 0;
}

void LocalLibrary::remove(const QString &path)
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("DELETE FROM local_video WHERE path = ?"));
    query.addBindValue(path);
    query.exec();
}
