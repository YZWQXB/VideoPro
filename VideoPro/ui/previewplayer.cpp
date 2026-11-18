#include "previewplayer.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QMutex>

extern "C"
{
#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"
#include "libavutil/imgutils.h"
#include "libswscale/swscale.h"
}

namespace {

constexpr int kPreviewWidth  = 480;   // 卡片封面实际显示宽度远小于这个值
constexpr int kPreviewFps    = 12;    // 12 fps 足够"动起来"，又不会把 CPU 吃满
constexpr int kOpenTimeoutMs = 6000;  // 源站不可达时别把线程吊死

} // namespace

PreviewPlayer::PreviewPlayer(QObject *parent) :
    QThread(parent),
    m_abort(0)
{
}

PreviewPlayer::~PreviewPlayer()
{
    stopPreview();
}

void PreviewPlayer::startPreview(const QString &url)
{
    if (url.isEmpty())
        return;

    m_url = url;
    m_abort.storeRelease(0);
    if (!isRunning())
        start();
}

void PreviewPlayer::stopPreview()
{
    m_abort.storeRelease(1);
    if (isRunning())
        wait(2000);     // 中断回调会让 av_read_frame 立刻返回，正常几十毫秒就退出了
}

int PreviewPlayer::interruptCallback(void *opaque)
{
    auto *flag = static_cast<QAtomicInt *>(opaque);
    return (flag != nullptr && flag->loadAcquire() != 0) ? 1 : 0;
}

void PreviewPlayer::run()
{
    AVFormatContext *fmt = nullptr;
    AVCodecContext  *codecCtx = nullptr;
    AVFrame         *frame = nullptr;
    AVFrame         *rgb = nullptr;
    SwsContext      *sws = nullptr;
    AVPacket         packet;
    memset(&packet, 0, sizeof(packet));

    avformat_network_init();

    AVIOInterruptCB interrupt;
    interrupt.callback = &PreviewPlayer::interruptCallback;
    interrupt.opaque = &m_abort;

    fmt = avformat_alloc_context();
    if (fmt == nullptr)
    {
        emit failed(QStringLiteral("申请上下文失败"));
        return;
    }
    fmt->interrupt_callback = interrupt;

    AVDictionary *opts = nullptr;
    // 单位微秒：连接/读取各 6 秒，超时就放弃，避免 hover 卡住不响应
    av_dict_set(&opts, "timeout", "6000000", 0);
    av_dict_set(&opts, "rw_timeout", "6000000", 0);

    const QByteArray url = m_url.toUtf8();
    if (avformat_open_input(&fmt, url.constData(), nullptr, &opts) < 0)
    {
        av_dict_free(&opts);
        emit failed(QStringLiteral("打开失败"));
        return;
    }
    av_dict_free(&opts);

    if (avformat_find_stream_info(fmt, nullptr) < 0)
    {
        avformat_close_input(&fmt);
        emit failed(QStringLiteral("读取流信息失败"));
        return;
    }

    const int videoIndex = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (videoIndex < 0)
    {
        avformat_close_input(&fmt);
        emit failed(QStringLiteral("没有视频流"));
        return;
    }

    codecCtx = fmt->streams[videoIndex]->codec;
    AVCodec *decoder = avcodec_find_decoder(codecCtx->codec_id);
    if (decoder == nullptr || avcodec_open2(codecCtx, decoder, nullptr) < 0)
    {
        avformat_close_input(&fmt);
        emit failed(QStringLiteral("打不开解码器"));
        return;
    }

    frame = av_frame_alloc();
    rgb = av_frame_alloc();
    if (frame == nullptr || rgb == nullptr)
    {
        av_frame_free(&frame);
        av_frame_free(&rgb);
        avcodec_close(codecCtx);
        avformat_close_input(&fmt);
        emit failed(QStringLiteral("申请帧失败"));
        return;
    }

    const qint64 frameIntervalMs = 1000 / kPreviewFps;
    qint64 lastEmitMs = 0;
    QElapsedTimer clock;
    clock.start();

    while (m_abort.loadAcquire() == 0)
    {
        if (av_read_frame(fmt, &packet) < 0)
        {
            // 到结尾就从头再来——预览要的是"一直在动"
            if (av_seek_frame(fmt, videoIndex, 0, AVSEEK_FLAG_BACKWARD) < 0)
                break;
            avcodec_flush_buffers(codecCtx);
            continue;
        }

        if (packet.stream_index == videoIndex)
        {
            if (avcodec_send_packet(codecCtx, &packet) == 0)
            {
                while (avcodec_receive_frame(codecCtx, frame) == 0)
                {
                    if (m_abort.loadAcquire() != 0)
                        break;

                    const qint64 now = clock.elapsed();
                    if (now - lastEmitMs < frameIntervalMs)
                        continue;      // 丢帧不丢时间：按 12fps 均匀出帧
                    lastEmitMs = now;

                    if (frame->width <= 0 || frame->height <= 0)
                        continue;

                    const int outWidth = qMin(kPreviewWidth, frame->width);
                    const int outHeight = qMax(2, frame->height * outWidth / frame->width);

                    if (sws == nullptr
                            || rgb->width != outWidth || rgb->height != outHeight)
                    {
                        if (sws != nullptr)
                        {
                            sws_freeContext(sws);
                            sws = nullptr;
                        }
                        av_frame_unref(rgb);
                        rgb->format = AV_PIX_FMT_RGB32;
                        rgb->width  = outWidth;
                        rgb->height = outHeight;
                        if (av_frame_get_buffer(rgb, 32) < 0)
                            break;
                        sws = sws_getContext(frame->width, frame->height,
                                             static_cast<AVPixelFormat>(frame->format),
                                             outWidth, outHeight, AV_PIX_FMT_RGB32,
                                             SWS_BILINEAR, nullptr, nullptr, nullptr);
                        if (sws == nullptr)
                            break;
                    }

                    sws_scale(sws, frame->data, frame->linesize, 0, frame->height,
                              rgb->data, rgb->linesize);

                    QImage image(rgb->data[0], outWidth, outHeight,
                                 rgb->linesize[0], QImage::Format_RGB32);
                    emit frameReady(image.copy());
                }
            }
        }

        av_packet_unref(&packet);
    }

    if (sws != nullptr)
        sws_freeContext(sws);
    av_frame_free(&frame);
    av_frame_free(&rgb);
    avcodec_close(codecCtx);
    avformat_close_input(&fmt);
    avformat_network_deinit();
}
