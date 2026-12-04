#include "socialhandler.h"
#include "urlhelper.h"

#include "../core/clientsession.h"
#include "../core/router.h"
#include "../db/db.h"

#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSqlError>
#include <QSqlQuery>

namespace {

QString mediaBase()
{
    QString base = Db::instance()
            .configValue(QStringLiteral("media/publicBase"), QString())
            .toString();
    while (base.endsWith(QLatin1Char('/')))
        base.chop(1);
    return base;
}

QString withBase(const QString &path)
{
    if (path.isEmpty() || path.startsWith(QStringLiteral("http"), Qt::CaseInsensitive))
        return path;
    return mediaBase() + path;
}

/// 收藏/历史共用的条目结构，字段与 VIDEO_LIST 保持一致，客户端可用同一套 delegate
QJsonObject itemOf(const QSqlQuery &query, int extraColumn)
{
    QJsonObject item;
    item.insert(QStringLiteral("id"), static_cast<double>(query.value(0).toLongLong()));
    item.insert(QStringLiteral("title"), query.value(1).toString());
    item.insert(QStringLiteral("cover"), coverUrl(query.value(2).toString()));
    item.insert(QStringLiteral("duration"), query.value(3).toInt());
    item.insert(QStringLiteral("hlsUrl"), withBase(query.value(4).toString()));
    item.insert(QStringLiteral("views"), query.value(5).toInt());
    item.insert(QStringLiteral("author"), query.value(6).toString());

    if (extraColumn >= 0)
    {
        // 历史列表多带一个"看到第几秒"
        item.insert(QStringLiteral("position"), query.value(extraColumn).toInt());
        item.insert(QStringLiteral("updatedAt"),
                    query.value(extraColumn + 1).toDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm")));
    }
    return item;
}

} // namespace

void socialhandler::handleFavToggle(const vp::Frame &frame, ClientSession *session)
{
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();
    const qint64 vid = static_cast<qint64>(in.value(QStringLiteral("vid")).toDouble());
    if (vid <= 0)
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("vid 无效"));
        return;
    }

    QSqlDatabase db = Db::instance().database();

    QSqlQuery del(db);
    del.prepare(QStringLiteral("DELETE FROM favorite WHERE uid = ? AND vid = ?"));
    del.addBindValue(uid);
    del.addBindValue(vid);
    del.exec();

    const bool removed = (del.numRowsAffected() > 0);

    if (!removed)
    {
        QSqlQuery insert(db);
        insert.prepare(QStringLiteral("INSERT IGNORE INTO favorite (uid, vid) VALUES (?, ?)"));
        insert.addBindValue(uid);
        insert.addBindValue(vid);
        if (!insert.exec())
        {
            qCritical("[social] insert favorite failed: %s", qPrintable(insert.lastError().text()));
            router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("收藏失败"));
            return;
        }
    }

    QJsonObject out;
    out.insert(QStringLiteral("fav"), !removed);
    router::reply(session, frame.cmd, out);
}

void socialhandler::handleFavList(const vp::Frame &frame, ClientSession *session)
{
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();
    const int page = qMax(1, in.value(QStringLiteral("page")).toInt(1));
    const int size = qBound(1, in.value(QStringLiteral("size")).toInt(12), 50);

    QSqlQuery query(Db::instance().database());
    query.prepare(QStringLiteral(
                      "SELECT v.id, v.title, v.cover, v.duration, v.hls_url, v.views, u.nick "
                      "FROM favorite f "
                      "JOIN video v ON v.id = f.vid AND v.status = 1 "
                      "JOIN user  u ON u.id = v.uid "
                      "WHERE f.uid = ? "
                      "ORDER BY f.created_at DESC LIMIT ? OFFSET ?"));
    query.addBindValue(uid);
    query.addBindValue(size);
    query.addBindValue((page - 1) * size);

    if (!query.exec())
    {
        qCritical("[social] fav list failed: %s", qPrintable(query.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("查询失败"));
        return;
    }

    QJsonArray items;
    while (query.next())
        items.append(itemOf(query, -1));

    QJsonObject out;
    out.insert(QStringLiteral("page"), page);
    out.insert(QStringLiteral("total"), items.size() + (page - 1) * size);
    out.insert(QStringLiteral("items"), items);
    router::reply(session, frame.cmd, out);
}

void socialhandler::handleHistoryReport(const vp::Frame &frame, ClientSession *session)
{
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();
    const qint64 vid = static_cast<qint64>(in.value(QStringLiteral("vid")).toDouble());
    const int position = in.value(QStringLiteral("position")).toInt(0);

    if (vid <= 0)
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("vid 无效"));
        return;
    }

    QSqlQuery query(Db::instance().database());
    // GREATEST：用户回拖时不要把已经看过的位置改小，否则续播会倒退
    query.prepare(QStringLiteral(
                      "INSERT INTO watch_history (uid, vid, position) VALUES (?, ?, ?) "
                      "ON DUPLICATE KEY UPDATE position = GREATEST(position, VALUES(position))"));
    query.addBindValue(uid);
    query.addBindValue(vid);
    query.addBindValue(qMax(0, position));

    if (!query.exec())
    {
        qCritical("[social] history report failed: %s", qPrintable(query.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("进度保存失败"));
        return;
    }

    router::reply(session, frame.cmd, QJsonObject());
}

void socialhandler::handleHistoryList(const vp::Frame &frame, ClientSession *session)
{
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();
    const int page = qMax(1, in.value(QStringLiteral("page")).toInt(1));
    const int size = qBound(1, in.value(QStringLiteral("size")).toInt(20), 50);

    QSqlQuery query(Db::instance().database());
    query.prepare(QStringLiteral(
                      "SELECT v.id, v.title, v.cover, v.duration, v.hls_url, v.views, u.nick,"
                      " h.position, h.updated_at "
                      "FROM watch_history h "
                      "JOIN video v ON v.id = h.vid AND v.status = 1 "
                      "JOIN user  u ON u.id = v.uid "
                      "WHERE h.uid = ? "
                      "ORDER BY h.updated_at DESC LIMIT ? OFFSET ?"));
    query.addBindValue(uid);
    query.addBindValue(size);
    query.addBindValue((page - 1) * size);

    if (!query.exec())
    {
        qCritical("[social] history list failed: %s", qPrintable(query.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("查询失败"));
        return;
    }

    QJsonArray items;
    while (query.next())
        items.append(itemOf(query, 7));

    QJsonObject out;
    out.insert(QStringLiteral("page"), page);
    out.insert(QStringLiteral("total"), items.size() + (page - 1) * size);
    out.insert(QStringLiteral("items"), items);
    router::reply(session, frame.cmd, out);
}


void socialhandler::handleHistoryDelete(const vp::Frame &frame, ClientSession *session)
{
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();
    const qint64 vid = static_cast<qint64>(in.value(QStringLiteral("vid")).toDouble());

    QSqlQuery query(Db::instance().database());
    if (vid > 0)
    {
        query.prepare(QStringLiteral("DELETE FROM watch_history WHERE uid = ? AND vid = ?"));
        query.addBindValue(uid);
        query.addBindValue(vid);
    }
    else
    {
        // vid=0 表示清空
        query.prepare(QStringLiteral("DELETE FROM watch_history WHERE uid = ?"));
        query.addBindValue(uid);
    }

    if (!query.exec())
    {
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("删除失败"));
        return;
    }

    QJsonObject out;
    out.insert(QStringLiteral("vid"), static_cast<double>(vid));
    out.insert(QStringLiteral("removed"), query.numRowsAffected());
    router::reply(session, frame.cmd, out);
}
