#ifndef SCANTHREAD_H
#define SCANTHREAD_H

#include <QAtomicInt>
#include <QThread>

#include "locallibrary.h"

/**
 * @brief 目录扫描线程
 *
 * 时长要用 avformat 打开文件，几百个视频会卡住界面，所以整个遍历 + 探测都放子线程，
 * 每发现一个就发一次信号，主线程只负责往表格里塞一行。
 */
class ScanThread : public QThread
{
    Q_OBJECT

public:
    explicit ScanThread(const QString &directory, QObject *parent = nullptr);
    ~ScanThread() override;

    /// 请求停止：扫描中途退出程序时，不能把"仍在运行"的 QThread 交给析构
    void requestStop();

    /// 取视频时长（秒），失败返回 0；单文件添加时也复用它
    static int probeDurationPublic(const QString &path);

signals:
    void found(const LocalVideo &video);
    void scanFinished(int added, int total);

protected:
    void run() override;

private:
    QString m_directory;
    QAtomicInt m_abort{0};
};

#endif // SCANTHREAD_H
