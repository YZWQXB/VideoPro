#ifndef PICINPIC_READ_H
#define PICINPIC_READ_H

#include <QObject>
#include <QImage>
#include <QTimer>
#include <QSize>
#include <QMutex>

#include "common.h"

/**
 * @brief 摄像头采集 + 桌面画面 + 画中画合成
 *
 * 沿用 PDF 中的实现思路: 定时器驱动 OpenCV 取帧, 一帧画面同时供三处使用——
 *  - SIG_sendDesktopFrame  : 桌面画面, 给主界面的预览显示
 *  - SIG_sendVideoFrame    : 直播画面(未开播时即桌面, 开播后为画中画), 给预览/查看
 *  - SIG_sendPicInPic      : 摄像头原始画面, 给独立的摄像头窗口
 *  - SIG_sendVideoFrameData: YUV420P 裸数据, 交给编码推流线程
 */
class PicInPic_Read : public QObject
{
    Q_OBJECT

public:
    explicit PicInPic_Read(QObject *parent = nullptr);
    ~PicInPic_Read() override;

    bool isOpened() const;
    /// 采集/输出分辨率
    QSize frameSize() const;
    /// 是否把摄像头小窗叠加到桌面画面上(画中画)
    void setPictureInPicture(bool enable);
    bool pictureInPicture() const;
    /// 是否采集桌面(对应界面上的"桌面"勾选框)
    void setDesktopEnabled(bool enable);
    bool desktopEnabled() const;

signals:
    void SIG_sendDesktopFrame(QImage img);                              // 桌面画面
    void SIG_sendVideoFrame(QImage img);                                // 直播画面
    void SIG_sendPicInPic(QImage img);                                  // 摄像头画面
    void SIG_sendVideoFrameData(uint8_t *picture_buf, int buffer_size); // YUV420P 数据

public slots:
    bool slot_openVideo(int deviceIndex = 0); // 开启采集
    void slot_closeVideo();                   // 关闭采集
    void slot_getVideoFrame();                // 定时器周期获取画面

private:
    QImage grabDesktopImage();                                       // 抓取桌面画面
    QImage fitToFrame(const QImage &image);                          // 等比铺满 + 居中裁剪到输出尺寸
    int ImageToYuvBuffer(QImage &image, uint8_t **buffer);           // RGB24 -> YUV420P
    QImage composeAwayFrame();                                        // 离开状态：黑屏 + 提示文字

    cv::VideoCapture m_cap; // opencv 采集摄像头对象
    QTimer *m_timer;        // 定时器
    int m_width;
    int m_height;
    bool m_pip;             // 画中画开关（已不再往画面里叠小窗，保留接口）
    bool m_desktopOn;       // 是否采集桌面
    QImage m_lastDesktop;   // 上一次成功的桌面帧：抓取瞬时失败时复用，避免闪黑
    QMutex m_capMutex;      // 保护摄像头句柄
};

#endif // PICINPIC_READ_H
