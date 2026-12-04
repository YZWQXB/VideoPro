#include "videohandler.h"

#include "../core/clientsession.h"
#include "../core/router.h"
#include "../db/db.h"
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

namespace {

QString mediaRoot()
{
    return Db::instance().configValue(QStringLiteral("media/root"),
                                      QStringLiteral("/var/media")).toString();
}

/// 库里只存相对路径（/hls/...），对外一律拼上配置里的 publicBase
QString withBase(const QString &path)
{
    if (path.isEmpty())
        return QString();
    if (path.startsWith(QStringLiteral("http"), Qt::CaseInsensitive))
        return path;    // 兼容早期直接写绝对地址的数据

    QString base = Db::instance()
            .configValue(QStringLiteral("media/publicBase"), QString())
            .toString();
    while (base.endsWith(QLatin1Char('/')))
        base.chop(1);
    return base + path;
}

/// 封面/缩略图单独一个 base：Qt 5.12(Windows) 没带 OpenSSL，走不了 https。
/// 视频流仍用 publicBase(https)，那边由 FFmpeg 处理（自带 TLS）。
QString coverBase()
{
    QString base = Db::instance()
            .configValue(QStringLiteral("media/coverBase"), QString())
            .toString();
    if (base.isEmpty())
        return QString();
    while (base.endsWith(QLatin1Char('/')))
        base.chop(1);
    return base;
}

QString coverUrlOf(const QString &path)
{
    if (path.isEmpty())
        return QString();
    const QString base = coverBase();
    return base.isEmpty() ? withBase(path) : base + path;
}

QJsonObject itemFromQuery(const QSqlQuery &query)
{
    QJsonObject item;
    item.insert(QStringLiteral("id"), static_cast<double>(query.value(0).toLongLong()));
    item.insert(QStringLiteral("title"), query.value(1).toString());
    item.insert(QStringLiteral("cover"), coverUrlOf(query.value(2).toString()));
    item.insert(QStringLiteral("category"), query.value(3).toString());
    item.insert(QStringLiteral("duration"), query.value(4).toInt());
    item.insert(QStringLiteral("hlsUrl"), withBase(query.value(5).toString()));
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
                        withBase(QStringLiteral("/media/%1/%2")
                                 .arg(query.value(3).toString(), fileName)));
        }
    }
    return item;
}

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
            item.insert(QStringLiteral("hlsUrl"), withBase(categories::hlsUrl(category, vid)));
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
        router::reply(session, frame.cmd, out);
        return;
    }

    // ---- 分支二：关键字搜索 / 不限分类（走 SQL）----
    QString where = QStringLiteral(" WHERE v.status = ?");
    QVariantList binds;
    binds << status;
    if (!keyword.isEmpty())
    {
        where += QStringLiteral(" AND v.title LIKE ?");
        binds << (QStringLiteral("%") + keyword + QStringLiteral("%"));
    }
    if (!category.isEmpty())
    {
        where += QStringLiteral(" AND v.category = ?");
        binds << category;
    }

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
    const int total = count.value(0).toInt();

    QSqlQuery query(db);
    query.prepare(QString::fromLatin1(kSelectColumns)
                  + where
                  + QStringLiteral(" ORDER BY v.created_at DESC, v.id DESC LIMIT ? OFFSET ?"));
    for (const QVariant &value : binds)
        query.addBindValue(value);
    query.addBindValue(size);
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

    router::reply(session, frame.cmd, itemFromQuery(query));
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
    QString base = Db::instance()
            .configValue(QStringLiteral("media/publicBase"), QString())
            .toString();
    while (base.endsWith(QLatin1Char('/')))
        base.chop(1);

    // 主播昵称一次性查出来，避免每个房间一条 SQL
    QHash<qint64, QString> nicks;
    {
        QSqlQuery query(Db::instance().database());
        query.prepare(QStringLiteral("SELECT id, nick FROM user"));
        if (query.exec())
        {
            while (query.next())
                nicks.insert(query.value(0).toLongLong(), query.value(1).toString());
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
