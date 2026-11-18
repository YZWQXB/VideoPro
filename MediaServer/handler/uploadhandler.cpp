#include "uploadhandler.h"

#include "../core/clientsession.h"
#include "../core/router.h"
#include "../db/db.h"
#include "../service/transcoder.h"
#include "categories.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSqlError>
#include <QSqlQuery>
#include <QStorageInfo>
#include <QUuid>

namespace {

constexpr qint64 kMinFreeBytes = 2LL * 1024 * 1024 * 1024;   // 剩余空间低于 2 GiB 直接拒收
constexpr int      kDefaultChunk = 1024 * 1024;              // 与客户端协商的默认分片大小
const char        *kChunkSeparator = "\n";

QString mediaRoot()
{
    return Db::instance().configValue(QStringLiteral("media/root"),
                                      QStringLiteral("/var/media")).toString();
}

QString rawDirOf(const QString &uploadId)
{
    return mediaRoot() + QStringLiteral("/raw/") + uploadId;
}

/// 只从文件名里取白名单后缀，绝不把文件名拼进落盘路径（防 ../ 穿越）
QString safeExtension(const QString &fileName)
{
    static const QStringList allowed = {
        QStringLiteral("mp4"), QStringLiteral("flv"), QStringLiteral("mkv"),
        QStringLiteral("mov"), QStringLiteral("avi")
    };
    const QString suffix = QFileInfo(fileName).suffix().toLower();
    return allowed.contains(suffix) ? suffix : QStringLiteral("mp4");
}

QJsonObject headOf(const QByteArray &body, QByteArray *payload)
{
    const int nl = body.indexOf(kChunkSeparator);
    if (nl <= 0)
    {
        payload->clear();
        return QJsonObject();
    }
    *payload = body.mid(nl + 1);
    return QJsonDocument::fromJson(body.left(nl)).object();
}

} // namespace

void uploadhandler::handleInit(const vp::Frame &frame, ClientSession *session)
{
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    // body 里混着 token，先剥掉再看业务字段
    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();
    const QString fileName = in.value(QStringLiteral("file")).toString().trimmed();
    const qint64 totalSize = static_cast<qint64>(in.value(QStringLiteral("size")).toDouble());
    const int chunkSize = in.value(QStringLiteral("chunkSize")).toInt(kDefaultChunk);
    const QString title = in.value(QStringLiteral("title")).toString().trimmed();
    const QString category = in.value(QStringLiteral("category")).toString().trimmed();

    if (fileName.isEmpty() || totalSize <= 0 || chunkSize <= 0)
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("文件名或大小无效"));
        return;
    }

    // 分类是必填项：管理端不选分类就不让传，避免出现"无归属"的视频
    if (!categories::isValid(category))
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM,
                           QStringLiteral("请选择视频分类（动画/知识/音乐/游戏/科技/娱乐）"));
        return;
    }

    const QStorageInfo storage(mediaRoot());
    if (storage.isValid() && storage.bytesAvailable() < kMinFreeBytes)
    {
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("服务器空间不足"));
        return;
    }

    const int chunkTotal = int((totalSize + chunkSize - 1) / chunkSize);

    // 同名同大小的未完成任务视为续传，复用 uploadId，避免断点重传
    QSqlQuery find(Db::instance().database());
    find.prepare(QStringLiteral(
                     "SELECT upload_id, chunk_done FROM upload_task "
                     "WHERE uid = ? AND file_name = ? AND total_size = ? AND status = 0 "
                     "AND created_at > NOW() - INTERVAL 24 HOUR "
                     "ORDER BY created_at DESC LIMIT 1"));
    find.addBindValue(uid);
    find.addBindValue(fileName);
    find.addBindValue(totalSize);

    if (find.exec() && find.next())
    {
        QJsonObject out;
        out.insert(QStringLiteral("uploadId"), find.value(0).toString());
        out.insert(QStringLiteral("chunkTotal"), chunkTotal);
        out.insert(QStringLiteral("chunkDone"), find.value(1).toInt());
        qInfo("[upload] resume uid=%lld file=%s", static_cast<long long>(uid), qPrintable(fileName));
        router::reply(session, frame.cmd, out);
        return;
    }

    // 同上：不用 QUuid::WithoutBraces，手动去括号
    QString uploadId = QUuid::createUuid().toString();
    uploadId.remove(QLatin1Char('{'));
    uploadId.remove(QLatin1Char('}'));
    QDir().mkpath(rawDirOf(uploadId));

    QSqlQuery insert(Db::instance().database());
    insert.prepare(QStringLiteral(
                       "INSERT INTO upload_task (upload_id, uid, file_name, total_size, "
                       "chunk_size, chunk_total, title, category) VALUES (?, ?, ?, ?, ?, ?, ?, ?)"));
    insert.addBindValue(uploadId);
    insert.addBindValue(uid);
    insert.addBindValue(fileName.left(255));
    insert.addBindValue(totalSize);
    insert.addBindValue(chunkSize);
    insert.addBindValue(chunkTotal);
    insert.addBindValue(title.isEmpty() ? QFileInfo(fileName).completeBaseName() : title.left(128));
    insert.addBindValue(category.left(16));

    if (!insert.exec())
    {
        qCritical("[upload] insert task failed: %s", qPrintable(insert.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("创建上传任务失败"));
        return;
    }

    QJsonObject out;
    out.insert(QStringLiteral("uploadId"), uploadId);
    out.insert(QStringLiteral("chunkTotal"), chunkTotal);
    out.insert(QStringLiteral("chunkDone"), 0);
    qInfo("[upload] init uid=%lld file=%s chunks=%d",
          static_cast<long long>(uid), qPrintable(fileName), chunkTotal);
    router::reply(session, frame.cmd, out);
}

void uploadhandler::handleChunk(const vp::Frame &frame, ClientSession *session)
{
    // 分片都在登录后的同一条连接上发，直接复用会话身份：
    // 每片再带一次 token 虽然只有 36 字节，但没有意义。
    qint64 uid = 0;
    if (session->isAuthed())
        uid = session->uid();
    else if (!router::requireAuth(frame, session, &uid))
        return;

    QByteArray payload;
    const QJsonObject head = headOf(frame.body, &payload);
    const QString uploadId = head.value(QStringLiteral("uploadId")).toString();
    const int index = head.value(QStringLiteral("index")).toInt(-1);
    const int declaredSize = head.value(QStringLiteral("size")).toInt(-1);

    if (uploadId.isEmpty() || index < 0 || declaredSize < 0)
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("分片头无效"));
        return;
    }
    if (payload.size() != declaredSize)
    {
        // 长度不一致说明分帧或传输出了问题，宁可拒收也不能写坏文件
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("分片长度与声明不符"));
        return;
    }

    QSqlQuery task(Db::instance().database());
    task.prepare(QStringLiteral(
                     "SELECT chunk_total, chunk_done FROM upload_task "
                     "WHERE upload_id = ? AND uid = ? AND status = 0"));
    task.addBindValue(uploadId);
    task.addBindValue(uid);

    if (!task.exec() || !task.next())
    {
        router::replyError(session, frame.cmd, vp::ERR_UPLOAD_STATE, QStringLiteral("上传任务不存在或已完成"));
        return;
    }

    const int chunkTotal = task.value(0).toInt();
    const int chunkDone = task.value(1).toInt();

    if (index < chunkDone)
    {
        // 重复分片：直接回成功，客户端可安全重发（幂等）
        QJsonObject out;
        out.insert(QStringLiteral("index"), index);
        out.insert(QStringLiteral("chunkDone"), chunkDone);
        router::reply(session, frame.cmd, out);
        return;
    }
    if (index > chunkDone || index >= chunkTotal)
    {
        router::replyError(session, frame.cmd, vp::ERR_UPLOAD_STATE,
                           QStringLiteral("分片序号不连续，期望 %1").arg(chunkDone));
        return;
    }

    QDir().mkpath(rawDirOf(uploadId));
    QFile part(QStringLiteral("%1/%2.part").arg(rawDirOf(uploadId)).arg(index));
    if (!part.open(QIODevice::WriteOnly))
    {
        qCritical("[upload] open part failed: %s", qPrintable(part.errorString()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("写入分片失败"));
        return;
    }
    part.write(payload);
    part.close();

    QSqlQuery update(Db::instance().database());
    update.prepare(QStringLiteral("UPDATE upload_task SET chunk_done = chunk_done + 1 WHERE upload_id = ?"));
    update.addBindValue(uploadId);
    update.exec();

    QJsonObject out;
    out.insert(QStringLiteral("index"), index);
    out.insert(QStringLiteral("chunkDone"), chunkDone + 1);
    router::reply(session, frame.cmd, out);
}

void uploadhandler::handleFinish(const vp::Frame &frame, ClientSession *session)
{
    qint64 uid = 0;
    if (!router::requireAuth(frame, session, &uid))
        return;

    const QJsonObject in = QJsonDocument::fromJson(frame.body).object();
    const QString uploadId = in.value(QStringLiteral("uploadId")).toString();
    if (uploadId.isEmpty())
    {
        router::replyError(session, frame.cmd, vp::ERR_BAD_PARAM, QStringLiteral("缺少 uploadId"));
        return;
    }

    QSqlQuery task(Db::instance().database());
    task.prepare(QStringLiteral(
                     "SELECT file_name, total_size, chunk_total, chunk_done, title, category "
                     "FROM upload_task WHERE upload_id = ? AND uid = ? AND status = 0"));
    task.addBindValue(uploadId);
    task.addBindValue(uid);

    if (!task.exec() || !task.next())
    {
        router::replyError(session, frame.cmd, vp::ERR_UPLOAD_STATE, QStringLiteral("上传任务不存在或已完成"));
        return;
    }

    const QString fileName = task.value(0).toString();
    const qint64 totalSize = task.value(1).toLongLong();
    const int chunkTotal = task.value(2).toInt();
    const int chunkDone = task.value(3).toInt();
    const QString title = task.value(4).toString();
    const QString category = task.value(5).toString();

    if (chunkDone != chunkTotal)
    {
        router::replyError(session, frame.cmd, vp::ERR_UPLOAD_STATE,
                           QStringLiteral("分片未收齐（%1/%2）").arg(chunkDone).arg(chunkTotal));
        return;
    }

    const QString mergedPath = QStringLiteral("%1/raw/%2.%3")
            .arg(mediaRoot(), uploadId, safeExtension(fileName));

    QFile merged(mergedPath);
    if (!merged.open(QIODevice::WriteOnly))
    {
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("无法创建合并文件"));
        return;
    }

    for (int i = 0; i < chunkTotal; ++i)
    {
        QFile part(QStringLiteral("%1/raw/%2/%3.part").arg(mediaRoot(), uploadId).arg(i));
        if (!part.open(QIODevice::ReadOnly))
        {
            merged.close();
            merged.remove();
            router::replyError(session, frame.cmd, vp::ERR_UPLOAD_STATE,
                               QStringLiteral("缺少分片 %1").arg(i));
            return;
        }
        merged.write(part.readAll());
        part.close();
    }
    merged.close();

    const qint64 actualSize = QFileInfo(mergedPath).size();
    if (actualSize != totalSize)
    {
        QFile::remove(mergedPath);
        router::replyError(session, frame.cmd, vp::ERR_UPLOAD_STATE,
                           QStringLiteral("合并后大小不符（%1/%2）").arg(actualSize).arg(totalSize));
        return;
    }

    QSqlQuery insert(Db::instance().database());
    insert.prepare(QStringLiteral(
                       "INSERT INTO video (uid, title, category, raw_path, status) "
                       "VALUES (?, ?, ?, ?, 0)"));
    insert.addBindValue(uid);
    insert.addBindValue(title.isEmpty() ? QFileInfo(fileName).completeBaseName() : title);
    insert.addBindValue(categories::isValid(category) ? category : QStringLiteral("knowledge"));
    insert.addBindValue(mergedPath);

    if (!insert.exec())
    {
        qCritical("[upload] insert video failed: %s", qPrintable(insert.lastError().text()));
        router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("入库失败"));
        return;
    }

    const qint64 vid = insert.lastInsertId().toLongLong();

    // 源文件搬进分类目录：/var/media/categories/<category>/<vid>.<ext>
    // 这样"分类文件夹"就是磁盘上真实存在的结构，运维按目录就能查/备份/清理。
    const QString finalPath = QStringLiteral("%1/%2.%3")
            .arg(categories::sourceDir(mediaRoot(), category))
            .arg(vid)
            .arg(safeExtension(fileName));
    QDir().mkpath(QFileInfo(finalPath).absolutePath());
    if (QFile::exists(finalPath))
        QFile::remove(finalPath);
    if (!QFile::rename(mergedPath, finalPath))
    {
        // 跨文件系统 rename 会失败，退化成 copy + remove
        if (!QFile::copy(mergedPath, finalPath))
        {
            qCritical("[upload] move to category dir failed: %s", qPrintable(finalPath));
            router::replyError(session, frame.cmd, vp::ERR_INTERNAL, QStringLiteral("归档到分类目录失败"));
            return;
        }
        QFile::remove(mergedPath);
    }

    QSqlQuery fixPath(Db::instance().database());
    fixPath.prepare(QStringLiteral("UPDATE video SET raw_path = ? WHERE id = ?"));
    fixPath.addBindValue(finalPath);
    fixPath.addBindValue(vid);
    fixPath.exec();

    QSqlQuery mark(Db::instance().database());
    mark.prepare(QStringLiteral("UPDATE upload_task SET status = 1 WHERE upload_id = ?"));
    mark.addBindValue(uploadId);
    mark.exec();

    // 分片目录已经没用了，清掉避免磁盘越用越多
    QDir(rawDirOf(uploadId)).removeRecursively();

    // 转码异步排队，立刻回包——不能让客户端等 ffmpeg 跑完
    // precise=true：客户端在设置里开了"精确跳转"，走重编码（较慢但可精确 seek）
    const bool precise = in.value(QStringLiteral("precise")).toBool(false);
    Transcoder::instance().enqueue(vid, finalPath, category, precise);

    QJsonObject out;
    out.insert(QStringLiteral("vid"), static_cast<double>(vid));
    out.insert(QStringLiteral("status"), 0);
    qInfo("[upload] finished uid=%lld vid=%lld cat=%s size=%lld -> %s",
          static_cast<long long>(uid), static_cast<long long>(vid),
          qPrintable(category), actualSize, qPrintable(finalPath));
    router::reply(session, frame.cmd, out);
}
