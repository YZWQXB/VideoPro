#ifndef PREVIEWPLAYER_H
#define PREVIEWPLAYER_H

#include <QAtomicInt>
#include <QImage>
#include <QString>
#include <QThread>

/**
 * @brief 卡片悬停预览用的轻量解码器
 *
 * 只做一件事：把一路视频（本地文件或 HLS）解码成小尺寸 RGB 帧，循环播放。
 * 与 VideoPlayer 的区别：
 *   - 不碰音频、不做音视频同步、不支持 seek —— 预览不需要这些，也就不需要 SDL；
 *   - 帧率压到约 12 fps、尺寸缩到 480 宽，把 CPU 占用控制在一张卡片可接受的范围；
 *   - 每个实例独立跑一条线程，所以多张卡片同时 hover 时互不影响。
 */
class PreviewPlayer : public QThread
{
    Q_OBJECT

public:
    explicit PreviewPlayer(QObject *parent = nullptr);
    ~PreviewPlayer() override;

    /// 开始解码；重复调用只会更新地址
    void startPreview(const QString &url);

    /// 请求停止并等待线程退出（内部有中断回调，不会长时间卡住 GUI）
    void stopPreview();

signals:
    void frameReady(const QImage &frame);
    void failed(const QString &message);

protected:
    void run() override;

private:
    static int interruptCallback(void *opaque);
    /// 当前执行阶段（0 初始化 / 1 打开输入 / 2 读流信息 / 3 读帧 / 4 seek 重播 / 5 清理收尾）
    QAtomicInt m_phase{0};

    QString     m_url;
    QAtomicInt  m_abort;
    bool        m_started = false;
};

#endif // PREVIEWPLAYER_H
