#include "myopenglwidget.h"

#include <QMetaObject>
#include <QMutexLocker>
#include <QPainter>
#include <QThread>

MyOpenGLWidget::MyOpenGLWidget(QWidget *parent)
    : QWidget(parent)
{
    // 每帧整幅重画，不需要系统先擦背景；不设的话 25fps 下每帧多一次无用的清屏
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setAttribute(Qt::WA_NoSystemBackground, true);
}

void MyOpenGLWidget::paintEvent(QPaintEvent *)
{
    // 取一份快照（QImage 隐式共享，锁内只是一次引用计数操作）。
    // 不加锁时，解码线程可能在绘制读 bits() 的同时释放旧帧，读到野指针。
    QImage snap;
    {
        QMutexLocker locker(&m_imageMutex);
        snap = m_image;
    }

    QPainter painter(this);
    painter.fillRect(rect(), Qt::black);
    if (snap.isNull() || snap.width() <= 0 || snap.height() <= 0)
        return;

    const QSize drawSize = getImageScaledSize(snap.size());
    if (drawSize.isEmpty())
        return;
    const QPoint topLeft((width() - drawSize.width()) / 2,
                         (height() - drawSize.height()) / 2);
    if (drawSize == snap.size())
    {
        painter.drawImage(topLeft, snap);
    }
    else
    {
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
        painter.drawImage(QRect(topLeft, drawSize), snap);
    }
}

void MyOpenGLWidget::slot_setImage(QImage img)
{
    if (img.isNull())
        return;

    // 统一成 32 位：解码/采集端给的都是 RGB32，异常格式在这里归一化，
    // 光栅绘制时不再需要逐帧判断格式。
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

    // QWidget::update() 只能在 GUI 线程调用；采集线程直接调会踩 Qt 的线程断言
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
