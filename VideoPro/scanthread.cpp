#include "scanthread.h"

#include <QDateTime>
#include <QDebug>
#include <QDirIterator>
#include <QFileInfo>

extern "C"
{
#include "libavformat/avformat.h"
}

namespace {
const QStringList kExtensions = {
    QStringLiteral("mp4"), QStringLiteral("mkv"), QStringLiteral("avi"),
    QStringLiteral("flv"), QStringLiteral("mov"), QStringLiteral("rmvb"),
    QStringLiteral("wmv"), QStringLiteral("ts"), QStringLiteral("m4v")
};
constexpr int kMaxFiles = 5000;
}

ScanThread::ScanThread(const QString &directory, QObject *parent) :
    QThread(parent),
    m_directory(directory)
{
}

int ScanThread::probeDurationPublic(const QString &path)
{
    AVFormatContext *ctx = nullptr;
    // Windows 下非 ASCII 路径用 UTF-8 传给 FFmpeg 4.2 可能失败，失败就记 0，不影响入库
    if (avformat_open_input(&ctx, path.toUtf8().constData(), nullptr, nullptr) != 0)
        return 0;

    int seconds = 0;
    if (avformat_find_stream_info(ctx, nullptr) >= 0 && ctx->duration > 0)
        seconds = int(ctx->duration / AV_TIME_BASE);

    avformat_close_input(&ctx);
    return seconds;
}

ScanThread::~ScanThread()
{
    requestStop();
    if (!isRunning())
        return;

    // 正在 avformat 探测某个文件时无法立刻返回，等 2 秒；
    // 还不停就强制结束——带"仍在运行"状态析构会触发 __fastfail 直接崩进程。
    if (!wait(2000))
    {
        qWarning("[scan] 扫描线程 2 秒未退出，强制终止");
        terminate();
        wait(500);
    }
}

void ScanThread::requestStop()
{
    m_abort.storeRelease(1);
}

void ScanThread::run()
{
    int added = 0;
    int total = 0;

    QDirIterator it(m_directory, QDir::Files | QDir::NoSymLinks,
                    QDirIterator::Subdirectories);
    while (it.hasNext())
    {
        if (m_abort.loadAcquire() != 0)
            break;
        const QString path = it.next();

        const QString suffix = QFileInfo(path).suffix().toLower();
        if (!kExtensions.contains(suffix))
            continue;

        const QFileInfo info(path);
        if (!info.isFile() || info.size() <= 0)
            continue;

        LocalVideo video;
        video.path = path;
        video.title = info.completeBaseName();
        video.size = info.size();
        video.mtime = info.lastModified().toSecsSinceEpoch();
        video.duration = probeDurationPublic(path);

        emit found(video);

        ++total;
        if (++added >= kMaxFiles)
            break;
    }

    emit scanFinished(added, total);
}
