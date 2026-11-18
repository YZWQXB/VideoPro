#include "picinpic_read.h"

#include <QApplication>
#include <QScreen>
#include <QPainter>
#include <QMutexLocker>

PicInPic_Read::PicInPic_Read(QObject *parent)
    : QObject(parent)
    , m_timer(new QTimer(this))
    , m_width(VIDEO_WIDTH)
    , m_height(VIDEO_HEIGHT)
    , m_pip(false)
    , m_desktopOn(true)
{
    connect(m_timer, SIGNAL(timeout()), this, SLOT(slot_getVideoFrame()));
}

PicInPic_Read::~PicInPic_Read()
{
    slot_closeVideo();
}

bool PicInPic_Read::isOpened() const
{
    return m_cap.isOpened();
}

QSize PicInPic_Read::frameSize() const
{
    return QSize(m_width, m_height);
}

void PicInPic_Read::setPictureInPicture(bool enable)
{
    m_pip = enable;
}

bool PicInPic_Read::pictureInPicture() const
{
    return m_pip;
}

void PicInPic_Read::setDesktopEnabled(bool enable)
{
    m_desktopOn = enable;
}

bool PicInPic_Read::desktopEnabled() const
{
    return m_desktopOn;
}

bool PicInPic_Read::slot_openVideo(int deviceIndex)
{
    if (m_cap.isOpened())
        return true;

    // Windows 下优先使用 DSHOW 后端, 失败后回退到默认后端
    m_cap.open(deviceIndex, cv::CAP_DSHOW);
    if (!m_cap.isOpened())
        m_cap.open(deviceIndex);

    if (!m_cap.isOpened())
        return false;

    // 宁多勿少, 按帧率取帧
    m_timer->start(1000 / FRAME_RATE);
    return true;
}

void PicInPic_Read::slot_closeVideo()
{
    m_timer->stop();

    QMutexLocker locker(&m_capMutex);
    if (m_cap.isOpened())
        m_cap.release();
}

// ---------------------------------------------------------------------------
// 定时器周期取帧: 桌面 + 摄像头 -> 预览 / 画中画 / 编码数据
// ---------------------------------------------------------------------------
void PicInPic_Read::slot_getVideoFrame()
{
    // 1) 桌面画面(勾选了"桌面"才采集, 没摄像头时也能预览桌面)
    QImage desktopImage;
    if (m_desktopOn)
    {
        desktopImage = grabDesktopImage();
        if (!desktopImage.isNull())
            Q_EMIT SIG_sendDesktopFrame(desktopImage);
    }

    // 2) 摄像头画面
    QImage cameraImage;
    {
        QMutexLocker locker(&m_capMutex);
        cv::Mat frame;
        if (m_cap.isOpened() && m_cap.read(frame) && !frame.empty())
        {
            cv::Mat rgbFrame;
            cv::cvtColor(frame, rgbFrame, cv::COLOR_BGR2RGB);
            // 深拷贝, 保证数据脱离 cv::Mat 的生命周期
            cameraImage = QImage(rgbFrame.data, rgbFrame.cols, rgbFrame.rows,
                                 static_cast<int>(rgbFrame.step), QImage::Format_RGB888).copy();
        }
    }

    // 两个画面源都不可用(未勾选桌面且摄像头没出帧), 这一轮直接跳过
    if (!m_desktopOn && cameraImage.isNull())
        return;

    if (!cameraImage.isNull())
        Q_EMIT SIG_sendPicInPic(cameraImage);

    // 3) 直播画面: 桌面铺底(开播后叠加摄像头小窗) / 只有摄像头时铺满整帧
    QImage outputImage;
    if (m_desktopOn)
    {
        outputImage = (m_pip && !cameraImage.isNull())
                ? composePictureInPicture(desktopImage, cameraImage)
                : desktopImage;
    }
    else
    {
        outputImage = fitToFrame(cameraImage);
    }

    if (outputImage.isNull())
        return;

    Q_EMIT SIG_sendVideoFrame(outputImage);

    // 4) 转为 YUV420P 编码数据
    QImage encodeImage = outputImage;
    uint8_t *picture_buf = nullptr;
    const int buffer_size = ImageToYuvBuffer(encodeImage, &picture_buf);
    if (picture_buf != nullptr && buffer_size > 0)
        Q_EMIT SIG_sendVideoFrameData(picture_buf, buffer_size);
}

// 抓取主屏画面并缩放到输出尺寸
QImage PicInPic_Read::grabDesktopImage()
{
    QScreen *screen = QApplication::primaryScreen();
    if (screen == nullptr)
        return QImage();

    const QPixmap shot = screen->grabWindow(0);
    if (shot.isNull())
        return QImage();

    return fitToFrame(shot.toImage());
}

// 等比铺满输出尺寸再居中裁剪, 避免黑边, 统一成 RGB32 便于贴图
QImage PicInPic_Read::fitToFrame(const QImage &image)
{
    if (image.isNull())
        return QImage();

    QImage result = image;
    if (result.size() != QSize(m_width, m_height))
        result = result.scaled(m_width, m_height, Qt::KeepAspectRatioByExpanding,
                               Qt::SmoothTransformation);

    if (result.width() > m_width || result.height() > m_height)
        result = result.copy((result.width() - m_width) / 2,
                             (result.height() - m_height) / 2,
                             m_width, m_height);

    if (result.format() != QImage::Format_RGB32)
        result = result.convertToFormat(QImage::Format_RGB32);

    return result;
}

// 桌面铺满背景 + 摄像头小窗贴在右下角(画中画)
QImage PicInPic_Read::composePictureInPicture(const QImage &desktopImage,
                                              const QImage &cameraImage)
{
    QImage background(m_width, m_height, QImage::Format_RGB32);
    background.fill(Qt::black);

    QPainter painter(&background);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

    if (!desktopImage.isNull())
        painter.drawImage(QRect(0, 0, m_width, m_height), desktopImage);

    if (!cameraImage.isNull())
    {
        const QImage small = cameraImage.scaled(PIC_IN_PIC_WIDTH, PIC_IN_PIC_HEIGHT,
                                               Qt::KeepAspectRatio, Qt::SmoothTransformation);
        const int margin = 20;
        const int x = m_width - small.width() - margin;
        const int y = m_height - small.height() - margin;
        painter.drawImage(x, y, small);
        painter.setPen(QPen(Qt::white, 3));
        painter.drawRect(x, y, small.width() - 1, small.height() - 1);
    }

    painter.end();
    return background;
}

// RGB24 -> YUV420P, 返回缓冲区大小, 缓冲区由 av_malloc 分配(调用方负责 av_free)
int PicInPic_Read::ImageToYuvBuffer(QImage &image, uint8_t **buffer)
{
    *buffer = nullptr;

    const int w = image.width();
    const int h = image.height();
    // yuv420p 要求宽高为偶数
    if (w <= 0 || h <= 0 || (w % 2) != 0 || (h % 2) != 0)
        return 0;

    if (image.format() != QImage::Format_RGB888)
        image = image.convertToFormat(QImage::Format_RGB888);

    SwsContext *rgb_to_yuv_ctx = sws_getContext(w, h, AV_PIX_FMT_RGB24,
                                                w, h, AV_PIX_FMT_YUV420P,
                                                SWS_BICUBIC, nullptr, nullptr, nullptr);
    if (rgb_to_yuv_ctx == nullptr)
        return 0;

    AVFrame *pFrameYUV = av_frame_alloc();
    if (pFrameYUV == nullptr)
    {
        sws_freeContext(rgb_to_yuv_ctx);
        return 0;
    }
    pFrameYUV->format = AV_PIX_FMT_YUV420P;
    pFrameYUV->width = w;
    pFrameYUV->height = h;
    if (av_frame_get_buffer(pFrameYUV, 32) < 0)
    {
        av_frame_free(&pFrameYUV);
        sws_freeContext(rgb_to_yuv_ctx);
        return 0;
    }

    const uint8_t *srcData[4] = { image.bits(), nullptr, nullptr, nullptr };
    int srcLinesize[4] = { static_cast<int>(image.bytesPerLine()), 0, 0, 0 };

    sws_scale(rgb_to_yuv_ctx, srcData, srcLinesize, 0, h,
              pFrameYUV->data, pFrameYUV->linesize);

    // 把 Y/U/V 三个平面平铺到一块连续内存
    const int bufferSize = av_image_get_buffer_size(AV_PIX_FMT_YUV420P, w, h, 1);
    uint8_t *picture_buf = static_cast<uint8_t *>(av_malloc(bufferSize));
    if (picture_buf != nullptr)
    {
        av_image_copy_to_buffer(picture_buf, bufferSize,
                                pFrameYUV->data, pFrameYUV->linesize,
                                AV_PIX_FMT_YUV420P, w, h, 1);
        *buffer = picture_buf;
    }

    sws_freeContext(rgb_to_yuv_ctx);
    av_frame_free(&pFrameYUV);

    return bufferSize;
}
