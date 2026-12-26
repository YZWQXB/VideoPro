#include "uploadmanager.h"
#include "netclient.h"

#include <QDebug>
#include <QFile>
#include <QFileInfo>

namespace {
constexpr int kChunkSize = 1024 * 1024;   // 与服务端默认值一致，别超过 2 MiB 的帧上限
}

UploadManager::UploadManager(QObject *parent) :
    QObject(parent),
    m_current(-1),
    m_busy(false),
    m_lastBytes(0),
    m_totalBytes(0),
    m_sentBytes(0)
{
    NetClient *net = NetClient::instance();
    connect(net, &NetClient::uploadInited, this, &UploadManager::onInited);
    connect(net, &NetClient::uploadChunkAcked, this, &UploadManager::onChunkAcked);
    connect(net, &NetClient::uploadFinished, this, &UploadManager::onFinished);
    connect(net, &NetClient::uploadFailed, this, &UploadManager::onFailed);
}

int UploadManager::addFiles(const QStringList &paths, const QString &category)
{
    int added = 0;
    for (const QString &path : paths)
    {
        const QFileInfo info(path);
        if (!info.isFile() || info.size() <= 0)
            continue;

        // 同一路径：只有“还在队列里没走完”的任务才跳过（等待/上传中/转码中），
        // 避免一次任务还没结束就被重复入队。
        // 已完成/已失败的旧任务不再挡路：视频在首页被删掉后想重新上传同一文件，
        // 需要让这个路径能再次入队（之前按路径一刀切跳过，所以删了也传不了）。
        int existing = -1;
        bool inFlight = false;
        for (int i = 0; i < m_tasks.size(); ++i)
        {
            if (m_tasks[i].path != path)
                continue;
            if (m_tasks[i].state == Waiting || m_tasks[i].state == Uploading
                    || m_tasks[i].state == Transcoding)
                inFlight = true;
            else
                existing = i;      // Done / Failed：记住最后一条可复用的记录
        }
        if (inFlight)
            continue;

        if (existing >= 0)
        {
            // 原地重置成一条新的上传任务，不新增表格行（同一文件只保留一行）
            Task &task = m_tasks[existing];
            const qint64 oldSize = task.size;
            task.name = info.fileName();
            task.title = info.completeBaseName();
            task.category = category;
            task.size = info.size();
            task.uploadId.clear();
            task.chunkTotal = 0;
            task.chunkDone = 0;
            task.sentBytes = 0;
            task.state = Waiting;
            m_totalBytes += task.size - oldSize;
            emit taskUpdated(existing, QStringLiteral("等待中"), 0);
            ++added;
            continue;
        }

        Task task;
        task.path = path;
        task.name = info.fileName();
        task.title = info.completeBaseName();
        task.category = category;
        task.size = info.size();

        m_tasks.append(task);
        m_totalBytes += task.size;
        emit taskAdded(m_tasks.size() - 1, task.name, task.size);
        ++added;
    }
    return added;
}

void UploadManager::start()
{
    if (m_busy)
        return;

    m_clock.start();
    m_lastBytes = 0;
    startNext();
}

void UploadManager::cancelAll()
{
    for (Task &task : m_tasks)
    {
        if (task.state == Waiting || task.state == Uploading)
            task.state = Failed;
    }
    m_busy = false;
    m_current = -1;
    emit overallProgress(0, QString());
}

void UploadManager::startNext()
{
    m_current = -1;
    for (int i = 0; i < m_tasks.size(); ++i)
    {
        if (m_tasks[i].state == Waiting)
        {
            m_current = i;
            break;
        }
    }

    if (m_current < 0)
    {
        m_busy = false;
        emit overallProgress(100, QString());
        return;
    }

    m_busy = true;
    Task &task = m_tasks[m_current];
    task.state = Uploading;
    emit taskUpdated(m_current, QStringLiteral("上传中"), 0);

    NetClient::instance()->uploadInit(task.name, task.size, kChunkSize,
                                      task.title, task.category);
}

void UploadManager::onInited(const QString &uploadId, int chunkTotal, int chunkDone)
{
    if (m_current < 0)
        return;

    Task &task = m_tasks[m_current];
    task.uploadId = uploadId;
    task.chunkTotal = chunkTotal;
    task.chunkDone = chunkDone;
    task.sentBytes = qint64(chunkDone) * kChunkSize;

    qInfo("[upload] %s inited (%d/%d)", qPrintable(task.name), chunkDone, chunkTotal);
    sendNextChunk();
}

void UploadManager::sendNextChunk()
{
    if (m_current < 0)
        return;

    Task &task = m_tasks[m_current];

    if (task.chunkDone >= task.chunkTotal)
    {
        emit taskUpdated(m_current, QStringLiteral("转码中"), 100);
        NetClient::instance()->uploadFinish(task.uploadId);
        return;
    }

    QFile file(task.path);
    if (!file.open(QIODevice::ReadOnly))
    {
        finishCurrent(Failed);
        emit taskFailed(m_current, QStringLiteral("无法读取文件"));
        return;
    }

    file.seek(qint64(task.chunkDone) * kChunkSize);
    const QByteArray data = file.read(kChunkSize);
    file.close();

    if (data.isEmpty())
    {
        finishCurrent(Failed);
        emit taskFailed(m_current, QStringLiteral("分片读取为空"));
        return;
    }

    NetClient::instance()->uploadChunk(task.uploadId, task.chunkDone, data);
}

void UploadManager::onChunkAcked(int index, int chunkDone)
{
    Q_UNUSED(index)
    if (m_current < 0)
        return;

    Task &task = m_tasks[m_current];
    task.chunkDone = chunkDone;
    task.sentBytes = qMin(task.size, qint64(chunkDone) * kChunkSize);
    m_sentBytes = task.sentBytes;

    // 已完成的其它任务也算进总进度
    for (int i = 0; i < m_current; ++i)
    {
        if (m_tasks[i].state == Transcoding || m_tasks[i].state == Done)
            m_sentBytes += m_tasks[i].size;
    }

    const int percent = task.size > 0 ? int(task.sentBytes * 100 / task.size) : 0;
    emit taskUpdated(m_current, QStringLiteral("上传中"), percent);
    reportProgress();

    sendNextChunk();
}

void UploadManager::onFinished(qint64 vid)
{
    if (m_current < 0)
        return;

    Task &task = m_tasks[m_current];
    task.state = Done;
    task.sentBytes = task.size;
    emit taskUpdated(m_current, QStringLiteral("已完成"), 100);
    emit taskDone(m_current, vid);
    qInfo("[upload] %s done vid=%lld", qPrintable(task.name), static_cast<long long>(vid));

    startNext();
}

void UploadManager::onFailed(int code, const QString &message)
{
    Q_UNUSED(code)
    if (m_current < 0)
        return;

    emit taskUpdated(m_current, QStringLiteral("失败"), 0);
    emit taskFailed(m_current, message);
    finishCurrent(Failed);

    // 一个失败不影响后面的任务，继续下一个
    startNext();
}

void UploadManager::finishCurrent(State state)
{
    if (m_current >= 0)
        m_tasks[m_current].state = state;
    m_current = -1;
    m_busy = false;
}

void UploadManager::reportProgress()
{
    const int percent = m_totalBytes > 0
            ? int(qMin<qint64>(m_sentBytes, m_totalBytes) * 100 / m_totalBytes)
            : 0;

    QString speed;
    if (m_clock.isValid())
    {
        const qint64 elapsed = m_clock.elapsed();
        if (elapsed > 500)
        {
            const double bytesPerSec = double(m_sentBytes - m_lastBytes) * 1000.0 / double(elapsed);
            if (bytesPerSec > 1024 * 1024)
                speed = QStringLiteral("%1 MB/s").arg(bytesPerSec / 1024.0 / 1024.0, 0, 'f', 1);
            else
                speed = QStringLiteral("%1 KB/s").arg(bytesPerSec / 1024.0, 0, 'f', 0);
            m_lastBytes = m_sentBytes;
            m_clock.restart();
        }
    }

    emit overallProgress(percent, speed);
}

bool UploadManager::hasPending() const
{
    for (const Task &task : m_tasks)
        if (task.state == Waiting || task.state == Uploading)
            return true;
    return false;
}

QString UploadManager::stateText(int index) const
{
    if (index < 0 || index >= m_tasks.size())
        return QString();
    switch (m_tasks[index].state)
    {
    case Waiting:     return QStringLiteral("等待中");
    case Uploading:   return QStringLiteral("上传中");
    case Transcoding: return QStringLiteral("转码中");
    case Done:        return QStringLiteral("已完成");
    case Failed:      return QStringLiteral("失败");
    }
    return QString();
}

int UploadManager::percentOf(int index) const
{
    if (index < 0 || index >= m_tasks.size())
        return 0;
    const Task &task = m_tasks[index];
    if (task.size <= 0)
        return 0;
    return int(task.sentBytes * 100 / task.size);
}
