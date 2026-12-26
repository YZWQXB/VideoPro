#pragma once

#include <QImage>
#include <QMutex>
#include <QWidget>

// 画面显示控件（播放窗口 / 直播预览 / 摄像头小窗共用）。
//
// 名字沿用 MyOpenGLWidget：三个 .ui 文件都把它作为提升控件引用，改类名要连带改 .ui，
// 这里只换实现。它原来是 QOpenGLWidget，出过两次驱动级事故：
//   1) 手写固定管线每帧 glTexImage2D 重新分配纹理，NVIDIA 驱动上偶发
//      nvoglv32.dll 0xc0000005；
//   2) 换成 QPainter(Qt 的 GL paint engine) 后，每个控件各自持有 256MB 的
//      QOpenGLTextureCache，多窗口/长时间播放把 32 位进程的显存与地址空间打满，
//      驱动报 "out of memory" 后窗口黑屏、后续功能接连失败直至崩溃。
// 本项目只是把解码好的 RGB 帧贴到窗口上，CPU 软绘制足够，切回普通 QWidget
// 用 QPainter 在 raster 后端绘制，彻底不碰 OpenGL 与显卡驱动。
class MyOpenGLWidget : public QWidget
{
    Q_OBJECT

public:
    explicit MyOpenGLWidget(QWidget *parent = nullptr);
    // 设置图像并触发重绘；可从任意线程调用
    void slot_setImage(QImage img);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    // 等比缩放后的画面尺寸
    QSize getImageScaledSize(QSize size);

    QMutex m_imageMutex;
    QImage m_image;
};
