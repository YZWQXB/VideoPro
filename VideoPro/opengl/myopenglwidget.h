#pragma once

#include <QOpenGLWidget>
#include <QImage>
#include <QMutex>

// 自定义的 OpenGL 画面控件（播放窗口 / 直播预览 / 摄像头小窗共用）
//
// 之前这里手写固定管线：initializeGL 里 glGenTextures，paintGL 里每帧
// glTexImage2D 重新分配纹理再 glBegin/glEnd 画四边形。工程里同时存在三个
// 独立的 QOpenGLWidget 上下文，NVIDIA 驱动在多上下文 + 每帧重新分配显存 +
// 固定管线的组合下会偶发 0xc0000005（nvoglv32.dll）。
// 现在统一交给 QPainter(Qt 的 GL paint engine)绘制：它会复用纹理、校验
// 数据格式，并且不碰固定管线状态。图像本身用互斥锁做跨线程保护。
class MyOpenGLWidget : public QOpenGLWidget
{
    Q_OBJECT

public:
    MyOpenGLWidget(QWidget *parent = nullptr) : QOpenGLWidget(parent) {}
    // 设置图像并触发重绘；可从任意线程调用
    void slot_setImage(QImage img);

protected:
    void initializeGL() override;
    void paintGL() override;
    void resizeGL(int w, int h) override;
    // 等比缩放后的画面尺寸
    QSize getImageScaledSize(QSize size);

private:
    QMutex m_imageMutex;
    QImage m_image;
};
