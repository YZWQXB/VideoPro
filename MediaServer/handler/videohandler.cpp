#include "videohandler.h"
#include "urlhelper.h"

#include "../core/clientsession.h"
#include "../core/router.h"
#include "../db/db.h"
#include "../service/cache.h"
#include "../service/liveregistry.h"
#include "../service/transcoder.h"
#include "categories.h"

#include <QDebug>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>

#include <algorithm>
#include <chrono>
#include <random>

namespace {

QString mediaRoot()
{
    // 部署常量，进程内读一次即可：configValue 每次都解析一遍 config.ini，
    // 放在热路径里（分类列表每次 scanCategoryDirs 都会调）白白烧 CPU。
    // 改 media/root 需要重启服务生效。
    static const QString root = Db::instance()
            .configValue(QStringLiteral("media/root"), QStringLiteral("/var/media")).toString();
    return root;
}

QJsonObject itemFromQuery(const QSqlQuery &query)
{
    QJsonObject item;
    item.insert(QStringLiteral("id"), static_cast<double>(query.value(0).toLongLong()));
    item.insert(QStringLiteral("title"), query.value(1).toString());
    item.insert(QStringLiteral("cover"), coverUrl(query.value(2).toString()));
    item.insert(QStringLiteral("category"), query.value(3).toString());
    item.insert(QStringLiteral("duration"), query.value(4).toInt());
    item.insert(QStringLiteral("hlsUrl"), mediaUrl(query.value(5).toString()));
    item.insert(QStringLiteral("views"), query.value(6).toInt());
    item.insert(QStringLiteral("author"), query.value(7).toString());
    item.insert(QStringLiteral("createdAt"), query.value(8).toDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    item.insert(QStringLiteral("description"), query.value(9).toString());
    item.insert(QStringLiteral("status"), query.value(11).toInt());
    // 前端据此判断"这条是不是我上传的"，从而决定要不要显示编辑/删除
    item.insert(QStringLiteral("ownerUid"), static_cast<double>(query.value(12).toLongLong()));

    // 下载地址：nginx 把 /media/ 映射到 /var/media/categories/，
    // 所以只要源文件还在，就能直接给出可下载的 URL
    const QString rawPath = query.value(10).toString();
    if (!rawPath.isEmpty())
    {
        const QString fileName = QFileInfo(rawPath).fileName();
        if (!fileName.isEmpty())
        {
            item.insert(QStringLiteral("downloadUrl"),
                        mediaUrl(QStringLiteral("/media/%1/%2")
                                 .arg(query.value(3).toString(), fileName)));
        }
    }
    return item;
}

// ======================= Redis 读缓存助手 =======================
// 约定见 docs/plans/2026-12-25-redis-cache-and-concurrency-plan.md：
//   vp:ls:<cat>:<status>:<page>:<size>  列表响应 JSON（仅 page<=3、无关键字）
//   vp:total:<cat>:<status>             列表总数
//   vp:detail:<vid>                     详情响应 JSON
//   vp:rec:pool                         推荐候选 id 池
//   vp:token:<token>                    uid（鉴权缓存，见 core/router.cpp）
//   vp:vw:t:<vid> / vp:vw:d:<vid>       观看数实时总值 / 待回写增量
//   vp:vw:dirty                         有增量的 vid 集合
//   vp:vd:<uid>:<vid>                   5 分钟观看去重

/// TTL 加 ±20% 抖动，避免同批键同时过期（缓存雪崩）
int jitterTtl(int baseSec)
{
    const int span = qMax(1, baseSec / 5);
    return baseSec + int((QDateTime::currentMSecsSinceEpoch() / 997) % (span + 1));
}

/// 配置项进程内缓存：Db::configValue 每次都重新解析 config.ini，不能放在热路径里
int cfgInt(const char *key, int def)
{
    static QHash<QByteArray, int> memo;
    QHash<QByteArray, int>::const_iterator it = memo.constFind(QByteArray(key));
    if (it != memo.constEnd())
        return it.value();
    const int v = Db::instance().configValue(QString::fromLatin1(key), def).toInt();
    memo.insert(QByteArray(key), v);
    return v;
}

QString listCacheKey(const QString &category, int status, int page, int size)
{
    return QStringLiteral("vp:ls:%1:%2:%3:%4")
            .arg(category.isEmpty() ? QStringLiteral("all") : category)
            .arg(status).arg(page).arg(size);
}

QString totalCacheKey(const QString &category, int status)
{
    return QStringLiteral("vp:total:%1:%2")
            .arg(category.isEmpty() ? QStringLiteral("all") : category)
            .arg(status);
}

/// 确保观看数总值键存在（基数取 DB 当前值）。失败返回 false（Redis 出错或视频不存在）
bool ensureViewTotal(qint64 vid, qint64 *total)
{
    Cache &cache = Cache::instance();
    const QString key = QStringLiteral("vp:vw:t:%1").arg(vid);
    QString cur;
    if (cache.get(key, &cur))
    {
        *total = cur.toLongLong();
        return true;
    }

    QSqlQuery q(Db::instance().database());
    q.prepare(QStringLiteral("SELECT views FROM video WHERE id = ?"));
    q.addBindValue(vid);
    if (!q.exec() || !q.next())
        return false;                       // 视频不存在：返回 false 让调用方按原逻辑回 0
    const qint64 base = q.value(0).toLongLong();
    if (!cache.setEx(key, QString::number(base), 7 * 86400))
        return false;
    *total = base;
    return true;
}

/// 观看数 +1：总值键与待回写增量键一起加；任一失败则清理后返回 false 走 DB 降级
bool bumpViewTotal(qint64 vid, qint64 *total)
{
    Cache &cache = Cache::instance();
    qint64 base = 0;
    if (!ensureViewTotal(vid, &base))
        return false;

    const QString totalKey = QStringLiteral("vp:vw:t:%1").arg(vid);
    const QString deltaKey = QStringLiteral("vp:vw:d:%1").arg(vid);
    qint64 now = 0;
    if (!cache.incr(totalKey, &now))
    {
        cache.del(totalKey);                // 避免下次读到错的基数
        return false;
    }
    if (!cache.incr(deltaKey, nullptr) || !cache.expire(deltaKey, 86400)
            || !cache.sadd(QStringLiteral("vp:vw:dirty"), QString::number(vid)))
    {
        // 增量没记上：总值得退回，否则展示值会比库多 1
        cache.del(totalKey);
        cache.del(deltaKey);
        return false;
    }
    *total = now;
    return true;
}
// ==============================================================

const char *kSelectColumns =
        "SELECT v.id, v.title, v.cover, v.category, v.duration, v.hls_url,"
        " v.views, u.nick, v.created_at, v.description, v.raw_path, v.status, v.uid "
        "FROM video v JOIN user u ON u.id = v.uid";

/// 分类目录扫描：/var/media/hls/<category>/<vid>/index.m3u8
/// 返回磁盘上真实存在的 vid（按 id 倒序，也就是新的在前）
QList<qint64> scanCategoryDirs(const QString &category)
{
    QList<qint64> vids;
    const QString root = mediaRoot() + QStringLiteral("/hls/") + category;
    QDir dir(root);
    if (!dir.exists())
        return vids;

    const QFileInfoList dirs = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &info : dirs)
    {
        bool ok = false;
        const qint64 vid = info.fileName().toLongLong(&ok);
        if (!ok || vid <= 0)
            continue;
        // 必须有可播的播放列表才算数，转码失败留下的空目录不该出现在前端
        if (!QFileInfo::exists(info.filePath() + QStringLiteral("/index.m3u8")))
            continue;
        vids.append(vid);
    }

    std::sort(vids.begin(), vids.end(), [](qint64 a, qint64 b) { return a > b; });
    return vids;
}

} // namespace

void videohandler::handleVideoList(const vp::Frame &frame, ClientSession *session)
{
    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();

    // 参数一律夹边界，不信任客户端（size 给 100000 会把 VM 拖死）
    const int page = qMax(1, in.value(QStringLiteral("page")).toInt(1));
    const int size = qBound(1, in.value(QStringLiteral("size")).toInt(12), 50);
    const QString keyword = in.value(QStringLiteral("keyword")).toString().trimmed().left(32);
    const QString category = in.value(QStringLiteral("category")).toString().trimmed().left(16);
    // 默认只看可播放的；管理端传 status=2 可以查"转码失败"的任务
    const int status = qBound(0, in.value(QStringLiteral("status")).toInt(1), 2);
    // 游标分页：cursor = "<createdAt>|<id>"（上一页最后一条），格式由响应的 nextCursor 给出。
    // 带 cursor 时走 keyset 条件（走索引，不再 OFFSET 扫前 N 行）；旧客户端继续用 page 兼容。
    const QString cursor = in.value(QStringLiteral("cursor")).toString().trimmed().left(64);

    // tv 是电视频道页专用的分类（数据来自频道表，不参与上传），
    // 它不在六大上传分类里，但列表必须能查，否则电视页会空白。
    const bool isTv = (category == QLatin1String("tv"));

    // 分类参数一旦给了就必须是白名单里的，避免前端拼错把整库都捞出来
    if (!category.isEmpty() && !categories::isValid(category) && !isTv)
    {
        QJsonObject out;
        out.insert(QStringLiteral("page"), page);
        out.insert(QStringLiteral("size"), size);
        out.insert(QStringLiteral("total"), 0);
        out.insert(QStringLiteral("items"), QJsonArray());
        router::reply(session, frame.cmd, out);
        return;
    }

    // ---- 读缓存：不带关键字的列表走 Redis（关键字搜索命中率太低不缓存）----
    // page<=3 缓存整页响应；更深的页不缓存整页，但总数仍走缓存免 COUNT(*)
    const bool cacheReady = Cache::instance().usable();
    const bool cacheable = keyword.isEmpty() && cursor.isEmpty() && cacheReady;   // 整页响应缓存
    const bool totalCacheable = keyword.isEmpty() && cacheReady;                  // 总数缓存（cursor 分页也复用）
    const QString listKey = listCacheKey(category, status, page, size);
    if (cacheable && page <= 3)
    {
        QString cached;
        if (Cache::instance().get(listKey, &cached))
        {
            const QJsonDocument doc = QJsonDocument::fromJson(cached.toUtf8());
            if (doc.isObject())
            {
                router::reply(session, frame.cmd, doc.object());
                return;
            }
        }
    }

    QSqlDatabase db = Db::instance().database();

    // ---- 分支一：按分类目录读取（不带关键字时走这条）----
    // 需求是"点某个分类只展示该分类文件夹里的视频"，所以以磁盘目录为准，
    // 再回库补标题/作者/播放量；库里缺记录的视频也能显示（标题兜底）。
    // 只有 status=1（可播放）才走"扫描分类目录"，失败/待转码的任务只存在于库里
    if (!category.isEmpty() && keyword.isEmpty() && !isTv && status == 1)
    {
        const QList<qint64> allVids = scanCategoryDirs(category);

        QJsonArray items;
        const int offset = (page - 1) * size;
        QList<qint64> pageVids;
        for (int i = offset; i < allVids.size() && i < offset + size; ++i)
            pageVids.append(allVids.at(i));

        QHash<qint64, QJsonObject> meta;
        if (!pageVids.isEmpty())
        {
            QStringList marks;
            for (int i = 0; i < pageVids.size(); ++i)
                marks << QStringLiteral("?");
            QSqlQuery query(db);
            query.prepare(QString::fromLatin1(kSelectColumns)
                          + QStringLiteral(" WHERE v.id IN (%1)").arg(marks.join(QLatin1Char(','))));
            for (qint64 vid : pageVids)
                query.addBindValue(vid);
            if (query.exec())
            {
                while (query.next())
                    meta.insert(query.value(0).toLongLong(), itemFromQuery(query));
            }
            else
            {
                qWarning("[video] category meta failed: %s", qPrintable(query.lastError().text()));
            }
        }

        for (qint64 vid : pageVids)
        {
            if (meta.contains(vid))
            {
                items.append(meta.value(vid));
                continue;
            }
            // 目录里有、库里没有：用兜底元数据，保证"文件夹里有就能看到"
            QJsonObject item;
            item.insert(QStringLiteral("id"), static_cast<double>(vid));
            item.insert(QStringLiteral("title"), QStringLiteral("未登记视频 %1").arg(vid));
            item.insert(QStringLiteral("cover"), QString());
            item.insert(QStringLiteral("category"), category);
            item.insert(QStringLiteral("duration"), 0);
            item.insert(QStringLiteral("hlsUrl"), mediaUrl(categories::hlsUrl(category, vid)));
            item.insert(QStringLiteral("views"), 0);
            item.insert(QStringLiteral("author"), QString());
            item.insert(QStringLiteral("createdAt"), QString());
            items.append(item);
        }

        QJsonObject out;
        out.insert(QStringLiteral("page"), page);
        out.insert(QStringLiteral("size"), size);
        out.insert(QStringLiteral("total"), allVids.size());
        out.insert(QStringLiteral("category"), category);
        out.insert(QStringLiteral("items"), items);
        if (cacheable && page <= 3)
        {
            Cache::instance().setEx(listKey,
                                    QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact)),
                                    jitterTtl(cfgInt("cache/listTtl", 15)));
        }
        router::reply(session, frame.cmd, out);
        return;
    }

    // ---- 分支二：关键字搜索 / 不限分类（走 SQL）----
    QString where = QStringLiteral(" WHERE v.status = ?");
    QVariantList binds;
    binds << status;
    if (!keyword.isEmpty())
    {
        if (keyword.size() >= 2)
        {
            // 全文索引（ngram，2 字起）：替代 LIKE '%kw%' 全表扫描
            // 用短语匹配，尽量保持"包含该子串"的语义
            QString escaped = keyword;
            escaped.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
            escaped.replace(QLatin1Char('"'), QStringLiteral("\\\""));
            where += QStringLiteral(" AND MATCH(v.title) AGAINST (? IN BOOLEAN MODE)");
            binds << (QStringLiteral("+\"") + escaped + QStringLiteral("\""));
        }
        else
        {
            // ngram_token_size=2：单字切不出 token，只能退回 LIKE
            where += QStringLiteral(" AND v.title LIKE ?");
            binds << (QStringLiteral("%") + keyword + QStringLiteral("%"));
        }
    }
    if (!category.isEmpty())
    {
        where += QStringLiteral(" AND v.category = ?");
        binds << category;
    }

    // 总数：COUNT(*) 要全索引扫一遍（1 万行 ≈ 5.5ms），先用缓存挡掉
    int total = 0;
    bool haveTotal = false;
    const QString totalKey = totalCacheKey(category, status);
    if (totalCacheable)
    {
        QString cachedTotal;
        if (Cache::instance().get(totalKey, &cachedTotal))
        {
            total = cachedTotal.toInt();
            haveTotal = true;
        }
    }
    if (!haveTotal)
    {
        QSqlQuery count(db);
        count.prepare(QStringLiteral("SELECT COUNT(*) FROM video v") + where);
        for (const QVariant &value : binds)
            count.addBindValue(value);
        if (!count.exec() || !count.next())
        {
            qCritical("[video] count failed: %s", qPrintable(count.lastError().text()));
            router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("查询失败"));
            return;
        }
        total = count.value(0).toInt();
        if (totalCacheable)
        {
            Cache::instance().setEx(totalKey, QString::number(total),
                                    jitterTtl(cfgInt("cache/totalTtl", 30)));
        }
    }

    QString queryWhere = where;
    QVariantList queryBinds = binds;
    bool useCursor = false;
    {
        const int bar = cursor.lastIndexOf(QLatin1Char('|'));
        if (bar > 0)
        {
            const QString curTime = cursor.left(bar);
            const qint64 curId = cursor.mid(bar + 1).toLongLong();
            if (!curTime.isEmpty() && curId > 0)
            {
                useCursor = true;
                queryWhere += QStringLiteral(" AND (v.created_at < ? OR (v.created_at = ? AND v.id < ?))");
                queryBinds << curTime << curTime << curId;
            }
        }
    }

    QSqlQuery query(db);
    QString sql = QString::fromLatin1(kSelectColumns) + queryWhere
            + QStringLiteral(" ORDER BY v.created_at DESC, v.id DESC LIMIT ?");
    if (!useCursor)
        sql += QStringLiteral(" OFFSET ?");
    query.prepare(sql);
    for (const QVariant &value : queryBinds)
        query.addBindValue(value);
    query.addBindValue(size);
    if (!useCursor)
        query.addBindValue((page - 1) * size);

    if (!query.exec())
    {
        qCritical("[video] list failed: %s", qPrintable(query.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("查询失败"));
        return;
    }

    QJsonArray items;
    while (query.next())
        items.append(itemFromQuery(query));

    QJsonObject out;
    out.insert(QStringLiteral("page"), page);
    out.insert(QStringLiteral("size"), size);
    out.insert(QStringLiteral("total"), total);
    out.insert(QStringLiteral("items"), items);
    // 下一页游标：客户端把 nextCursor 原样带回即可，不需要再算 OFFSET
    if (!items.isEmpty())
    {
        const QJsonObject last = items.last().toObject();
        out.insert(QStringLiteral("nextCursor"),
                   last.value(QStringLiteral("createdAt")).toString()
                   + QStringLiteral("|")
                   + QString::number(static_cast<qint64>(last.value(QStringLiteral("id")).toDouble())));
    }
    if (cacheable && page <= 3)
    {
        Cache::instance().setEx(listKey,
                                QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact)),
                                jitterTtl(cfgInt("cache/listTtl", 15)));
    }
    router::reply(session, frame.cmd, out);
}

void videohandler::handleVideoDetail(const vp::Frame &frame, ClientSession *session)
{
    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();
    const qint64 vid = static_cast<qint64>(in.value(QStringLiteral("vid")).toDouble());
    if (vid <= 0)
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("vid 无效"));
        return;
    }

    // 详情缓存（30s）：命中后不起 SQL；views 用 Redis 实时计数覆盖，
    // 避免"缓存了详情就看不到别人刚贡献的播放量"
    Cache &cache = Cache::instance();
    const QString cacheKey = QStringLiteral("vp:detail:%1").arg(vid);
    if (cache.usable())
    {
        QString cached;
        if (cache.get(cacheKey, &cached))
        {
            const QJsonDocument doc = QJsonDocument::fromJson(cached.toUtf8());
            if (doc.isObject())
            {
                QJsonObject item = doc.object();
                QString totalStr;
                if (cache.get(QStringLiteral("vp:vw:t:%1").arg(vid), &totalStr))
                    item.insert(QStringLiteral("views"), totalStr.toInt());
                router::reply(session, frame.cmd, item);
                return;
            }
        }
    }

    QSqlQuery query(Db::instance().database());
    query.prepare(QString::fromLatin1(kSelectColumns)
                  + QStringLiteral(" WHERE v.id = ?"));
    query.addBindValue(vid);

    if (!query.exec())
    {
        qCritical("[video] detail failed: %s", qPrintable(query.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("查询失败"));
        return;
    }

    if (!query.next())
    {
        router::replyError(session, frame.cmd, vp::ERR_NOT_FOUND, QStringLiteral("视频不存在或已下架"));
        return;
    }

    const QJsonObject item = itemFromQuery(query);
    if (cache.usable())
    {
        cache.setEx(cacheKey, QString::fromUtf8(QJsonDocument(item).toJson(QJsonDocument::Compact)),
                    jitterTtl(cfgInt("cache/detailTtl", 30)));
    }
    router::reply(session, frame.cmd, item);
}

void videohandler::handleRecommend(const vp::Frame &frame, ClientSession *session)
{
    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();

    // 首页每次 6 条；客户端把上一批 id 带回来，保证刷新一定换一批
    const int size = qBound(1, in.value(QStringLiteral("size")).toInt(6), 12);

    QList<qint64> exclude;
    const QJsonArray excludeArray = in.value(QStringLiteral("exclude")).toArray();
    for (const QJsonValue &value : excludeArray)
    {
        const qint64 id = static_cast<qint64>(value.toDouble());
        if (id > 0)
            exclude.append(id);
    }

    // ---- 缓存路径：候选 id 池放 Redis，内存里随机抽 + 一条按 id 取详情 ----
    // 原来每请求都要 ORDER BY RAND() 扫全表；exclude 一变结果就无法复用。
    if (Cache::instance().usable())
    {
        const QStringList poolCats = categories::all();
        QStringList poolMarks;
        for (int i = 0; i < poolCats.size(); ++i)
            poolMarks << QStringLiteral("?");

        const QString poolKey = QStringLiteral("vp:rec:pool");
        QString poolRaw;
        if (!Cache::instance().get(poolKey, &poolRaw))
        {
            QSqlQuery ids(Db::instance().database());
            ids.prepare(QStringLiteral("SELECT id FROM video WHERE status = 1 AND category IN (%1)")
                        .arg(poolMarks.join(QLatin1Char(','))));
            for (const QString &cat : poolCats)
                ids.addBindValue(cat);
            QJsonArray poolArr;
            if (ids.exec())
            {
                while (ids.next())
                    poolArr.append(static_cast<double>(ids.value(0).toLongLong()));
            }
            poolRaw = QString::fromUtf8(QJsonDocument(poolArr).toJson(QJsonDocument::Compact));
            Cache::instance().setEx(poolKey, poolRaw, jitterTtl(cfgInt("cache/recTtl", 60)));
        }

        const QJsonArray poolJson = QJsonDocument::fromJson(poolRaw.toUtf8()).array();
        if (!poolJson.isEmpty())
        {
            QList<qint64> pool;
            pool.reserve(poolJson.size());
            for (const QJsonValue &value : poolJson)
                pool.append(static_cast<qint64>(value.toDouble()));

            // 先排除上一批再随机抽；不够就从全池补（对应原来"不够就退到不排除重来"）
            QList<qint64> avail;
            avail.reserve(pool.size());
            for (qint64 id : pool)
            {
                if (!exclude.contains(id))
                    avail.append(id);
            }
            static std::mt19937 rng(uint(std::chrono::steady_clock::now().time_since_epoch().count()));
            std::shuffle(avail.begin(), avail.end(), rng);

            QList<qint64> picked;
            picked.reserve(size);
            for (int i = 0; i < avail.size() && picked.size() < size; ++i)
                picked.append(avail.at(i));
            if (picked.isEmpty())
            {
                // 池子里的视频全被上一批 exclude 掉了：与原逻辑一致，退到"不排除"重新抽
                QList<qint64> rest = pool;
                std::shuffle(rest.begin(), rest.end(), rng);
                for (int i = 0; i < rest.size() && picked.size() < size; ++i)
                    picked.append(rest.at(i));
            }

            if (!picked.isEmpty())
            {
                QStringList idMarks;
                for (int i = 0; i < picked.size(); ++i)
                    idMarks << QStringLiteral("?");
                QSqlQuery query(Db::instance().database());
                query.prepare(QString::fromLatin1(kSelectColumns)
                              + QStringLiteral(" WHERE v.id IN (%1)").arg(idMarks.join(QLatin1Char(','))));
                for (qint64 id : picked)
                    query.addBindValue(id);
                QHash<qint64, QJsonObject> byId;
                if (query.exec())
                {
                    while (query.next())
                        byId.insert(query.value(0).toLongLong(), itemFromQuery(query));
                }

                QJsonArray items;
                for (qint64 id : picked)
                {
                    if (byId.contains(id))
                        items.append(byId.value(id));
                }
                QJsonObject out;
                out.insert(QStringLiteral("size"), size);
                out.insert(QStringLiteral("items"), items);
                router::reply(session, frame.cmd, out);
                return;
            }
            // 池子为空 → 落回原 SQL 路径（行为一致）
        }
    }

    // 只在六大分类里推荐（电视频道/直播不进推荐池）
    const QStringList cats = categories::all();
    QStringList categoryMarks;
    for (int i = 0; i < cats.size(); ++i)
        categoryMarks << QStringLiteral("?");

    QJsonArray items;
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        const bool withExclude = (attempt == 0) && !exclude.isEmpty();

        QSqlQuery query(Db::instance().database());
        QString sql = QString::fromLatin1(kSelectColumns)
                + QStringLiteral(" WHERE v.status = 1 AND v.category IN (%1)")
                  .arg(categoryMarks.join(QLatin1Char(',')));
        if (withExclude)
        {
            QStringList idMarks;
            for (int i = 0; i < exclude.size(); ++i)
                idMarks << QStringLiteral("?");
            sql += QStringLiteral(" AND v.id NOT IN (%1)").arg(idMarks.join(QLatin1Char(',')));
        }
        sql += QStringLiteral(" ORDER BY RAND() LIMIT ?");

        query.prepare(sql);
        for (const QString &cat : cats)
            query.addBindValue(cat);
        if (withExclude)
        {
            for (qint64 id : exclude)
                query.addBindValue(id);
        }
        query.addBindValue(size);

        if (!query.exec())
        {
            qCritical("[video] recommend failed: %s", qPrintable(query.lastError().text()));
            router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("推荐查询失败"));
            return;
        }

        while (query.next())
            items.append(itemFromQuery(query));
        if (!items.isEmpty())
            break;      // 拿够了就停；不够（视频总数少）就退到不排除重来
    }

    QJsonObject out;
    out.insert(QStringLiteral("size"), size);
    out.insert(QStringLiteral("items"), items);
    router::reply(session, frame.cmd, out);
}

void videohandler::handleLiveList(const vp::Frame &frame, ClientSession *session)
{
    const QJsonArray rooms = LiveRegistry::instance().snapshot();
    // 走 urlhelper 的配置缓存：直播列表每请求都解析一次 config.ini 会把 CPU 打满
    const QString base = publicBase();

    // 只查当前在播主播的昵称。
    // 原来这里无条件 SELECT id, nick FROM user 全表（造数后 1 万行，空广场也扫一遍），
    // 成本随注册用户数线性涨，是直播列表只有 ~120 QPS 的主因。
    QHash<qint64, QString> nicks;
    {
        QSet<qint64> hostUids;
        for (const QJsonValue &value : rooms)
        {
            hostUids.insert(static_cast<qint64>(
                                value.toObject().value(QStringLiteral("uid")).toDouble()));
        }
        if (!hostUids.isEmpty())
        {
            const QList<qint64> ids = hostUids.values();
            QStringList marks;
            for (int i = 0; i < ids.size(); ++i)
                marks << QStringLiteral("?");
            QSqlQuery query(Db::instance().database());
            query.prepare(QStringLiteral("SELECT id, nick FROM user WHERE id IN (%1)")
                          .arg(marks.join(QLatin1Char(','))));
            for (qint64 id : ids)
                query.addBindValue(id);
            if (query.exec())
            {
                while (query.next())
                    nicks.insert(query.value(0).toLongLong(), query.value(1).toString());
            }
        }
    }

    const QString liveRoot = mediaRoot() + QStringLiteral("/livehls");

    QJsonArray items;
    for (const QJsonValue &value : rooms)
    {
        const QJsonObject room = value.toObject();
        const QString name = room.value(QStringLiteral("name")).toString();
        const qint64 uid = static_cast<qint64>(room.value(QStringLiteral("uid")).toDouble());
        const int ageSeconds = room.value(QStringLiteral("ageSeconds")).toInt(0);

        // 失效过滤：开播 15 秒后仍然没有切片文件（或切片已超过 60 秒没更新），
        // 说明推流已经断了但 on_publish_done 没回调到——这种房间不该出现在广场。
        // 15 秒是留给 nginx 产第一个切片的宽限期。
        const QFileInfo slice(QStringLiteral("%1/%2.m3u8").arg(liveRoot, name));
        const bool hasSlice = slice.exists();
        const bool fresh = hasSlice
                && slice.lastModified().secsTo(QDateTime::currentDateTime()) <= 60;
        if (ageSeconds > 15 && !fresh)
        {
            qInfo("[live] hide stale room %s (exists=%d age=%ds)", qPrintable(name), int(hasSlice), ageSeconds);
            continue;
        }

        const QString nick = nicks.value(uid);
        QString title = room.value(QStringLiteral("title")).toString();
        if (title.isEmpty())
            title = nick.isEmpty() ? QStringLiteral("直播中") : QStringLiteral("%1的直播间").arg(nick);
        const int viewers = room.value(QStringLiteral("viewers")).toInt(0);

        // 直播流名就是 nginx 的 HLS 文件名，直接拼出来给客户端
        QJsonObject item;
        item.insert(QStringLiteral("id"), static_cast<double>(uid));
        item.insert(QStringLiteral("uid"), static_cast<double>(uid));
        item.insert(QStringLiteral("title"), title);
        item.insert(QStringLiteral("cover"), QString());
        item.insert(QStringLiteral("category"), QStringLiteral("live"));
        item.insert(QStringLiteral("duration"), 0);
        item.insert(QStringLiteral("views"), viewers);      // 直播卡片上的"N 人观看"
        item.insert(QStringLiteral("author"), nick.isEmpty() ? QStringLiteral("主播") : nick);
        item.insert(QStringLiteral("status"), QStringLiteral("live"));
        item.insert(QStringLiteral("viewers"), viewers);
        item.insert(QStringLiteral("startedAt"), room.value(QStringLiteral("startedAt")));
        item.insert(QStringLiteral("name"), name);
        // 直播切片单独放在 /var/media/livehls，对外走 /live-hls/（别和点播 /hls/ 混）
        item.insert(QStringLiteral("hlsUrl"), base + QStringLiteral("/live-hls/") + name + QStringLiteral(".m3u8"));
        item.insert(QStringLiteral("live"), true);
        items.append(item);
    }

    QJsonObject out;
    out.insert(QStringLiteral("page"), 1);
    out.insert(QStringLiteral("total"), items.size());
    out.insert(QStringLiteral("items"), items);
    router::reply(session, frame.cmd, out);
}

void videohandler::handleLiveJoin(const vp::Frame &frame, ClientSession *session)
{
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();
    const QString name = in.value(QStringLiteral("name")).toString();
    if (name.isEmpty())
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("name 无效"));
        return;
    }

    const int viewers = LiveRegistry::instance().join(name, uid);
    if (viewers < 0)
    {
        router::replyError(session, frame.cmd, vp::ERR_NOT_FOUND, QStringLiteral("直播间已结束"));
        return;
    }

    QJsonObject out;
    out.insert(QStringLiteral("name"), name);
    out.insert(QStringLiteral("viewers"), viewers);
    router::reply(session, frame.cmd, out);
}

void videohandler::handleLiveLeave(const vp::Frame &frame, ClientSession *session)
{
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();
    const QString name = in.value(QStringLiteral("name")).toString();
    if (name.isEmpty())
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("name 无效"));
        return;
    }

    // 房间已经结束（先收到 done 再收到 leave）也算成功，避免客户端报错
    const int viewers = qMax(0, LiveRegistry::instance().leave(name, uid));

    QJsonObject out;
    out.insert(QStringLiteral("name"), name);
    out.insert(QStringLiteral("viewers"), viewers);
    router::reply(session, frame.cmd, out);
}


void videohandler::handleVideoUpdate(const vp::Frame &frame, ClientSession *session)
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
    QSqlQuery current(db);
    current.prepare(QStringLiteral(
                        "SELECT uid, title, category, description, status, raw_path, hls_url "
                        "FROM video WHERE id = ?"));
    current.addBindValue(vid);
    if (!current.exec() || !current.next())
    {
        router::replyError(session, frame.cmd, vp::ERR_NOT_FOUND, QStringLiteral("视频不存在"));
        return;
    }
    // 只允许改自己的视频；对别人的视频一律回"不存在"，不泄露是否存在
    if (current.value(0).toLongLong() != uid)
    {
        router::replyError(session, frame.cmd, vp::ERR_NOT_FOUND, QStringLiteral("视频不存在"));
        return;
    }

    const QString oldTitle = current.value(1).toString();
    const QString oldCategory = current.value(2).toString();
    const QString oldDesc = current.value(3).toString();
    const int oldStatus = current.value(4).toInt();
    const QString oldRaw = current.value(5).toString();
    QString oldHlsUrl = current.value(6).toString();

    const QString title = in.contains(QStringLiteral("title"))
            ? in.value(QStringLiteral("title")).toString().trimmed().left(128) : oldTitle;
    const QString description = in.contains(QStringLiteral("description"))
            ? in.value(QStringLiteral("description")).toString().left(512) : oldDesc;
    const int status = in.contains(QStringLiteral("status"))
            ? qBound(0, in.value(QStringLiteral("status")).toInt(), 2) : oldStatus;

    QString category = oldCategory;
    if (in.contains(QStringLiteral("category")))
    {
        const QString requested = in.value(QStringLiteral("category")).toString().trimmed();
        if (!categories::isValid(requested))
        {
            router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM,
                               QStringLiteral("分类不合法（动画/知识/音乐/游戏/科技/娱乐）"));
            return;
        }
        category = requested;
    }

    if (title.isEmpty())
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("标题不能为空"));
        return;
    }

    // 改分类 = 磁盘上换目录：HLS 目录和源文件都要跟着搬，否则列表扫目录就找不到它
    QString rawPath = oldRaw;
    QString hlsUrl = oldHlsUrl;
    if (category != oldCategory)
    {
        const QString oldDir = categories::hlsDir(mediaRoot(), oldCategory, vid);
        const QString newDir = categories::hlsDir(mediaRoot(), category, vid);
        if (QDir(oldDir).exists())
        {
            QDir().mkpath(QFileInfo(newDir).absolutePath());
            if (!QDir().rename(oldDir, newDir))
                qWarning("[video] move hls dir failed: %s -> %s", qPrintable(oldDir), qPrintable(newDir));
        }
        if (QFileInfo::exists(newDir + QStringLiteral("/index.m3u8")))
            hlsUrl = categories::hlsUrl(category, vid);

        if (!rawPath.isEmpty() && QFileInfo::exists(rawPath))
        {
            const QString ext = QFileInfo(rawPath).suffix();
            const QString newRaw = QStringLiteral("%1/%2.%3")
                    .arg(categories::sourceDir(mediaRoot(), category)).arg(vid).arg(ext);
            QDir().mkpath(QFileInfo(newRaw).absolutePath());
            if (QFile::rename(rawPath, newRaw))
                rawPath = newRaw;
            else
                qWarning("[video] move raw failed: %s -> %s", qPrintable(rawPath), qPrintable(newRaw));
        }
    }

    QSqlQuery update(db);
    update.prepare(QStringLiteral(
                       "UPDATE video SET title = ?, category = ?, description = ?, status = ?,"
                       " raw_path = ?, hls_url = ? WHERE id = ? AND uid = ?"));
    update.addBindValue(title);
    update.addBindValue(category);
    update.addBindValue(description);
    update.addBindValue(status);
    update.addBindValue(rawPath);
    update.addBindValue(hlsUrl);
    update.addBindValue(vid);
    update.addBindValue(uid);

    if (!update.exec())
    {
        qCritical("[video] update failed: %s", qPrintable(update.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("更新失败"));
        return;
    }
    Cache::instance().invalidateVideo(vid);

    QSqlQuery query(db);
    query.prepare(QString::fromLatin1(kSelectColumns) + QStringLiteral(" WHERE v.id = ?"));
    query.addBindValue(vid);
    if (query.exec() && query.next())
        router::reply(session, frame.cmd, itemFromQuery(query));
    else
        router::reply(session, frame.cmd, QJsonObject{{QStringLiteral("vid"), static_cast<double>(vid)}});

    qInfo("[video] updated vid=%lld title=%s cat=%s status=%d",
          static_cast<long long>(vid), qPrintable(title), qPrintable(category), status);
}

void videohandler::handleVideoDelete(const vp::Frame &frame, ClientSession *session)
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
    QSqlQuery current(db);
    current.prepare(QStringLiteral("SELECT uid, category, raw_path, cover FROM video WHERE id = ?"));
    current.addBindValue(vid);
    if (!current.exec() || !current.next())
    {
        router::replyError(session, frame.cmd, vp::ERR_NOT_FOUND, QStringLiteral("视频不存在"));
        return;
    }
    if (current.value(0).toLongLong() != uid)
    {
        router::replyError(session, frame.cmd, vp::ERR_NOT_FOUND, QStringLiteral("视频不存在"));
        return;
    }

    const QString category = current.value(1).toString();
    const QString rawPath = current.value(2).toString();
    const QString cover = current.value(3).toString();

    QSqlQuery remove(db);
    remove.prepare(QStringLiteral("DELETE FROM video WHERE id = ? AND uid = ?"));
    remove.addBindValue(vid);
    remove.addBindValue(uid);
    if (!remove.exec())
    {
        qCritical("[video] delete failed: %s", qPrintable(remove.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("删除失败"));
        return;
    }

    Cache::instance().invalidateVideo(vid);

    // 先删库再删文件：库删成功而文件残留只是占空间，反过来会留下打不开的记录
    QDir(categories::hlsDir(mediaRoot(), category, vid)).removeRecursively();
    if (!rawPath.isEmpty())
        QFile::remove(rawPath);
    if (!cover.isEmpty())
        QFile::remove(mediaRoot() + cover);

    QJsonObject out;
    out.insert(QStringLiteral("vid"), static_cast<double>(vid));
    router::reply(session, frame.cmd, out);
    qInfo("[video] deleted vid=%lld cat=%s", static_cast<long long>(vid), qPrintable(category));
}


void videohandler::handleVideoRetry(const vp::Frame &frame, ClientSession *session)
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

    QSqlQuery current(Db::instance().database());
    current.prepare(QStringLiteral(
                        "SELECT uid, category, raw_path, status FROM video WHERE id = ?"));
    current.addBindValue(vid);
    if (!current.exec() || !current.next())
    {
        router::replyError(session, frame.cmd, vp::ERR_NOT_FOUND, QStringLiteral("视频不存在"));
        return;
    }
    if (current.value(0).toLongLong() != uid)
    {
        router::replyError(session, frame.cmd, vp::ERR_NOT_FOUND, QStringLiteral("视频不存在"));
        return;
    }

    const QString category = current.value(1).toString();
    const QString rawPath = current.value(2).toString();
    if (rawPath.isEmpty() || !QFileInfo::exists(rawPath))
    {
        // 源文件已经没了，重试也只会再失败一次，直接如实告诉调用方
        router::replyError(session, frame.cmd, vp::ERR_NOT_FOUND,
                           QStringLiteral("源文件已丢失，无法重试（请重新上传）"));
        return;
    }

    QSqlQuery reset(Db::instance().database());
    reset.prepare(QStringLiteral(
                      "UPDATE video SET status = 0, hls_url = '' WHERE id = ? AND uid = ?"));
    reset.addBindValue(vid);
    reset.addBindValue(uid);
    if (!reset.exec())
    {
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("重置状态失败"));
        return;
    }

    Cache::instance().invalidateVideo(vid);

    // 重试时可选精确模式：重编码成 2 秒关键帧，解决"跳转不精确"
    const bool precise = in.value(QStringLiteral("precise")).toBool(false);
    Transcoder::instance().enqueue(vid, rawPath, category, precise);

    QJsonObject out;
    out.insert(QStringLiteral("vid"), static_cast<double>(vid));
    out.insert(QStringLiteral("status"), 0);
    router::reply(session, frame.cmd, out);
    qInfo("[video] retry transcode vid=%lld cat=%s", static_cast<long long>(vid), qPrintable(category));
}


void videohandler::handleViewReport(const vp::Frame &frame, ClientSession *session)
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

    // ---- 快路径：去重 + 计数都在 Redis，请求线程不写库 ----
    // 去重：SET NX EX 300（替换原来只增不删的静态 QHash，顺带修掉内存泄漏）
    // 计数：总值键 vp:vw:t 与待回写增量 vp:vw:d 一起 +1，定时 flush 回 MySQL
    if (Cache::instance().usable())
    {
        bool wasSet = false;
        if (Cache::instance().setNxEx(QStringLiteral("vp:vd:%1:%2").arg(uid).arg(vid),
                                      QStringLiteral("1"), 300, &wasSet))
        {
            const bool counted = wasSet;
            qint64 views = 0;
            const bool ok = counted ? bumpViewTotal(vid, &views) : ensureViewTotal(vid, &views);
            if (ok)
            {
                QJsonObject out;
                out.insert(QStringLiteral("vid"), static_cast<double>(vid));
                out.insert(QStringLiteral("views"), static_cast<int>(views));
                out.insert(QStringLiteral("counted"), counted);
                router::reply(session, frame.cmd, out);
                return;
            }
            // Redis 中途失败 → 落回下面的 DB 路径，保证本次上报不丢
        }
    }

    // ---- 降级路径（cache.enabled=0 或 Redis 不可用）：保留原有 DB 逻辑 ----
    // 5 分钟内同一个人重复点开同一部片子不重复计数（拖动进度、暂停继续都不该刷量）
    static QHash<QString, qint64> recent;
    const QString key = QStringLiteral("%1:%2").arg(uid).arg(vid);
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (recent.contains(key) && now - recent.value(key) < 300)
    {
        QSqlQuery peek(Db::instance().database());
        peek.prepare(QStringLiteral("SELECT views FROM video WHERE id = ?"));
        peek.addBindValue(vid);
        QJsonObject out;
        out.insert(QStringLiteral("vid"), static_cast<double>(vid));
        out.insert(QStringLiteral("views"), (peek.exec() && peek.next()) ? peek.value(0).toInt() : 0);
        out.insert(QStringLiteral("counted"), false);
        router::reply(session, frame.cmd, out);
        return;
    }
    recent.insert(key, now);

    QSqlQuery bump(Db::instance().database());
    bump.prepare(QStringLiteral("UPDATE video SET views = views + 1 WHERE id = ?"));
    bump.addBindValue(vid);
    if (!bump.exec())
    {
        qCritical("[video] view report failed: %s", qPrintable(bump.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("统计失败"));
        return;
    }

    QSqlQuery read(Db::instance().database());
    read.prepare(QStringLiteral("SELECT views FROM video WHERE id = ?"));
    read.addBindValue(vid);
    const int views = (read.exec() && read.next()) ? read.value(0).toInt() : 0;

    QJsonObject out;
    out.insert(QStringLiteral("vid"), static_cast<double>(vid));
    out.insert(QStringLiteral("views"), views);
    out.insert(QStringLiteral("counted"), true);
    router::reply(session, frame.cmd, out);
}

void videohandler::flushViewCounts()
{
    if (!Cache::instance().usable())
        return;

    const QString dirtyKey = QStringLiteral("vp:vw:dirty");
    QStringList dirty;
    if (!Cache::instance().smembers(dirtyKey, &dirty) || dirty.isEmpty())
        return;

    // Redis 6.0 没有 GETDEL：用 Lua 原子地"取增量并删除"，避免与并发的 INCR 打架
    static const QString kLua = QStringLiteral(
                "local v = redis.call('GET', KEYS[1]) "
                "if v then redis.call('DEL', KEYS[1]) end "
                "return v");

    for (const QString &vidStr : dirty)
    {
        const qint64 vid = vidStr.toLongLong();
        if (vid <= 0)
        {
            Cache::instance().srem(dirtyKey, vidStr);
            continue;
        }

        QString deltaStr;
        if (!Cache::instance().eval(kLua, QStringList() << QStringLiteral("vp:vw:d:%1").arg(vid),
                                    QStringList(), &deltaStr))
        {
            continue;                       // Redis 出错：留在 dirty 里下轮再试
        }

        const qint64 delta = deltaStr.toLongLong();
        if (delta <= 0)
        {
            Cache::instance().srem(dirtyKey, vidStr);
            continue;
        }

        QSqlQuery up(Db::instance().database());
        up.prepare(QStringLiteral("UPDATE video SET views = views + ? WHERE id = ?"));
        up.addBindValue(delta);
        up.addBindValue(vid);
        if (!up.exec())
        {
            qWarning("[view] flush failed vid=%lld delta=%lld: %s",
                     static_cast<long long>(vid), static_cast<long long>(delta),
                     qPrintable(up.lastError().text()));
            // 增量放回去，下轮重试：最多 60 秒内的计数不会丢
            Cache::instance().incrBy(QStringLiteral("vp:vw:d:%1").arg(vid), delta);
            continue;
        }
        // 成功（视频已删则为 0 行受影响，增量作废）
        Cache::instance().srem(dirtyKey, vidStr);
    }
}
