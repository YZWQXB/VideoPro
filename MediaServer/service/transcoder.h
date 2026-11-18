#ifndef VPSERVER_TRANSCODER_H
#define VPSERVER_TRANSCODER_H

#include <QObject>
#include <QQueue>
#include <QString>
#include <QTimer>

class QProcess;

/**
 * @brief 转码调度：串行把 raw 文件转成 HLS
 *
 * 为什么串行：VM 只有 4 个 vcpu，并发跑 ffmpeg 会让每个任务都变慢，还会拖累 9000 端口响应。
 * 队列里的任务按提交顺序跑，命中失败就标 status=2，不重试（坏文件重试多少次都是坏的）。
 */
class Transcoder : public QObject
{
    Q_OBJECT

public:
    static Transcoder &instance();

    /// 入队；vid 对应 video 表主键，rawPath 是合并后的文件绝对路径，
    /// category 决定切片落到 /var/media/hls/<category>/<vid>/
    /// precise=true 时重编码并强制 2 秒关键帧，切片更细、跳转更精确（CPU 代价高）
    void enqueue(qint64 vid, const QString &rawPath, const QString &category,
                 bool precise = false);

    /// 启动时把上次没转完的（status=0 且 raw_path 存在）重新排进来
    void resumePending();

private slots:
    void onProcessFinished(int exitCode);
    void onTimeout();

private:
    explicit Transcoder(QObject *parent = nullptr);

    struct Job
    {
        qint64  vid = 0;
        QString rawPath;
        QString category;
        bool    precise = false;
    };

    void startNext();
    void updateStatus(qint64 vid, int status, const QString &hlsUrl, int duration);
    /// 抽帧生成封面，返回相对地址 /cover/<vid>.jpg；失败返回空
    QString makeCover(qint64 vid, const QString &rawPath) const;
    void    updateCover(qint64 vid, const QString &relativePath);
    int  probeDuration(const QString &path) const;

    QQueue<Job> m_queue;
    QProcess   *m_process;
    QTimer      m_timeout;
    Job         m_current;
    bool        m_running;
};

#endif // VPSERVER_TRANSCODER_H
