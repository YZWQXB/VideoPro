#include "uploadhandler.h"

#include "../core/clientsession.h"
#include "../core/router.h"
#include "../db/db.h"
#include "../service/cache.h"
#include "../service/transcoder.h"
#include "categories.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QCoreApplication>
#include <QHash>
#include <QJsonDocument>
#include <QPointer>
#include <QRunnable>
#include <QSet>
#include <QSqlError>
#include <QThreadPool>
#include <QTimer>
#include <functional>
#include <QSqlQuery>
#include <QStorageInfo>
#include <QUuid>

namespace {

constexpr qint64 kMinFreeBytes = 2LL * 1024 * 1024 * 1024;   // 剩余空间低于 2 GiB 直接拒收
constexpr int      kDefaultChunk = 1024 * 1024;              // 与客户端协商的默认分片大小
const char        *kChunkSeparator = "\n";

QString mediaRoot()
{
    static const QString root = Db::instance()
            .configValue(QStringLiteral("media/root"), QStringLiteral("/var/media")).toString();
    return root;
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


/// 线程池任务：把阻塞 I/O（分片落盘、合并大文件）从事件循环里搬走。
/// 注意只做文件操作，不在工作线程碰 QSqlDatabase / socket。
class IoTask : public QRunnable
{
public:
    explicit IoTask(std::function<void()> fn) : m_fn(std::move(fn)) {}
    void run() override { m_fn(); }

private:
    std::function<void()> m_fn;
};

constexpr int     kFlushEveryChunks = 10;      // 每完成 10 片刷一次 upload_task.chunk_done
constexpr qint64  kStateIdleMs = 30 * 60 * 1000;

/// 上传任务的在途状态（进程内）。
/// 原来每片 2 条 SQL（SELECT 任务 + UPDATE chunk_done）；现在只在首个分片载入一次，
/// 之后纯内存计数，按 10 片 / 200ms 定时批量刷库。
struct UploadState
{
    qint64 uid = 0;
    int chunkTotal = 0;
    int chunkDone = 0;
    int unflushed = 0;
    bool dirty = false;
    qint64 touchedMs = 0;
};

QHash<QString, UploadState> g_states;
QSet<QString> g_finishing;                     // 正在后台合并的 uploadId（防重复收尾）

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString partPath(const QString &dir, int index)
{
    return QStringLiteral("%1/%2.part").arg(dir).arg(index);
}

/// 读在途状态；内存没有就从库里载入，并用磁盘上连续存在的 .part 把落后进度补齐
bool loadState(const QString &uploadId, qint64 uid, UploadState *out)
{
    const auto it = g_states.constFind(uploadId);
    if (it != g_states.constEnd())
    {
        if (it->uid != uid)
            return false;
        *out = it.value();
        return true;
    }

    QSqlQuery task(Db::instance().database());
    task.prepare(QStringLiteral(
                     "SELECT chunk_total, chunk_done FROM upload_task "
                     "WHERE upload_id = ? AND uid = ? AND status = 0"));
    task.addBindValue(uploadId);
    task.addBindValue(uid);
    if (!task.exec() || !task.next())
        return false;

    UploadState st;
    st.uid = uid;
    st.chunkTotal = task.value(0).toInt();
    const int dbDone = task.value(1).toInt();
    st.chunkDone = dbDone;
    const QString dir = rawDirOf(uploadId);
    while (st.chunkDone < st.chunkTotal && QFile::exists(partPath(dir, st.chunkDone)))
        ++st.chunkDone;
    st.dirty = st.chunkDone > dbDone;
    st.touchedMs = nowMs();
    g_states.insert(uploadId, st);
    *out = st;
    return true;
}

/// 把 chunk_done 写回库（force=false 时只在积满 kFlushEveryChunks 才写）
void flushState(const QString &uploadId, bool force)
{
    QHash<QString, UploadState>::iterator it = g_states.find(uploadId);
    if (it == g_states.end() || !it.value().dirty)
        return;
    if (!force && it.value().unflushed < kFlushEveryChunks)
        return;

    UploadState &st = it.value();
    QSqlQuery up(Db::instance().database());
    up.prepare(QStringLiteral("UPDATE upload_task SET chunk_done = ? WHERE upload_id = ?"));
    up.addBindValue(st.chunkDone);
    up.addBindValue(uploadId);
    if (!up.exec())
    {
        qWarning("[upload] flush chunk_done failed (%s): %s",
                 qPrintable(uploadId), qPrintable(up.lastError().text()));
        return;                                // 保持 dirty，下轮再刷
    }
    st.dirty = false;
    st.unflushed = 0;
}

/// 分片写完回到主线程：更新计数、必要时刷库、回包
void onChunkWritten(const QPointer<ClientSession> &guard, quint16 cmd, const QString &uploadId,
                    qint64 uid, int index, bool ok, const QString &err)
{
    ClientSession *session = guard.data();
    if (!ok)
    {
        qCritical("[upload] %s", qPrintable(err));
        if (session != nullptr)
            router::replyError(session, cmd, vp::ERR_INTERNAL, QStringLiteral("写入分片失败"));
        return;
    }

    UploadState st;
    if (!loadState(uploadId, uid, &st))
    {
        if (session != nullptr)
            router::replyError(session, cmd, vp::ERR_UPLOAD_STATE,
                               QStringLiteral("上传任务不存在或已完成"));
        return;
    }
    if (index >= st.chunkDone && index < st.chunkTotal)
    {
        st.chunkDone = index + 1;
        st.unflushed += 1;
        st.dirty = true;
        st.touchedMs = nowMs();
        g_states.insert(uploadId, st);
        if (st.unflushed >= kFlushEveryChunks)
            flushState(uploadId, false);
    }

    if (session != nullptr)
    {
        QJsonObject out;
        out.insert(QStringLiteral("index"), index);
        out.insert(QStringLiteral("chunkDone"), st.chunkDone);
        router::reply(session, cmd, out);
    }
}

/// 合并完成回到主线程：校验大小、入库、归档、触发转码、回包
void onFinishMerged(const QPointer<ClientSession> &guard, quint16 cmd, const QString &uploadId,
                    qint64 uid, const QString &fileName, qint64 totalSize,
                    const QString &title, const QString &category, bool precise,
                    const QString &mergedPath, const QString &err)
{
    g_finishing.remove(uploadId);
    ClientSession *session = guard.data();

    auto fail = [&](int code, const QString &msg) {
        if (session != nullptr)
            router::replyError(session, cmd, code, msg);
    };

    if (!err.isEmpty())
    {
        QFile::remove(mergedPath);
        fail(err.startsWith(QStringLiteral("缺少分片")) ? vp::ERR_UPLOAD_STATE : vp::ERR_INTERNAL, err);
        return;
    }

    const qint64 actualSize = QFileInfo(mergedPath).size();
    if (actualSize != totalSize)
    {
        QFile::remove(mergedPath);
        fail(vp::ERR_UPLOAD_STATE,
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
        QFile::remove(mergedPath);
        fail(vp::ERR_INTERNAL, QStringLiteral("入库失败"));
        return;
    }
    const qint64 vid = insert.lastInsertId().toLongLong();

    // 源文件搬进分类目录：/var/media/categories/<category>/<vid>.<ext>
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
            fail(vp::ERR_INTERNAL, QStringLiteral("归档到分类目录失败"));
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

    g_states.remove(uploadId);
    QDir(rawDirOf(uploadId)).removeRecursively();

    // 转码异步排队，立刻回包——不能让客户端等 ffmpeg 跑完
    Transcoder::instance().enqueue(vid, finalPath, category, precise);
    // 新视频入库：让列表/总数/推荐池缓存失效，避免"刚传完刷不出来"
    Cache::instance().invalidateVideoLists();

    qInfo("[upload] finished uid=%lld vid=%lld cat=%s size=%lld -> %s",
          static_cast<long long>(uid), static_cast<long long>(vid),
          qPrintable(category), static_cast<long long>(actualSize), qPrintable(finalPath));

    if (session != nullptr)
    {
        QJsonObject out;
        out.insert(QStringLiteral("vid"), static_cast<double>(vid));
        out.insert(QStringLiteral("status"), 0);
        router::reply(session, cmd, out);
    }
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
        const QString uploadId = find.value(0).toString();
        QDir().mkpath(rawDirOf(uploadId));
        UploadState st;
        const int done = loadState(uploadId, uid, &st) ? st.chunkDone : find.value(1).toInt();
        QJsonObject out;
        out.insert(QStringLiteral("uploadId"), uploadId);
        out.insert(QStringLiteral("chunkTotal"), chunkTotal);
        out.insert(QStringLiteral("chunkDone"), done);
        qInfo("[upload] resume uid=%lld file=%s done=%d", static_cast<long long>(uid),
              qPrintable(fileName), done);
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

    {
        UploadState st;
        st.uid = uid;
        st.chunkTotal = chunkTotal;
        st.chunkDone = 0;
        st.touchedMs = nowMs();
        g_states.insert(uploadId, st);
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

    // 状态走内存（首个分片或重连时载入一次）：不再每片 SELECT/UPDATE upload_task
    UploadState st;
    if (!loadState(uploadId, uid, &st))
    {
        router::replyError(session, frame.cmd, vp::ERR_UPLOAD_STATE, QStringLiteral("上传任务不存在或已完成"));
        return;
    }

    if (index < st.chunkDone)
    {
        // 重复分片：直接回成功，客户端可安全重发（幂等）
        QJsonObject out;
        out.insert(QStringLiteral("index"), index);
        out.insert(QStringLiteral("chunkDone"), st.chunkDone);
        router::reply(session, frame.cmd, out);
        return;
    }
    if (index > st.chunkDone || index >= st.chunkTotal)
    {
        router::replyError(session, frame.cmd, vp::ERR_UPLOAD_STATE,
                           QStringLiteral("分片序号不连续，期望 %1").arg(st.chunkDone));
        return;
    }

    // 落盘丢线程池：1 MiB 写盘虽是 page cache，但磁盘抖动时不能卡住事件循环。
    // 写完回到主线程再计数、回包（保持"回包即已落盘"的语义）。
    const QByteArray payloadCopy = payload;      // frame 在回调前就销毁了，必须拷贝
    const QString dir = rawDirOf(uploadId);
    const QPointer<ClientSession> guard(session);
    const quint16 cmd = frame.cmd;

    QThreadPool::globalInstance()->start(new IoTask([=]() {
        QString err;
        QFile part(partPath(dir, index));
        if (!part.open(QIODevice::WriteOnly))
        {
            err = QStringLiteral("写入分片失败: %1").arg(part.errorString());
        }
        else if (part.write(payloadCopy) != payloadCopy.size())
        {
            err = QStringLiteral("写入分片失败: %1").arg(part.errorString());
        }
        else if (!part.flush())
        {
            err = QStringLiteral("写入分片失败: %1").arg(part.errorString());
        }
        part.close();

        const bool ok = err.isEmpty();
        QTimer::singleShot(0, qApp, [=]() {
            onChunkWritten(guard, cmd, uploadId, uid, index, ok, err);
        });
    }));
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
    int chunkDone = task.value(3).toInt();
    const QString title = task.value(4).toString();
    const QString category = task.value(5).toString();

    // 内存里的 chunkDone 可能比库新（批量刷库前）；磁盘上连续存在的分片再兜底补齐
    UploadState st;
    if (loadState(uploadId, uid, &st))
        chunkDone = qMax(chunkDone, st.chunkDone);
    const QString partDir = rawDirOf(uploadId);
    while (chunkDone < chunkTotal && QFile::exists(partPath(partDir, chunkDone)))
        ++chunkDone;

    if (chunkDone != chunkTotal)
    {
        router::replyError(session, frame.cmd, vp::ERR_UPLOAD_STATE,
                           QStringLiteral("分片未收齐（%1/%2）").arg(chunkDone).arg(chunkTotal));
        return;
    }
    flushState(uploadId, true);

    if (g_finishing.contains(uploadId))
    {
        router::replyError(session, frame.cmd, vp::ERR_UPLOAD_STATE, QStringLiteral("正在合并中，请稍候"));
        return;
    }
    g_finishing.insert(uploadId);

    const QString mergedPath = QStringLiteral("%1/raw/%2.%3")
            .arg(mediaRoot()).arg(uploadId).arg(safeExtension(fileName));
    const bool precise = in.value(QStringLiteral("precise")).toBool(false);
    const QPointer<ClientSession> guard(session);
    const quint16 cmd = frame.cmd;

    // 合并大文件是纯磁盘拷贝（1GB 视频要读 1024 个分片再写 1GB），
    // 放在事件循环里会卡住所有请求几秒；丢线程池，完成后回主线程入库/回包。
    QThreadPool::globalInstance()->start(new IoTask([=]() {
        QString err;
        {
            QFile merged(mergedPath);
            if (!merged.open(QIODevice::WriteOnly))
            {
                err = QStringLiteral("无法创建合并文件");
            }
            else
            {
                for (int i = 0; i < chunkTotal && err.isEmpty(); ++i)
                {
                    QFile part(partPath(partDir, i));
                    if (!part.open(QIODevice::ReadOnly))
                    {
                        err = QStringLiteral("缺少分片 %1").arg(i);
                        break;
                    }
                    while (!part.atEnd())
                    {
                        const QByteArray buf = part.read(1 << 20);
                        if (buf.isEmpty())
                            break;
                        if (merged.write(buf) != buf.size())
                        {
                            err = QStringLiteral("合并写入失败");
                            break;
                        }
                    }
                    part.close();
                }
                if (err.isEmpty() && !merged.flush())
                    err = QStringLiteral("合并写入失败");
            }
        }
        if (!err.isEmpty())
            QFile::remove(mergedPath);

        QTimer::singleShot(0, qApp, [=]() {
            onFinishMerged(guard, cmd, uploadId, uid, fileName, totalSize,
                           title, category, precise, mergedPath, err);
        });
    }));
}

void uploadhandler::flushUploadStates()
{
    // 定时把内存进度刷回 upload_task（200ms 一次），并清理长时间不动的状态
    const qint64 now = nowMs();
    for (auto it = g_states.begin(); it != g_states.end(); ++it)
    {
        if (it.value().dirty)
        {
            QSqlQuery up(Db::instance().database());
            up.prepare(QStringLiteral("UPDATE upload_task SET chunk_done = ? WHERE upload_id = ?"));
            up.addBindValue(it.value().chunkDone);
            up.addBindValue(it.key());
            if (up.exec())
            {
                it.value().dirty = false;
                it.value().unflushed = 0;
            }
            else
            {
                qWarning("[upload] flush chunk_done failed (%s): %s",
                         qPrintable(it.key()), qPrintable(up.lastError().text()));
            }
        }
    }
    for (auto it = g_states.begin(); it != g_states.end(); )
    {
        if (!it.value().dirty && now - it.value().touchedMs > kStateIdleMs)
            it = g_states.erase(it);
        else
            ++it;
    }
}
