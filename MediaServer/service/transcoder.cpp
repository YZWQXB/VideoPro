#include "transcoder.h"
#include "cache.h"

#include "../db/db.h"
#include "../handler/categories.h"

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QSqlError>
#include <QSqlQuery>

namespace {

QString mediaRoot()
{
    return Db::instance().configValue(QStringLiteral("media/root"),
                                      QStringLiteral("/var/media")).toString();
}

int hlsSeconds()
{
    return Db::instance().configValue(QStringLiteral("media/hlsTime"), 6).toInt();
}

} // namespace

Transcoder &Transcoder::instance()
{
    static Transcoder instance;
    return instance;
}

Transcoder::Transcoder(QObject *parent) :
    QObject(parent),
    m_process(nullptr),
    m_running(false)
{
    m_timeout.setSingleShot(true);
    m_timeout.setInterval(10 * 60 * 1000);   // 10 分钟没转完就判失败，免得卡住整个队列
    connect(&m_timeout, &QTimer::timeout, this, &Transcoder::onTimeout);
}

void Transcoder::enqueue(qint64 vid, const QString &rawPath, const QString &category, bool precise)
{
    if (vid <= 0 || rawPath.isEmpty())
        return;
    // C++11 下带默认成员初始化的聚合体不能用花括号初始化，逐字段赋值
    Job job;
    job.vid = vid;
    job.rawPath = rawPath;
    job.category = categories::isValid(category) ? category : QStringLiteral("knowledge");
    job.precise = precise;   // 精确跳转：重编码 + 2 秒关键帧
    m_queue.enqueue(job);
    qInfo("[transcode] queued vid=%lld cat=%s (queue=%d)",
          static_cast<long long>(vid), qPrintable(job.category), int(m_queue.size()));
    startNext();
}

void Transcoder::resumePending()
{
    QSqlQuery query(Db::instance().database());
    query.prepare(QStringLiteral(
                      "SELECT id, raw_path, category FROM video WHERE status = 0 AND raw_path <> ''"));
    if (!query.exec())
    {
        qCritical("[transcode] scan pending failed: %s", qPrintable(query.lastError().text()));
        return;
    }

    while (query.next())
    {
        const qint64 vid = query.value(0).toLongLong();
        const QString path = query.value(1).toString();
        const QString category = query.value(2).toString();
        if (!QFileInfo::exists(path))
        {
            // 源文件没了，继续排队只会永远失败，直接标成失败
            updateStatus(vid, 2, QString(), 0);
            continue;
        }
        enqueue(vid, path, category);
    }
}

void Transcoder::startNext()
{
    if (m_running || m_queue.isEmpty())
        return;

    m_current = m_queue.dequeue();
    m_running = true;

    // 切片按分类分目录：/var/media/hls/<category>/<vid>/
    const QString outDir = categories::hlsDir(mediaRoot(), m_current.category, m_current.vid);
    QDir().mkpath(outDir);

    // 先取时长：ffprobe 走容器元数据，比转码后再算快得多
    const int duration = probeDuration(m_current.rawPath);

    m_process = new QProcess(this);
    connect(m_process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this](int exitCode, QProcess::ExitStatus) { onProcessFinished(exitCode); });
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        qCritical("[transcode] process error: %s", qPrintable(m_process->errorString()));
    });

    // 两套参数：
    //  - 默认 copy：几乎零 CPU，但切片只能切在源关键帧上（间隔 5-10 秒），跳转颗粒粗
    //  - precise：重编码 + 每 2 秒强制关键帧，跳转精确，代价是 CPU 与转码时间
    QStringList args = {
        QStringLiteral("-y"),
        QStringLiteral("-i"), m_current.rawPath
    };
    if (m_current.precise)
    {
        args << QStringLiteral("-c:v") << QStringLiteral("libx264")
             << QStringLiteral("-preset") << QStringLiteral("veryfast")
             << QStringLiteral("-crf") << QStringLiteral("23")
             << QStringLiteral("-g") << QStringLiteral("48")
             << QStringLiteral("-keyint_min") << QStringLiteral("48")
             << QStringLiteral("-sc_threshold") << QStringLiteral("0")
             << QStringLiteral("-force_key_frames") << QStringLiteral("expr:gte(t,n_forced*2)")
             << QStringLiteral("-c:a") << QStringLiteral("copy");
    }
    else
    {
        args << QStringLiteral("-c") << QStringLiteral("copy");   // 不重编码，几乎零 CPU
    }
    args << QStringLiteral("-f") << QStringLiteral("hls")
        << QStringLiteral("-hls_time") << QString::number(m_current.precise ? 2 : hlsSeconds())
        << QStringLiteral("-hls_list_size") << QStringLiteral("0")
        << QStringLiteral("-hls_segment_filename") << outDir + QStringLiteral("/seg_%03d.ts")
        << outDir + QStringLiteral("/index.m3u8");

    qInfo("[transcode] start vid=%lld duration=%ds", static_cast<long long>(m_current.vid), duration);
    m_timeout.start();
    m_process->start(QStringLiteral("ffmpeg"), args);
}

void Transcoder::onProcessFinished(int exitCode)
{
    m_timeout.stop();

    const QString outDir = categories::hlsDir(mediaRoot(), m_current.category, m_current.vid);
    const QString playlist = outDir + QStringLiteral("/index.m3u8");
    const bool ok = (exitCode == 0) && QFileInfo::exists(playlist) && QFileInfo(playlist).size() > 0;

    if (ok)
    {
        const QString relative = categories::hlsUrl(m_current.category, m_current.vid);
        updateStatus(m_current.vid, 1, relative, probeDuration(m_current.rawPath));
        qInfo("[transcode] done vid=%lld cat=%s -> %s",
              static_cast<long long>(m_current.vid), qPrintable(m_current.category),
              qPrintable(relative));

        // 抽一帧当封面：列表卡片默认显示缩略图，没有封面就只能画渐变占位
        const QString cover = makeCover(m_current.vid, m_current.rawPath);
        if (!cover.isEmpty())
            updateCover(m_current.vid, cover);
    }
    else
    {
        const QByteArray stderrTail = m_process != nullptr ? m_process->readAllStandardError().right(2048)
                                                           : QByteArray();
        qWarning("[transcode] failed vid=%lld exit=%d\n%s",
                 static_cast<long long>(m_current.vid), exitCode, stderrTail.constData());
        updateStatus(m_current.vid, 2, QString(), 0);
    }

    if (m_process != nullptr)
    {
        m_process->deleteLater();
        m_process = nullptr;
    }

    m_running = false;
    startNext();
}

void Transcoder::onTimeout()
{
    if (m_process == nullptr)
        return;
    qWarning("[transcode] timeout vid=%lld", static_cast<long long>(m_current.vid));
    m_process->kill();
}

void Transcoder::updateStatus(qint64 vid, int status, const QString &hlsUrl, int duration)
{
    QSqlQuery query(Db::instance().database());
    if (status == 1)
    {
        query.prepare(QStringLiteral(
                          "UPDATE video SET status = 1, hls_url = ?, duration = ? WHERE id = ?"));
        query.addBindValue(hlsUrl);
        query.addBindValue(duration);
        query.addBindValue(vid);
    }
    else
    {
        query.prepare(QStringLiteral("UPDATE video SET status = ? WHERE id = ?"));
        query.addBindValue(status);
        query.addBindValue(vid);
    }

    if (!query.exec())
    {
        qCritical("[transcode] update failed: %s", qPrintable(query.lastError().text()));
        return;
    }
    // 状态/时长/hlsUrl 变了（含转码失败置 2）：详情与列表缓存都要失效
    Cache::instance().invalidateVideo(vid);
}

int Transcoder::probeDuration(const QString &path) const{
    QProcess probe;
    probe.start(QStringLiteral("ffprobe"),
                { QStringLiteral("-v"), QStringLiteral("error"),
                  QStringLiteral("-show_entries"), QStringLiteral("format=duration"),
                  QStringLiteral("-of"), QStringLiteral("csv=p=0"),
                  path });
    if (!probe.waitForFinished(15000))
    {
        probe.kill();
        return 0;
    }

    const QString text = QString::fromLatin1(probe.readAllStandardOutput()).trimmed();
    bool ok = false;
    const double seconds = text.toDouble(&ok);
    return ok ? int(seconds) : 0;
}

QString Transcoder::makeCover(qint64 vid, const QString &rawPath) const
{
    const QString dir = mediaRoot() + QStringLiteral("/cover");
    QDir().mkpath(dir);
    if (!QFileInfo::exists(rawPath))
        return QString();

    const QString out = QStringLiteral("%1/%2.jpg").arg(dir).arg(vid);

    auto grab = [&](const QStringList &extra) -> bool {
        QProcess process;
        process.start(QStringLiteral("ffmpeg"), QStringList{
                          QStringLiteral("-y"), QStringLiteral("-loglevel"), QStringLiteral("error")}
                      + extra
                      + QStringList{ QStringLiteral("-i"), rawPath,
                                     QStringLiteral("-frames:v"), QStringLiteral("1"),
                                     QStringLiteral("-vf"), QStringLiteral("scale=640:-2"),
                                     QStringLiteral("-q:v"), QStringLiteral("3"), out });
        if (!process.waitForFinished(25000))
        {
            process.kill();
            return false;
        }
        return QFileInfo::exists(out) && QFileInfo(out).size() > 0;
    };

    // 先从第 1 秒抽（跳过黑场片头），短视频抽不到就退回第 0 帧
    if (!grab({ QStringLiteral("-ss"), QStringLiteral("1") }))
    {
        QFile::remove(out);
        if (!grab({ QStringLiteral("-ss"), QStringLiteral("0") }))
            return QString();
    }

    return QStringLiteral("/cover/%1.jpg").arg(vid);
}

void Transcoder::updateCover(qint64 vid, const QString &relativePath)
{
    QSqlQuery query(Db::instance().database());
    query.prepare(QStringLiteral("UPDATE video SET cover = ? WHERE id = ?"));
    query.addBindValue(relativePath);
    query.addBindValue(vid);
    if (!query.exec())
        qWarning("[transcode] cover update failed vid=%lld: %s",
                 static_cast<long long>(vid), qPrintable(query.lastError().text()));
}
