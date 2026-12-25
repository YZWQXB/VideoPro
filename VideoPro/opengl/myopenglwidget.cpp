#include "myopenglwidget.h"

#include <QDebug>
#include <QMetaObject>
#include <QMutexLocker>
#include <QPainter>
#include <QThread>

void MyOpenGLWidget::initializeGL()
{
    // 不再手工创建纹理 / 设置 GL 状态：QPainter 的 GL paint engine
    // 会自己管理纹理，并且会在每次 begin() 时保存和恢复 GL 状态。
    // 混用裸 GL 调用和 QPainter 是之前驱动状态错乱的诱因之一。
}

void MyOpenGLWidget::paintGL()
{
    // 取一份快照即可（QImage 隐式共享，锁内只是一次引用计数操作）。
    // 不加锁时，采集/解码线程可能在 glTexImage2D 读 m_image.bits() 的
    // 同时 detach 或析构它，驱动读到无效指针就会 0xc0000005。
    QImage snap;
    {
        QMutexLocker locker(&m_imageMutex);
        snap = m_image;
    }

    QPainter painter(this);
    painter.fillRect(rect(), Qt::black);
    if (snap.isNull() || snap.width() <= 0 || snap.height() <= 0)
        return;

    // Qt 的绘制引擎对 32 位图像走最稳的路径；其它格式先统一转换，
    // 避免行宽/像素格式不匹配导致越界读。
    switch (snap.format())
    {
    case QImage::Format_RGB32:
    case QImage::Format_ARGB32:
    case QImage::Format_ARGB32_Premultiplied:
        break;
    default:
        snap = snap.convertToFormat(QImage::Format_RGB32);
        break;
    }
    if (snap.isNull())
        return;

    const QSize drawSize = getImageScaledSize(snap.size());
    if (drawSize.isEmpty())
        return;
    const QRect target((width() - drawSize.width()) / 2,
                       (height() - drawSize.height()) / 2,
                       drawSize.width(), drawSize.height());
    painter.drawImage(target, snap);
}

void MyOpenGLWidget::resizeGL(int w, int h)
{
    qDebug() << __func__ << QSize(w, h);
}

void MyOpenGLWidget::slot_setImage(QImage img)
{
    if (img.isNull())
        return;

    // 统一成 32 位：避免 QPainter 的 GL 引擎按其它步长上传纹理
    switch (img.format())
    {
    case QImage::Format_RGB32:
    case QImage::Format_ARGB32:
    case QImage::Format_ARGB32_Premultiplied:
        break;
    default:
        img = img.convertToFormat(QImage::Format_RGB32);
        break;
    }

    {
        QMutexLocker locker(&m_imageMutex);
        m_image = img;
    }

    // QWidget::update() 只能在 GUI 线程调用；采集线程直接调会踩 Qt 的
    // 线程断言，也可能把重绘事件投到正在销毁的上下文上。
    if (QThread::currentThread() == thread())
        update();
    else
        QMetaObject::invokeMethod(this, "update", Qt::QueuedConnection);
}

QSize MyOpenGLWidget::getImageScaledSize(QSize size)
{
    return size.scaled(this->size().width(), this->size().height(),
                       Qt::KeepAspectRatio);
}
