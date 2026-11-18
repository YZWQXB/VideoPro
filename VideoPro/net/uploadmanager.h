#ifndef UPLOADMANAGER_H
#define UPLOADMANAGER_H

#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

/**
 * @brief 上传队列：串行把本地文件分片传给服务端
 *
 * 为什么串行：一次只发一片、等 ACK 再发下一片，天然形成背压，
 * 既不会把内存撑爆，也能精确算出进度；断线重连后按 chunkDone 续传。
 */
class UploadManager : public QObject
{
    Q_OBJECT

public:
    enum State
    {
        Waiting = 0,
        Uploading,
        Transcoding,
        Done,
        Failed
    };

    explicit UploadManager(QObject *parent = nullptr);

    /// 加入队列，返回实际新增数量（已在队列里的路径会被跳过）
    /// category 必填（animation/knowledge/music/game/tech/entertainment），服务端会校验
    int addFiles(const QStringList &paths, const QString &category);
    void start();
    void cancelAll();

    int count() const { return m_tasks.size(); }
    bool isBusy() const { return m_busy; }
    bool hasPending() const;
    QString stateText(int index) const;
    int percentOf(int index) const;

signals:
    void taskAdded(int index, const QString &name, qint64 sizeBytes);
    void taskUpdated(int index, const QString &stateText, int percent);
    void overallProgress(int percent, const QString &speedText);
    void taskDone(int index, qint64 vid);
    void taskFailed(int index, const QString &message);

private slots:
    void onInited(const QString &uploadId, int chunkTotal, int chunkDone);
    void onChunkAcked(int index, int chunkDone);
    void onFinished(qint64 vid);
    void onFailed(int code, const QString &message);

private:
    struct Task
    {
        QString path;
        QString name;
        QString title;
        QString category;
        qint64  size = 0;
        QString uploadId;
        int     chunkTotal = 0;
        int     chunkDone = 0;
        State   state = Waiting;
        qint64  sentBytes = 0;
    };

    void startNext();
    void sendNextChunk();
    void reportProgress();
    void finishCurrent(State state);

    QVector<Task> m_tasks;
    int           m_current;
    bool          m_busy;
    QElapsedTimer m_clock;
    qint64        m_lastBytes;
    qint64        m_totalBytes;
    qint64        m_sentBytes;
};

#endif // UPLOADMANAGER_H
