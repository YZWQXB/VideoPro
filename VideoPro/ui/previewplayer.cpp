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
    if (!isRunning())
        return;

    QElapsedTimer stopClock;
    stopClock.start();

    // 中断回调会让 av_read_frame 立刻返回，正常几十毫秒就退出。
    // 但万一卡在 open/读上（网络抖动），wait 超时后必须强制结束：
    // QThread 在"仍在运行"状态下被销毁会触发 __fastfail（0xc0000602），直接崩进程。
    if (!wait(2500))
    {
        static const char *kPhases[] = {"init", "net_init", "open_input", "streaminfo",
                                        "read", "seek", "cleanup"};
        const int ph = m_phase.loadAcquire();
        qWarning("[preview] 线程 2.5 秒未退出（卡在 %s），强制终止",
                 (ph >= 0 && ph < 7) ? kPhases[ph] : "?");
        terminate();
        wait(800);
        return;
    }
    if (stopClock.elapsed() > 300)
        qWarning("[preview] stopPreview 耗时 %lldms", static_cast<long long>(stopClock.elapsed()));
}

int PreviewPlayer::interruptCallback(void *opaque)
{
    auto *self = static_cast<PreviewPlayer *>(opaque);
    if (self == nullptr)
        return 0;
    // 关键：FFmpeg 4.2 在 avformat_open_input 的 HTTPS/TLS 阶段收到中断后
    // 不会返回错误，而是原地忙等（实测 2.5 秒内回调被调用 4700 万次仍卡在 open）。
    // 因此打开阶段不响应中断，让 timeout/rw_timeout 兜底；
    // 进入读帧阶段后响应中断，av_read_frame 可被立即打断。
    if (self->m_phase.loadAcquire() < 3)
        return 0;
    return self->m_abort.loadAcquire() != 0 ? 1 : 0;
}

void PreviewPlayer::run()
{
    // 启动后立刻被停止（鼠标快速扫过卡片时很常见）：
    // 此时如果带着"已停止"标志进入 avformat_open_input，
    // FFmpeg 的 HTTPS 打开路径会长时间不返回（实测 >2.5s），
    // 最终只能被 terminate 强杀。这里直接退出，连 FFmpeg 都不碰。
    if (m_abort.loadAcquire() != 0)
        return;

    AVFormatContext *fmt = nullptr;
    AVCodecContext  *codecCtx = nullptr;
    AVFrame         *frame = nullptr;
    AVFrame         *rgb = nullptr;
    SwsContext      *sws = nullptr;
    AVPacket         packet;
    memset(&packet, 0, sizeof(packet));

    m_phase.storeRelease(1);
    avformat_network_init();
    m_phase.storeRelease(2);

    AVIOInterruptCB interrupt;
    interrupt.callback = &PreviewPlayer::interruptCallback;
    interrupt.opaque = this;

    fmt = avformat_alloc_context();
    if (fmt == nullptr)
    {
        emit failed(QStringLiteral("申请上下文失败"));
        return;
    }
    fmt->interrupt_callback = interrupt;

    AVDictionary *opts = nullptr;
    // 单位微秒：连接/读取各 6 秒，超时就放弃，避免 hover 卡住不响应
    // 预览只是缩略图级别的流，不需要长超时；压到 1.5 秒，
    // 这样 stopPreview() 的中断 + 超时一定能在 wait 窗口内退出。
    av_dict_set(&opts, "timeout", "1500000", 0);
    av_dict_set(&opts, "rw_timeout", "1500000", 0);

    const QByteArray url = m_url.toUtf8();
    m_phase.storeRelease(2);
    if (m_abort.loadAcquire() != 0)
    {
        av_dict_free(&opts);
        avformat_free_context(fmt);
        return;                         // 开流前一刻被停止
    }
    if (avformat_open_input(&fmt, url.constData(), nullptr, &opts) < 0)
    {
        av_dict_free(&opts);
        emit failed(QStringLiteral("打开失败"));
        return;
    }
    av_dict_free(&opts);

    if (m_abort.loadAcquire() != 0)
    {
        avformat_close_input(&fmt);
        return;                         // 打开期间被停止：直接收尾退出
    }

    m_phase.storeRelease(3);
    if (avformat_find_stream_info(fmt, nullptr) < 0)
    {
        avformat_close_input(&fmt);
        emit failed(QStringLiteral("读取流信息失败"));
        return;
    }

    if (m_abort.loadAcquire() != 0)
    {
        avformat_close_input(&fmt);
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
        m_phase.storeRelease(4);
        if (av_read_frame(fmt, &packet) < 0)
        {
            if (m_abort.loadAcquire() != 0)
                break;                      // 已请求停止：不要再去 seek 重播（会再多等一次网络超时）
            // 到结尾就从头再来——预览要的是"一直在动"
            m_phase.storeRelease(5);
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

    m_phase.storeRelease(6);
    if (sws != nullptr)
        sws_freeContext(sws);
    av_frame_free(&frame);
    av_frame_free(&rgb);
    avcodec_close(codecCtx);
    avformat_close_input(&fmt);
    avformat_network_deinit();
}
